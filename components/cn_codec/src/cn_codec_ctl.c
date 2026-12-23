/* SPDX-License-Identifier: Apache-2.0
 * Control parser (spec 1.6 and 3). Fixed opcodes only. Everything else is rejected and changes nothing.
 * Order of checks: total write rate -> structure (opcode, exact length) -> argument -> mock / state ->
 * per-opcode rate. A write that is rejected never updates a per-opcode timer. */
#include <string.h>

#include "cn_codec.h"

void cn_ctl_limiter_init(cn_ctl_limiter_t *l)
{
    memset(l, 0, sizeof *l);
}

/* ring helpers: oldest entry is at idx when n == size */
static bool ring_full_within(const uint32_t *ring, uint8_t n, uint8_t size, uint8_t idx, uint32_t now, uint32_t win)
{
    if (n < size) {
        return false;
    }
    return (uint32_t)(now - ring[idx]) < win;
}

static bool interval_ok(bool have, uint32_t last, uint32_t now, uint32_t gap)
{
    return !have || (uint32_t)(now - last) >= gap;
}

static cn_ctl_result_t reject(cn_ctl_limiter_t *l, uint8_t err, uint32_t now)
{
    cn_ctl_result_t r;
    memset(&r, 0, sizeof r);
    r.att_err = err;
    l->rej[l->rej_idx] = now;
    l->rej_idx = (uint8_t)((l->rej_idx + 1u) % CN_CTL_REJ_N);
    if (l->rej_n < CN_CTL_REJ_N) {
        l->rej_n++;
    }
    /* 10 rejected writes within 10 s -> disconnect */
    if (l->rej_n == CN_CTL_REJ_N && (uint32_t)(now - l->rej[l->rej_idx]) <= 10000u) {
        r.disconnect = true;
    }
    return r;
}

cn_ctl_result_t cn_ctl_parse(cn_ctl_limiter_t *l, const cn_ctl_ctx_t *c, const uint8_t *data, size_t len, uint32_t now_ms)
{
    cn_ctl_result_t ok;
    memset(&ok, 0, sizeof ok);
    if (l == NULL || c == NULL) {
        return ok;                          /* programming error: op stays 0 (nothing happens) */
    }
    /* total rate: <= 5 writes per second; every write counts, also rejected ones */
    bool total_limited = ring_full_within(l->w, l->w_n, CN_CTL_RATE_WRITES, l->w_idx, now_ms, 1000u);
    l->w[l->w_idx] = now_ms;
    l->w_idx = (uint8_t)((l->w_idx + 1u) % CN_CTL_RATE_WRITES);
    if (l->w_n < CN_CTL_RATE_WRITES) {
        l->w_n++;
    }
    if (total_limited) {
        return reject(l, (uint8_t)CN_ATT_ERR_RATE, now_ms);
    }
    if (data == NULL || len == 0u || len > 8u) {
        return reject(l, (uint8_t)CN_ATT_ERR_UNKNOWN, now_ms);
    }
    uint8_t op = data[0];
    uint8_t want_len;
    switch (op) {
    case CN_CTL_OP_SET_POLL_PROFILE: want_len = 2; break;
    case CN_CTL_OP_REQUEST_SNAPSHOT: want_len = 1; break;
    case CN_CTL_OP_STOP_JOB: want_len = 1; break;                 /* 10n: always accepted (no state, no per-opcode spacing) */
    case CN_CTL_OP_REQUEST_CELL_BLOCK:
        if ((c->capabilities & CN_CAP_CELL_BLOCK) == 0u) {
            return reject(l, (uint8_t)CN_ATT_ERR_UNKNOWN, now_ms);   /* optional opcode the firmware does not offer */
        }
        want_len = 1;
        break;
    case CN_CTL_OP_REQUEST_DTC:
        if ((c->capabilities & CN_CAP_DTC_READ) == 0u) {
            return reject(l, (uint8_t)CN_ATT_ERR_UNKNOWN, now_ms);   /* optional opcode the firmware does not offer */
        }
        want_len = 2;
        break;
    case CN_CTL_OP_RELEASE_BOND:
        if ((c->capabilities & CN_CAP_BOND_RELEASE) == 0u) {
            return reject(l, (uint8_t)CN_ATT_ERR_UNKNOWN, now_ms);   /* the firmware does not offer it */
        }
        want_len = 2;
        break;
    case CN_CTL_OP_SET_WEB:
        if ((c->capabilities & CN_CAP_WEB_SWITCH) == 0u) {
            return reject(l, (uint8_t)CN_ATT_ERR_UNKNOWN, now_ms);   /* the firmware has no web UI: the opcode does not exist */
        }
        want_len = 2;
        break;
    case CN_CTL_OP_SET_MOCK_SCENARIO: want_len = 3; break;
    case CN_CTL_OP_REQUEST_DISCONNECT:
    case CN_CTL_OP_REQUEST_ADAPTER_SLEEP:
    case CN_CTL_OP_CLEAR_FAULT: want_len = 1; break;
    default:
        return reject(l, (uint8_t)CN_ATT_ERR_UNKNOWN, now_ms);
    }
    if (len != want_len) {
        return reject(l, (uint8_t)CN_ATT_ERR_UNKNOWN, now_ms);
    }

    cn_ctl_result_t r = ok;
    r.req.op = op;
    switch (op) {
    case CN_CTL_OP_SET_POLL_PROFILE:
        if (data[1] > 3u) {
            return reject(l, (uint8_t)CN_ATT_ERR_BAD_ARG, now_ms);
        }
        if (data[1] != 0u) {
            if (c->car_locked) {
                return reject(l, (uint8_t)CN_ATT_ERR_STATE, now_ms);     /* 10r: car locked / asleep by the 12 V rule: no batch is requested (no timer moves) */
            }
            if (!interval_ok(l->have_prof, l->t_prof, now_ms, 1000u)) {
                return reject(l, (uint8_t)CN_ATT_ERR_RATE, now_ms);
            }
            l->have_prof = true;
            l->t_prof = now_ms;
        }
        /* 10p: OFF ([0x01, 0x00]) is ALWAYS accepted: no 1 s spacing (never 0x83 for it), no state refusal, and it does not move the spacing timer of a
         * batch request. It still counts to the generic 5 writes per second and, when that refuses it, to the ten-rejects rule. */
        r.req.arg0 = data[1];
        break;
    case CN_CTL_OP_REQUEST_SNAPSHOT:
        if (!interval_ok(l->have_snap, l->t_snap, now_ms, CN_CTL_SNAP_GAP_MS)) {
            return reject(l, (uint8_t)CN_ATT_ERR_RATE, now_ms);
        }
        l->have_snap = true;
        l->t_snap = now_ms;
        break;
    case CN_CTL_OP_REQUEST_CELL_BLOCK:
        if (c->adapter_state != 3u && c->adapter_state != 4u) {
            return reject(l, (uint8_t)CN_ATT_ERR_STATE, now_ms);
        }
        if (c->car_locked) {
            return reject(l, (uint8_t)CN_ATT_ERR_STATE, now_ms);         /* 10r */
        }
        if (!interval_ok(l->have_cell, l->t_cell, now_ms, 2000u)) {      /* 2026-12-08: one chunk per request, the app asks once per chunk (was 30 s) */
            return reject(l, (uint8_t)CN_ATT_ERR_RATE, now_ms);
        }
        l->have_cell = true;
        l->t_cell = now_ms;
        break;
    case CN_CTL_OP_REQUEST_DTC: {
        /* 10o: 0x84 only for boot (0), adapter sleep (5) and fault (6); state 1 (rest state between two batches on the silent bus of the car) is accepted only with a read outstanding or fresh UDS-awake evidence
         * (a positive answer within 60 s); a car without evidence is treated as asleep and keeps 0x84 (never wake or poke a sleeping car). */
        bool state_ok = c->adapter_state == 2u || c->adapter_state == 3u || c->adapter_state == 4u ||
                        (c->adapter_state == 1u && (c->dtc_awake_evidence || c->dtc_job_active));
        if (!state_ok || c->car_locked) {
            return reject(l, (uint8_t)CN_ATT_ERR_STATE, now_ms);         /* 10r: also a 0x04 that would supersede a running read */
        }
        /* 10o: the 5 s spacing is between two reads that RAN. A request that supersedes a queued / waiting / running read (the user switched the unit) is never
         * refused for it, and a read cancelled by STOP_JOB leaves no spacing behind (see STOP_JOB). Rejected writes still never touch the timer. */
        if (!c->dtc_job_active && !interval_ok(l->have_dtc, l->t_dtc, now_ms, 5000u)) {
            return reject(l, (uint8_t)CN_ATT_ERR_RATE, now_ms);
        }
        l->have_dtc = true;
        l->t_dtc = now_ms;
        r.req.arg0 = data[1];
        break;
    }
    case CN_CTL_OP_SET_WEB:
        if (data[1] > CN_WEB_MODE_ONCE) {
            return reject(l, (uint8_t)CN_ATT_ERR_BAD_ARG, now_ms);
        }
        if (data[1] == CN_WEB_MODE_OFF && c->web_busy) {
            return reject(l, (uint8_t)CN_ATT_ERR_STATE, now_ms);     /* never cut the AP under a running upload / OTA session */
        }
        if (!interval_ok(l->have_web, l->t_web, now_ms, 2000u)) {
            return reject(l, (uint8_t)CN_ATT_ERR_RATE, now_ms);
        }
        l->have_web = true;
        l->t_web = now_ms;
        r.req.arg0 = data[1];
        break;
    case CN_CTL_OP_SET_MOCK_SCENARIO:
        if (!c->mock) {
            return reject(l, (uint8_t)CN_ATT_ERR_NOT_MOCK, now_ms);
        }
        if (data[1] > CN_CTL_MAX_SCENARIO || !(data[2] == 1u || data[2] == 2u || data[2] == 4u || data[2] == 8u)) {
            return reject(l, (uint8_t)CN_ATT_ERR_BAD_ARG, now_ms);
        }
        r.req.arg0 = data[1];
        r.req.arg1 = data[2];
        break;
    case CN_CTL_OP_REQUEST_DISCONNECT:
        break;
    case CN_CTL_OP_STOP_JOB:
        if (c->dtc_job_active) {
            l->have_dtc = false;                /* 10o: the read this stop cancels does not count towards the 5 s spacing: the next 0x04 (the last selected unit) runs at once */
        }
        break;
    case CN_CTL_OP_RELEASE_BOND:
        if (data[1] != CN_CTL_RELEASE_CONFIRM) {                /* a second byte that must be 0xA5: never by accident */
            return reject(l, (uint8_t)CN_ATT_ERR_BAD_ARG, now_ms);
        }
        break;
    case CN_CTL_OP_REQUEST_ADAPTER_SLEEP:
        if (c->car_state != 0u && c->car_state != 1u) {       /* only asleep or unknown */
            return reject(l, (uint8_t)CN_ATT_ERR_STATE, now_ms);
        }
        break;
    case CN_CTL_OP_CLEAR_FAULT:
        if (c->adapter_state != 6u) {
            return reject(l, (uint8_t)CN_ATT_ERR_STATE, now_ms);
        }
        break;
    default:
        return reject(l, (uint8_t)CN_ATT_ERR_UNKNOWN, now_ms);      /* unreachable */
    }
    return r;
}
