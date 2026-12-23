/* SPDX-License-Identifier: Apache-2.0 */
#include "tenv.h"

#include <string.h>

static uint32_t clk(void *ctx)
{
    return ((tenv_t *)ctx)->now;
}

static bool is_poll(cn_state_t s)
{
    return s == CN_ST_ACTIVE_POLLING || s == CN_ST_CHARGING_POLLING;
}

static void tx_hook(void *ctx, const cn_can_frame_t *f)
{
    tenv_t *e = (tenv_t *)ctx;
    e->tx_total++;
    if (!is_poll(e->fsm.state)) {
        e->v_tx_state++;
    }
    if (e->mock.mode != CN_CAN_NORMAL) {
        e->v_tx_mode++;
    }
    if (!e->fsm.silent_bus && !cn_car_awake_qualified(&e->fsm.aw)) {      /* silent bus (the car): the request itself is the reason, no qualification */
        e->v_tx_unqualified++;
    }
    /* request starts: SF or FF with the request id */
    uint8_t pci = (uint8_t)(f->data[0] >> 4);
    if (f->id == CN_MOCK_ECU0_REQ && (pci == 0u || pci == 1u)) {
        if (e->req_n < 64u) {
            e->req_ts[e->req_n++] = e->now;
        }
        uint32_t cnt = 0;
        for (uint32_t i = 0; i < e->req_n; i++) {
            if ((uint32_t)(e->now - e->req_ts[i]) < 1000u) {
                cnt++;
            }
        }
        if (cnt > e->max_req_per_s) {
            e->max_req_per_s = cnt;
        }
        if (e->req_n >= 60u) {      /* keep only recent entries */
            uint32_t k = 0;
            for (uint32_t i = 0; i < e->req_n; i++) {
                if ((uint32_t)(e->now - e->req_ts[i]) < 1000u) {
                    e->req_ts[k++] = e->req_ts[i];
                }
            }
            e->req_n = k;
        }
    }
}

static void mode_hook(void *ctx, cn_can_mode_t requested)
{
    tenv_t *e = (tenv_t *)ctx;
    if (requested == CN_CAN_LISTEN_ONLY && e->fsm.gate.open && e->mock.mode == CN_CAN_NORMAL) {
        e->v_close_order++;     /* gate must be closed BEFORE the controller leaves normal mode */
    }
}

static void rx_sink(void *ctx, const cn_can_frame_t *f)
{
    tenv_t *e = (tenv_t *)ctx;
    if (!e->pend) {
        return;         /* a poller only listens while a request is outstanding */
    }
    cn_isotp_err_t r = cn_isotp_on_frame(&e->it, f, e->now);
    if (r != CN_ISOTP_OK && e->pend) {
        e->isotp_err = true;
    }
}

void tenv_boot_default(cn_boot_info_t *bi)
{
    memset(bi, 0, sizeof *bi);
    bi->init_ok = true;
    bi->wake = CN_WAKE_POWERON;
}

static void attach(tenv_t *e, const cn_boot_info_t *bi)
{
    cn_mock_hal(&e->mock, &e->hal);
    e->mock.tx_hook = tx_hook;
    e->mock.tx_hook_ctx = e;
    e->mock.mode_hook = mode_hook;
    e->mock.mode_hook_ctx = e;
    cn_fsm_boot(&e->fsm, &e->hal, &cn_mock_tables, bi, true);
    /* 2026-12-14 (10r): the test car has been awake for a while: the car_locked_or_sleeping gate starts OPEN (no boot reading, no latch). The tests that are about
     * the gate itself (test_lock.c) set the 12 V level explicitly and run the real latch; every other test is about something else (polling flows) and
     * simply must not start from a latched 12 V block. A level below the block level still closes the gate at the first evaluation. */
    e->fsm.lg.no_reading = false;
    e->fsm.lg.low = false;
    e->fsm.lg.latched = false;
    e->fsm.lg.have_hi = true;
    e->fsm.lg.hi_mv = 14200u;
    e->fsm.lg.hi_ms = e->now;
    e->fsm.adc_last_good = 14200u;                    /* and its last good 12 V reading was a healthy one (a first-sample glitch must not fall back to the mock's 12.5 V default) */
    atomic_store(&e->fsm.lock_pub, 0u);
    cn_fsm_set_rx_sink(&e->fsm, rx_sink, e);
    cn_isotp_init(&e->it, CN_MOCK_ECU0_REQ, CN_MOCK_ECU0_RESP, false, cn_gate_isotp_out, &e->fsm.gate);
    e->pend = false;
    e->isotp_err = false;
}

void tenv_init(tenv_t *e, const cn_boot_info_t *bi)
{
    memset(e, 0, sizeof *e);
    e->now = 1000;
    cn_mock_init(&e->mock, clk, e, &cn_mock_tables);
    if (bi != NULL) {
        e->bi = *bi;
    } else {
        tenv_boot_default(&e->bi);
    }
    attach(e, &e->bi);
}

void tenv_reboot(tenv_t *e, const cn_boot_info_t *bi)
{
    e->bi = *bi;
    e->mock.mode = CN_CAN_STOPPED;
    attach(e, &e->bi);
}

static void poller_fail(tenv_t *e, cn_uds_result_t r, uint8_t nrc)
{
    cn_isotp_abort(&e->it);
    cn_gate_request_done(&e->fsm.gate);
    e->pend = false;
    e->isotp_err = false;
    cn_fsm_report_uds(&e->fsm, 0, e->pend_did, r, nrc);
    if (r == CN_UDS_RES_NRC) {
        e->reqs_nrc++;
    } else {
        e->reqs_timeout++;
    }
}

static void poller_step(tenv_t *e)
{
    if (!e->poll_on) {
        return;
    }
    if (!cn_fsm_is_polling(&e->fsm)) {
        cn_isotp_abort(&e->it);
        e->pend = false;
        e->isotp_err = false;
        e->batch_mask = 0u;
        return;
    }
    cn_isotp_err_t pe = cn_isotp_poll(&e->it, e->now);
    if (e->pend) {
        if (pe != CN_ISOTP_OK || e->isotp_err) {
            poller_fail(e, CN_UDS_RES_ISOTP_ERR, 0);
            return;
        }
        if (cn_isotp_rx_ready(&e->it)) {
            uint8_t resp[CN_ISOTP_MAX_PAYLOAD];
            size_t n = cn_isotp_take(&e->it, resp, sizeof resp);
            cn_gate_request_done(&e->fsm.gate);
            e->pend = false;
            if (n >= 3u && resp[0] == 0x7Fu) {
                cn_fsm_report_uds(&e->fsm, 0, e->pend_did, CN_UDS_RES_NRC, resp[2]);
                e->reqs_nrc++;
            } else {
                cn_fsm_report_uds(&e->fsm, 0, e->pend_did, CN_UDS_RES_OK, 0);
                e->reqs_ok++;
            }
            return;
        }
        if ((uint32_t)(e->now - e->t_sent) >= CN_P2_MS) {
            poller_fail(e, CN_UDS_RES_TIMEOUT, 0);
        }
        return;
    }
    if (!cn_fsm_request_permit(&e->fsm)) {
        return;
    }
    uint8_t n = cn_mock_tables.n_dids;
    int pick = -1;
    for (uint8_t k = 0; k < n; k++) {
        uint8_t idx = (uint8_t)((e->next_did + k) % n);
        if (e->batch_poll && e->fsm.batch_mode && (e->batch_mask & (1u << idx)) != 0u) {
            continue;
        }
        if (cn_fsm_did_allowed(&e->fsm, idx, e->now)) {
            pick = idx;
            break;
        }
    }
    if (pick < 0) {
        if (e->batch_poll && e->fsm.batch_mode) {
            bool left = false;                       /* a DID that is only held back (skip / backoff) must not hold the batch open */
            for (uint8_t k = 0; k < n; k++) {
                left = left || ((e->batch_mask & (1u << k)) == 0u && cn_fsm_did_allowed(&e->fsm, k, e->now));
            }
            if (!left) {
                e->batch_dones++;
                cn_fsm_batch_done(&e->fsm);
            }
        }
        return;
    }
    e->batch_mask |= 1u << pick;
    uint16_t did = cn_mock_tables.dids[pick].did;
    uint8_t p[3] = { 0x22, (uint8_t)(did >> 8), (uint8_t)(did & 0xFFu) };
    if (cn_gate_request(&e->fsm.gate, 0, p, 3, e->now) != CN_GATE_OK) {
        return;
    }
    e->next_did = (uint8_t)((pick + 1) % n);
    e->pend_did = (uint8_t)pick;
    e->pend = true;
    e->t_sent = e->now;
    e->isotp_err = false;
    if (cn_isotp_send(&e->it, p, 3, e->now) != CN_ISOTP_OK) {
        poller_fail(e, CN_UDS_RES_ISOTP_ERR, 0);
    }
}

void tenv_step(tenv_t *e)
{
    e->now += 100u;
    cn_fsm_tick(&e->fsm);
    poller_step(e);
    cn_state_t s = e->fsm.state;
    bool normal = e->mock.mode == CN_CAN_NORMAL;
    if (normal != is_poll(s) && !(is_poll(s) && !e->fsm.gate.open && s == CN_ST_FAULT)) {
        e->v_mode_step++;
    }
    if (e->fsm.gate.open && (!is_poll(s) || (!e->fsm.silent_bus && !cn_car_awake_qualified(&e->fsm.aw)))) {
        e->v_gate_step++;
    }
    if (e->mock.tx_not_single_shot != 0u) {
        e->v_nonsingle = e->mock.tx_not_single_shot;
    }
}

void tenv_run(tenv_t *e, uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 100u) {
        tenv_step(e);
    }
}

void tenv_connect(tenv_t *e, uint8_t profile)
{
    cn_fsm_set_ble(&e->fsm, true, true);
    (void)cn_fsm_set_profile(&e->fsm, profile);
}

bool tenv_run_until_state(tenv_t *e, cn_state_t s, uint32_t max_ms)
{
    for (uint32_t t = 0; t < max_ms; t += 100u) {
        if (e->fsm.state == s) {
            return true;
        }
        tenv_step(e);
    }
    return e->fsm.state == s;
}

bool tenv_run_until_not_polling(tenv_t *e, uint32_t max_ms)
{
    for (uint32_t t = 0; t < max_ms; t += 100u) {
        if (!is_poll(e->fsm.state)) {
            return true;
        }
        tenv_step(e);
    }
    return !is_poll(e->fsm.state);
}

bool tenv_to_polling(tenv_t *e, uint8_t profile)
{
    cn_mock_set_bus(&e->mock, 400, 14200);
    tenv_connect(e, profile);
    for (uint32_t t = 0; t < 90000u; t += 100u) {
        if (is_poll(e->fsm.state) && e->fsm.gate.open) {
            return true;
        }
        tenv_step(e);
        tenv_connect(e, profile);       /* profile may need the link after BOOT */
    }
    return is_poll(e->fsm.state);
}

uint32_t tenv_violations(const tenv_t *e)
{
    return e->v_tx_state + e->v_tx_mode + e->v_tx_unqualified + e->v_mode_step + e->v_gate_step +
           e->v_nonsingle + e->v_close_order;
}
