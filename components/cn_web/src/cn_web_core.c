/* SPDX-License-Identifier: Apache-2.0
 * Web UI core: window manager, token + lockout, permanent-mode park hold, request authorisation, error table, BLE WIFI_ON messages.
 * Portable C, no ESP-IDF (components/cn_web/include/cn_web.h). */
#include <string.h>

#include "cn_web.h"

void cn_webwin_init(cn_webwin_t *w)
{
    memset(w, 0, sizeof *w);
}

static void wipe(cn_webwin_t *w)
{
    memset(w->token, 0, sizeof w->token);
    memset(w->pw, 0, sizeof w->pw);
}

uint16_t cn_webwin_open(cn_webwin_t *w, uint32_t now, bool gate_open, const cn_ota_env_t *env, uint32_t free_heap,
                        const uint8_t rnd[CN_WEB_RND_BYTES])
{
    if (w->permanent) {
        return CN_WEB_ERR_PERMANENT;                         /* no window, no credentials to hand out: nothing changes */
    }
    if (w->st == CN_WEB_ON) {
        return CN_OTA_OK;
    }
    if (w->st == CN_WEB_CLOSING) {
        return CN_OTA_ERR_BUSY;
    }
    uint16_t il = cn_ota_interlock_begin(gate_open, env);   /* window, secure bonded link, V12, bus / car, V12 floor */
    if (il != CN_OTA_OK) {
        return il;
    }
    if (free_heap < CN_WEB_MIN_HEAP) {
        return CN_WEB_ERR_NO_MEM;
    }
    static const char alpha[] = "ABCDEFGHJKLMNPQRSTUVWXYZ23456789";   /* 32 symbols, no 0/O/1/I */
    static const char hex[] = "0123456789abcdef";
    for (size_t i = 0; i < CN_WEB_PW_LEN; i++) {
        w->pw[i] = alpha[rnd[i] & 31u];
    }
    w->pw[CN_WEB_PW_LEN] = '\0';
    for (size_t i = 0; i < CN_WEB_TOKEN_BYTES; i++) {
        uint8_t b = rnd[CN_WEB_PW_LEN + i];
        w->token[2u * i] = hex[b >> 4];
        w->token[2u * i + 1u] = hex[b & 15u];
    }
    w->token[CN_WEB_TOKEN_HEX] = '\0';
    w->st = CN_WEB_ON;
    w->reason = CN_WEB_CLOSE_NONE;
    w->end_ms = now + CN_WEB_WINDOW_MS;
    w->bad_tries = 0;
    w->opened_n++;
    return CN_OTA_OK;
}

void cn_webwin_close(cn_webwin_t *w, uint32_t now, cn_web_close_t reason)
{
    if (w->st == CN_WEB_OFF) {
        return;
    }
    if (reason == CN_WEB_CLOSE_LOCKOUT || w->st == CN_WEB_ON) {
        w->close_n++;                                        /* 10u diagnostics: one per AP close (a close during CLOSING keeps the first) */
        w->last_close = (uint8_t)reason;
        w->close_ms = now;                                   /* 10w: start of the reopen_ms diagnostic */
    }
    if (reason == CN_WEB_CLOSE_LOCKOUT) {
        w->reason = (uint8_t)reason;
        w->st = CN_WEB_OFF;                                  /* AP down at once: someone is guessing the token */
        wipe(w);
        return;
    }
    if (w->st != CN_WEB_ON) {
        return;                                              /* already closing: keep the first reason */
    }
    w->reason = (uint8_t)reason;
    w->st = CN_WEB_CLOSING;
    w->end_ms = now + CN_WEB_GRACE_MS;
}

/* ---------------------------------------------------------------- permanent mode: park hold */

bool cn_web_car_awake(const cn_ota_env_t *e)
{
    if (e == NULL) {
        return false;
    }
    /* 2026-12-14 (10r): a 12 V level is NOT awake evidence (the locked car rests at 13.2 V, which is why the C5 guard passed on a locked car), and neither is the
     * 60 s UDS-answer evidence (it keeps itself alive while anything polls): only the adapter state, an own batch / open gate and foreign traffic count */
    return e->car_awake || e->polling || e->gate_open || e->bus_rate_1s >= CN_OTA_BUS_ACTIVE_FPS;
}

bool cn_web_car_awake_radio(const cn_ota_env_t *e)
{
    if (e == NULL) {
        return false;
    }
    return cn_web_car_awake(e) || (e->v12_valid && e->car_seen && !e->lock_gate);
}

bool cn_web_v12_low(const cn_ota_env_t *e)
{
    return e != NULL && e->v12_valid && e->v12_mv >= CN_OTA_V12_NOCAR_MV && e->v12_mv < CN_OTA_V12_ABORT_MV;
}

void cn_webwin_set_permanent(cn_webwin_t *w, uint32_t now, uint32_t hold_ms, bool held_at_boot)
{
    w->permanent = true;
    w->hold_ms = hold_ms;
    w->awake_prev = false;
    w->v12_low_cand = false;
    w->reason = CN_WEB_CLOSE_NONE;
    w->want_open = false;
    if (held_at_boot) {
        /* 2026-12-09e (S6): the park hold runs from the boot also when the owner switch is off (then the AP stays down, but mode 1 / 2 inside the hold
         * brings it up: spec B.1, WIRE 3.1) */
        w->park_ref = true;
        w->awake_ms = now;
    } else {
        w->park_ref = false;                                 /* timer wake: wait for the car (a wake of the core never holds it) */
    }
    if (held_at_boot && !(w->owner_off && !w->once)) {
        w->st = CN_WEB_ON;                                   /* power-on / CAN wake: up now */
        w->open_ms = now;                                    /* 10w: the reopen rate limit counts from the last open */
        w->opened_n++;
    } else {
        w->st = CN_WEB_OFF;
    }
}

void cn_webwin_owner_init(cn_webwin_t *w, bool owner_off, bool once)
{
    w->owner_off = owner_off;
    w->once = once;
    w->want_open = false;
}

bool cn_webwin_set_owner(cn_webwin_t *w, uint32_t now, uint8_t mode)
{
    (void)now;
    switch (mode) {
    case 0:                                                  /* CN_WEB_MODE_OFF */
        w->owner_off = true;
        w->once = false;
        w->want_open = false;
        if (w->permanent) {
            cn_webwin_close(w, now, CN_WEB_CLOSE_OWNER);     /* only an ON window: CLOSING / OFF are left alone */
        }
        return true;
    case 1:                                                  /* CN_WEB_MODE_ON */
        w->owner_off = false;
        w->once = false;
        w->want_open = true;
        return true;
    case 2:                                                  /* CN_WEB_MODE_ONCE */
        w->once = true;
        w->want_open = true;
        return true;
    default:
        return false;
    }
}

const char *cn_webwin_owner_name(const cn_webwin_t *w)
{
    return !w->owner_off ? "on" : w->once ? "once" : "off";
}

cn_web_owner_boot_t cn_web_owner_boot(bool stored_off, bool web_gesture, bool repair_gesture)
{
    cn_web_owner_boot_t b;
    b.erase_stored = repair_gesture && stored_off;
    b.owner_off = repair_gesture ? false : stored_off;
    b.once = !repair_gesture && stored_off && web_gesture;
    return b;
}

cn_web_owner_result_t cn_web_owner_apply(cn_webwin_t *w, uint32_t now, uint8_t mode, bool busy)
{
    cn_web_owner_result_t r;
    memset(&r, 0, sizeof r);
    if (mode > 2u) {
        r.res = CN_WEB_OWN_BAD;
        return r;
    }
    if (mode == 0u && busy) {
        r.res = CN_WEB_OWN_BUSY;
        return r;
    }
    (void)cn_webwin_set_owner(w, now, mode);
    r.res = CN_WEB_OWN_APPLIED;
    r.store = mode != 2u;
    r.stored_off = mode == 0u;
    r.cancel_poll = mode == 0u;
    return r;
}

static void perm_tick(cn_webwin_t *w, uint32_t now, const cn_ota_env_t *env)
{
    bool awake = cn_web_car_awake_radio(env);
    bool rise = awake && !w->awake_prev;
    w->awake_prev = awake;
    /* 10r (F1): a close by low 12 V or by the park hold is not "closed from the page": the car waking again (also DURING the closing grace or while the 12 V is
     * still low) must open the AP afterwards. The wake edge is therefore not consumed in those states. A close from the page (USER) and the owner switch keep
     * today's rule (off until the next wake / until switched on). */
    bool keep_edge = w->reason == CN_WEB_CLOSE_V12_LOW || w->reason == CN_WEB_CLOSE_PARKED;
    bool low = false;
    if (cn_web_v12_low(env)) {                               /* 10r (F2): the low-12 V close needs CN_WEB_V12_LOW_HOLD_MS of continuous low */
        if (!w->v12_low_cand) {
            w->v12_low_cand = true;
            w->v12_low_since = now;
        }
        low = (uint32_t)(now - w->v12_low_since) >= CN_WEB_V12_LOW_HOLD_MS;
    } else {
        w->v12_low_cand = false;
    }
    if (w->st == CN_WEB_CLOSING) {
        if (keep_edge) {
            w->awake_prev = false;
        }
        if ((int32_t)(now - w->end_ms) >= 0) {
            w->st = CN_WEB_OFF;
            if (w->reason != CN_WEB_CLOSE_OWNER) {
                w->once = false;                             /* "on once" lasts until the AP next closes by its own rules */
            }
        }
        return;
    }
    if (low) {                                               /* low V12 (3 s continuous) always wins: AP down, park hold cancelled (also over "on once") */
        w->park_ref = false;
        w->want_open = false;
        if (w->st == CN_WEB_ON) {
            cn_webwin_close(w, now, CN_WEB_CLOSE_V12_LOW);
        }
        if (w->reason != CN_WEB_CLOSE_USER && w->reason != CN_WEB_CLOSE_LOCKOUT) {
            w->awake_prev = false;                           /* 10r (F1): the first awake tick after the 12 V is back is a wake edge */
        }
        return;
    }
    if (w->owner_off && !w->once) {                          /* the owner switched the web off: nothing opens it, an open window closes */
        w->want_open = false;
        if (awake) {
            w->awake_ms = now;                               /* 2026-12-09e (S6): the park hold is tracked while the switch is off */
            w->park_ref = true;
        }
        if (w->st == CN_WEB_ON) {
            cn_webwin_close(w, now, CN_WEB_CLOSE_OWNER);
        }
        return;
    }
    /* 10u (root cause of the 10t "AP gone while the car is awake"): opening only on the rising EDGE of "awake" left the AP off for as long as the car stayed
     * awake after a close that consumed the edge (the page's Close = "WiFi off until the next wake", 3 wrong tokens, any missed edge). LEVEL rule: OFF and
     * radio-awake continuously (12 V not low) for CN_WEB_LEVEL_REOPEN_MS opens it; after a close from the page (USER) or LOCKOUT the same level must hold for
     * CN_WEB_USER_OFF_MAX_MS (10u/10v, removed in 10w; the next real wake edge opens it earlier). Never while the car is asleep or the 12 V is low, never with the owner switch off.
     * 10w (car tests 10v / 17c: AP back only 10 min 6 .. 22 s after a page close although the car was awake): a close from the page no longer holds the radio
     * off for 10 min while the car is radio-awake. It is a radio restart: OFF after the 5 s grace, back by the normal 3 s level rule. Kept: LOCKOUT keeps its own
     * CN_WEB_LOCKOUT_HOLD_MS; asleep / 12 V low / owner switch off keep the radio off exactly as before (the level needs awake, `low` and the owner switch return
     * first), so "off until the next wake" still holds while the car is asleep. Rate limit: after a USER close nothing but the owner switch-on opens the AP
     * earlier than CN_WEB_USER_REOPEN_GAP_MS after its previous open (a close / reopen loop runs at most every 30 s; a blocked wake edge is caught by the level
     * 3 s later). (uint32 elapsed: wrong only for 30 s once every 49.7 days of uptime, then the AP waits at most 30 s longer.) */
    bool user_gap = w->reason == CN_WEB_CLOSE_USER && (uint32_t)(now - w->open_ms) < CN_WEB_USER_REOPEN_GAP_MS;
    bool level = false;
    if (w->st == CN_WEB_OFF && awake && !w->v12_low_cand) {
        if (!w->lvl_cand) {
            w->lvl_cand = true;
            w->lvl_since = now;
        }
        uint32_t need = w->reason == CN_WEB_CLOSE_LOCKOUT ? CN_WEB_LOCKOUT_HOLD_MS : CN_WEB_LEVEL_REOPEN_MS;
        level = (uint32_t)(now - w->lvl_since) >= need;
    } else {
        w->lvl_cand = false;
    }
    if (w->st == CN_WEB_ON) {
        w->want_open = false;
        if (awake) {
            w->awake_ms = now;
            w->park_ref = true;
        } else if (!w->park_ref || (uint32_t)(now - w->awake_ms) >= w->hold_ms) {
            w->park_ref = false;
            cn_webwin_close(w, now, CN_WEB_CLOSE_PARKED);
        }
    } else if (((rise || level) && !user_gap) || (w->want_open && (awake || (w->park_ref && (uint32_t)(now - w->awake_ms) < w->hold_ms)))) {
        /* OFF: back at the next wake of the car, or at once when the owner switched it on and the park rules want it (car awake now,
         * or inside the park hold that started when the car was last seen awake / at the boot) */
        w->want_open = false;
        if (level && !rise) {
            w->lvl_open_n++;                                 /* 10u: opened by the level rule, no wake edge was seen */
        }
        w->lvl_cand = false;
        w->st = CN_WEB_ON;
        w->reason = CN_WEB_CLOSE_NONE;
        if (w->close_n != 0u) {
            w->reopen_ms = now - w->close_ms;                /* 10w diagnostics: close request -> this open (the AP start in the glue follows within the tick) */
        }
        w->open_ms = now;
        if (awake) {
            w->awake_ms = now;                               /* (an owner switch-on inside the park hold does NOT restart the hold) */
        }
        w->park_ref = true;
        w->opened_n++;
    } else {
        w->want_open = false;                                /* the park rules do not want the AP now: the request is spent, the next wake decides */
    }
}

uint32_t cn_webwin_park_left_s(const cn_webwin_t *w, uint32_t now)
{
    if (!w->permanent || w->st != CN_WEB_ON || !w->park_ref) {
        return 0;
    }
    if (w->awake_prev) {
        return UINT32_MAX;                                   /* the car is awake: no countdown */
    }
    uint32_t used = now - w->awake_ms;
    return used >= w->hold_ms ? 0u : (w->hold_ms - used + 999u) / 1000u;
}

bool cn_web_psk_valid(const char *s, size_t len)
{
    if (len == 0u) {
        return true;                                         /* empty: back to the open AP */
    }
    if (s == NULL || len < CN_WEB_PSK_MIN || len > CN_WEB_PSK_MAX) {
        return false;
    }
    for (size_t i = 0; i < len; i++) {
        unsigned char c = (unsigned char)s[i];
        if (c < 0x20u || c > 0x7Eu) {
            return false;                                    /* WPA2 passphrase: printable ASCII only (no NUL, no control, no UTF-8) */
        }
    }
    return true;
}

uint16_t cn_web_raw_interlock(const cn_ota_env_t *e, bool commit)
{
    return commit ? cn_ota_interlock_commit(true, e) : cn_ota_interlock_session(true, e);
}

void cn_webwin_tick(cn_webwin_t *w, uint32_t now, bool gate_open, const cn_ota_env_t *env)
{
    if (w->permanent) {
        perm_tick(w, now, env);                              /* the park rules; the OTA / gesture gate does not apply */
        return;
    }
    if (w->st == CN_WEB_CLOSING) {
        if ((int32_t)(now - w->end_ms) >= 0) {
            w->st = CN_WEB_OFF;
            wipe(w);
        }
        return;
    }
    if (w->st != CN_WEB_ON) {
        return;
    }
    if ((int32_t)(now - w->end_ms) >= 0) {
        cn_webwin_close(w, now, CN_WEB_CLOSE_EXPIRED);
    } else if (!gate_open) {
        cn_webwin_close(w, now, CN_WEB_CLOSE_GATE);
    } else {
        switch (cn_ota_interlock_session(true, env)) {
        case CN_OTA_OK: break;
        case CN_OTA_ERR_V12_RUNNING: cn_webwin_close(w, now, CN_WEB_CLOSE_V12_RUNNING); break;
        case CN_OTA_ERR_V12_LOW: cn_webwin_close(w, now, CN_WEB_CLOSE_V12_LOW); break;
        default: cn_webwin_close(w, now, env != NULL && env->car_awake ? CN_WEB_CLOSE_CAR : CN_WEB_CLOSE_BUS); break;
        }
    }
}

bool cn_webwin_ap_wanted(const cn_webwin_t *w)
{
    return w->st != CN_WEB_OFF;
}

/* 10v (root cause of the 10u "AP did not reopen"): the quiet deep sleep waits while the AP is wanted (ota_glue_set_web_hold) and, with this, also while the AP is
 * OFF only because of the user's page close (10w: until the 3 s level / 30 s rate limit reopens it) / the lockout hold (CN_WEB_LOCKOUT_HOLD_MS) and the radio-awake level runs. Before, the hold ended at the close, the
 * 10 min quiet-sleep grace (cn_fsm_defer_quiet_sleep) ended at the same instant as the 10 min user hold, the core won the race, slept, and the AP came back only
 * at the timer wake. Never held while the car is asleep (awake_prev is false: the radio-awake evidence of the last tick, the same one the level clock uses, so there is no gap between the CLOSING grace and the first OFF tick), the 12 V is low or the owner switch is off: those still let the adapter sleep. */
bool cn_webwin_sleep_hold(const cn_webwin_t *w)
{
    if (w->st != CN_WEB_OFF) {
        return false;                                        /* ON / CLOSING: cn_webwin_ap_wanted already holds */
    }
    return w->permanent && w->awake_prev && !w->v12_low_cand && !(w->owner_off && !w->once) &&
           (w->reason == CN_WEB_CLOSE_USER || w->reason == CN_WEB_CLOSE_LOCKOUT);
}

uint32_t cn_webwin_left_s(const cn_webwin_t *w, uint32_t now)
{
    if (w->st != CN_WEB_ON) {
        return 0;
    }
    int32_t d = (int32_t)(w->end_ms - now);
    return d > 0 ? ((uint32_t)d + 999u) / 1000u : 0u;
}

const char *cn_web_close_name(uint8_t reason)
{
    switch (reason) {
    case CN_WEB_CLOSE_NONE: return "open";
    case CN_WEB_CLOSE_EXPIRED: return "10 min window ended";
    case CN_WEB_CLOSE_BUS: return "CAN bus active";
    case CN_WEB_CLOSE_CAR: return "car awake";
    case CN_WEB_CLOSE_V12_RUNNING: return "12 V says running (>= 13 V)";
    case CN_WEB_CLOSE_V12_LOW: return "12 V too low";
    case CN_WEB_CLOSE_LOCKOUT: return "3 wrong tokens";
    case CN_WEB_CLOSE_GATE: return "OTA window / gesture window closed";
    case CN_WEB_CLOSE_USER: return "closed from the page";
    case CN_WEB_CLOSE_SESSION_END: return "update session ended";
    case CN_WEB_CLOSE_PARKED: return "car asleep for the whole park hold";
    case CN_WEB_CLOSE_OWNER: return "switched off by the owner (app)";
    default: return "?";
    }
}

bool cn_webwin_token_check(cn_webwin_t *w, const char *tok, uint32_t now)
{
    if (w->st == CN_WEB_OFF) {
        return false;
    }
    size_t len = tok != NULL ? strlen(tok) : 0u;
    unsigned diff = len != CN_WEB_TOKEN_HEX ? 1u : 0u;
    for (size_t i = 0; i < CN_WEB_TOKEN_HEX; i++) {          /* constant time over the full token length */
        unsigned c = (tok != NULL && i < len) ? (unsigned)(uint8_t)tok[i] : 0u;
        diff |= c ^ (unsigned)(uint8_t)w->token[i];
    }
    if (diff == 0u) {
        return true;
    }
    if (w->bad_tries < 255u) {
        w->bad_tries++;
    }
    if (w->bad_tries >= CN_WEB_MAX_BAD_TOKENS) {
        cn_webwin_close(w, now, CN_WEB_CLOSE_LOCKOUT);
    }
    return false;
}

/* ---------------------------------------------------------------- request authorisation */

static bool host_ok(const char *h)
{
    return h != NULL && (strcmp(h, CN_WEB_HOST_IP) == 0 || strcmp(h, CN_WEB_HOST_IP ":80") == 0);
}

static bool origin_ok(const char *o)
{
    return o != NULL && (strcmp(o, "http://" CN_WEB_HOST_IP) == 0 || strcmp(o, "http://" CN_WEB_HOST_IP ":80") == 0);
}

static bool referer_ok(const char *r)
{
    static const char a[] = "http://" CN_WEB_HOST_IP "/";
    static const char b[] = "http://" CN_WEB_HOST_IP ":80/";
    return r != NULL && (strncmp(r, a, sizeof a - 1u) == 0 || strncmp(r, b, sizeof b - 1u) == 0 || origin_ok(r));
}

int cn_web_authorize(cn_webwin_t *w, const cn_web_req_t *rq, bool need_token, uint32_t now)
{
    if (rq == NULL || rq->method == NULL || rq->path == NULL) {
        return 400;
    }
    bool get = strcmp(rq->method, "GET") == 0;
    bool post = strcmp(rq->method, "POST") == 0 || strcmp(rq->method, "PUT") == 0;
    if (!get && !post) {
        return 405;
    }
    if (!host_ok(rq->host)) {
        return 403;                                          /* DNS rebinding / foreign Host */
    }
    if (rq->origin != NULL) {
        if (!origin_ok(rq->origin)) {                        /* includes "null" */
            return 403;
        }
    } else if (post && rq->referer != NULL && !referer_ok(rq->referer)) {
        return 403;
    }
    if (w->st == CN_WEB_OFF || (post && w->st != CN_WEB_ON)) {
        return 423;
    }
    if (need_token && !w->permanent) {                       /* permanent mode: no token (owner decision 2026-12-03) */
        if (rq->token == NULL || rq->token[0] == '\0') {
            return 401;
        }
        if (!cn_webwin_token_check(w, rq->token, now)) {
            return w->st == CN_WEB_OFF ? 423 : 403;
        }
    }
    return 0;
}

/* ---------------------------------------------------------------- error table (the BLE codes, section 9) */

typedef struct { uint16_t code; const char *name; int http; } errrow_t;
static const errrow_t k_err[] = {
    { CN_OTA_OK, "ok", 200 },
    { CN_OTA_ERR_WINDOW_CLOSED, "OTA window closed", 409 },
    { CN_OTA_ERR_LINK_NOT_SECURE, "link not secure", 409 },
    { CN_OTA_ERR_BUS_ACTIVE, "CAN bus active / car awake / bus not quiet", 409 },
    { CN_OTA_ERR_V12_RUNNING, "12 V says running (>= 13 V)", 409 },
    { CN_OTA_ERR_V12_LOW, "12 V too low", 409 },
    { CN_OTA_ERR_BUSY, "another session exists", 409 },
    { CN_OTA_ERR_NO_KEYS, "no public key provisioned", 409 },
    { CN_OTA_ERR_BAD_LENGTH, "bad length", 400 },
    { CN_OTA_ERR_HDR_MAGIC, "not a CarNav package (header magic)", 422 },
    { CN_OTA_ERR_HDR_FORMAT, "unsupported package format", 422 },
    { CN_OTA_ERR_HDR_BOARD, "package is for another board", 422 },
    { CN_OTA_ERR_HDR_SIZE, "image size out of range", 422 },
    { CN_OTA_ERR_HDR_FIELDS, "header fields invalid", 422 },
    { CN_OTA_ERR_TX_ENABLED, "TX-enabled package refused", 422 },
    { CN_OTA_ERR_MOCK_MISMATCH, "mock / real build mismatch", 422 },
    { CN_OTA_ERR_DOWNGRADE, "version not newer (anti-rollback)", 422 },
    { CN_OTA_ERR_KEY_UNKNOWN, "signing key unknown", 422 },
    { CN_OTA_ERR_SIGNATURE, "signature invalid", 422 },
    { CN_OTA_ERR_CHUNK_GAP, "chunk gap", 500 },
    { CN_OTA_ERR_CHUNK_CRC, "chunk CRC", 500 },
    { CN_OTA_ERR_CHUNK_SEQ, "chunk sequence", 500 },
    { CN_OTA_ERR_CHUNK_OVERSIZE, "chunk oversize", 500 },
    { CN_OTA_ERR_CHUNK_LEN, "chunk length", 500 },
    { CN_OTA_ERR_INCOMPLETE, "image incomplete", 422 },
    { CN_OTA_ERR_HASH, "image hash mismatch", 422 },
    { CN_OTA_ERR_FWINFO, "fw-info record missing / different", 422 },
    { CN_OTA_ERR_FLASH, "flash write / image validation failed", 500 },
    { CN_OTA_ERR_TIMEOUT_IDLE, "idle timeout", 408 },
    { CN_OTA_ERR_TIMEOUT_TOTAL, "total time limit", 408 },
    { CN_OTA_ERR_ABORTED, "aborted", 409 },
    { CN_OTA_ERR_BAD_OPCODE, "bad opcode", 400 },
    { CN_OTA_ERR_BAD_STATE, "not allowed in this state", 409 },
    { CN_WEB_ERR_NO_MEM, "not enough free memory for WiFi", 503 },
    { CN_WEB_ERR_PERMANENT, "WiFi is permanent (no window, no token): join the CarNav AP directly", 409 },
    { CN_UP_E_LENGTH, "Content-Length / header length inconsistent", 400 },
    { CN_UP_E_TOOBIG, "upload larger than one OTA slot", 413 },
    { CN_UP_E_SESSION, "an update session already exists (BLE?)", 409 },
    { CN_UP_E_IO, "OTA task busy", 503 },
};

const char *cn_web_err_name(uint16_t code)
{
    for (size_t i = 0; i < sizeof k_err / sizeof k_err[0]; i++) {
        if (k_err[i].code == code) {
            return k_err[i].name;
        }
    }
    return "unknown error";
}

int cn_web_err_http(uint16_t code)
{
    for (size_t i = 0; i < sizeof k_err / sizeof k_err[0]; i++) {
        if (k_err[i].code == code) {
            return k_err[i].http;
        }
    }
    return 500;
}

/* ---------------------------------------------------------------- BLE WIFI_ON answers */

void cn_web_wifi_resp(uint16_t err, uint8_t state, uint8_t out[CN_OTA_RESP_LEN])
{
    memset(out, 0, CN_OTA_RESP_LEN);
    out[0] = CN_OTA_N_RESP;
    out[1] = CN_WEB_OP_WIFI_ON;
    out[2] = (uint8_t)(err & 0xFFu);
    out[3] = (uint8_t)(err >> 8);
    out[4] = state;
}

static uint8_t hexval(char c)
{
    return (uint8_t)(c >= 'a' ? c - 'a' + 10 : c - '0');
}

void cn_web_wifi_notify(const cn_webwin_t *w, uint32_t now, uint8_t out[CN_WEB_N_WIFI_LEN])
{
    uint32_t ttl = cn_webwin_left_s(w, now);
    memset(out, 0, CN_WEB_N_WIFI_LEN);
    out[0] = CN_WEB_N_WIFI;
    out[1] = (uint8_t)(ttl & 0xFFu);
    out[2] = (uint8_t)((ttl >> 8) & 0xFFu);
    for (size_t i = 0; i < CN_WEB_TOKEN_BYTES; i++) {
        out[3u + i] = (uint8_t)((hexval(w->token[2u * i]) << 4) | hexval(w->token[2u * i + 1u]));
    }
    memcpy(&out[3u + CN_WEB_TOKEN_BYTES], w->pw, CN_WEB_PW_LEN);
}
