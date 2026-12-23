/* SPDX-License-Identifier: Apache-2.0
 * Adapter state machine. Safer-reading decisions are marked "SAFER:" and listed in the README. */
#include "cn_adapter_fsm.h"

#include <string.h>

/* T1..T15 as data. T9 and T12 have one row per polling state. T15 is a full reset (cn_fsm_boot). */
const cn_transition_t cn_fsm_transitions[CN_N_TRANSITIONS] = {
    { 1, CN_ST_BOOT, CN_ST_LISTEN_ONLY_ASLEEP },
    { 2, CN_ST_BOOT, CN_ST_FAULT },
    { 3, CN_ST_BOOT, CN_ST_ADAPTER_SLEEP },
    { 4, CN_ST_LISTEN_ONLY_ASLEEP, CN_ST_CAR_AWAKE_PASSIVE },
    { 5, CN_ST_LISTEN_ONLY_ASLEEP, CN_ST_ADAPTER_SLEEP },
    { 6, CN_ST_CAR_AWAKE_PASSIVE, CN_ST_ACTIVE_POLLING },
    { 7, CN_ST_CAR_AWAKE_PASSIVE, CN_ST_CHARGING_POLLING },
    { 8, CN_ST_CAR_AWAKE_PASSIVE, CN_ST_LISTEN_ONLY_ASLEEP },
    { 9, CN_ST_ACTIVE_POLLING, CN_ST_CAR_AWAKE_PASSIVE },
    { 9, CN_ST_CHARGING_POLLING, CN_ST_CAR_AWAKE_PASSIVE },
    { 10, CN_ST_ACTIVE_POLLING, CN_ST_CHARGING_POLLING },
    { 11, CN_ST_CHARGING_POLLING, CN_ST_ACTIVE_POLLING },
    { 12, CN_ST_ACTIVE_POLLING, CN_ST_FAULT },
    { 12, CN_ST_CHARGING_POLLING, CN_ST_FAULT },
    { 13, CN_ST_FAULT, CN_ST_ADAPTER_SLEEP },
    { 14, CN_ST_FAULT, CN_ST_LISTEN_ONLY_ASLEEP },
    { 15, CN_ST_ADAPTER_SLEEP, CN_ST_BOOT },
};

bool cn_fsm_transition_allowed(cn_state_t from, cn_state_t to)
{
    for (size_t i = 0; i < CN_N_TRANSITIONS; i++) {
        if (cn_fsm_transitions[i].from == from && cn_fsm_transitions[i].to == to) {
            return true;
        }
    }
    return false;
}

static bool is_polling_state(cn_state_t s)
{
    return s == CN_ST_ACTIVE_POLLING || s == CN_ST_CHARGING_POLLING;
}

bool cn_fsm_is_polling(const cn_fsm_t *f) { return is_polling_state(f->state); }

static bool expired(uint32_t now, uint32_t deadline)
{
    return (int32_t)(now - deadline) >= 0;
}

static bool charging_now(const cn_fsm_t *f)
{
    return f->charge_state == 2u || f->charge_state == 3u;   /* AC or DC */
}

static void set_error(cn_fsm_t *f, uint16_t code)
{
    f->last_error = code;
    cn_hal_event(f->hal, CN_EV_ERROR, code);
}

/* B1: forget everything we believe about the vehicle (stop, fault, sleep, reset, T8). Unknown counts as
 * "not ready / not charging" for T_PARK_CAP and as "not charging" for DRIVE_OFF. */
static void clear_vehicle_state(cn_fsm_t *f)
{
    f->charge_state = 0xFFu;
    f->drive_state = 0xFFu;
    f->drive_was_active = false;
    f->drive_fell_off = false;
    f->charging_reads = 0;
    f->notcharging_reads = 0;
    f->unknown_acc_ms = 0;
}

static void age_vehicle_state(cn_fsm_t *f, uint32_t now)
{
    if (f->drive_state != 0xFFu &&
        (uint32_t)(now - f->drive_ts) > CN_STATE_AGE_FACTOR * f->drive_interval_ms) {
        f->drive_state = 0xFFu;
        f->drive_fell_off = false;
    }
    if (f->charge_state != 0xFFu &&
        (uint32_t)(now - f->charge_ts) > CN_STATE_AGE_FACTOR * f->charge_interval_ms) {
        f->charge_state = 0xFFu;
        f->charging_reads = 0;
        f->notcharging_reads = 0;
    }
}

/* The only way the state changes. Rejects anything that is not a row of the table. */
static bool go(cn_fsm_t *f, uint8_t tid, cn_state_t to)
{
    for (size_t i = 0; i < CN_N_TRANSITIONS; i++) {
        const cn_transition_t *t = &cn_fsm_transitions[i];
        if (t->id == tid && t->from == f->state && t->to == to) {
            cn_state_t from = f->state;
            f->state = to;
            f->state_since_ms = f->now;
            f->charging_reads = 0;
            f->notcharging_reads = 0;
            cn_gate_set_state(&f->gate, (uint8_t)to);
            cn_hal_event(f->hal, CN_EV_STATE, ((uint32_t)from << 8) | (uint32_t)to);
            return true;
        }
    }
    f->illegal_transitions++;
    return false;
}

static void on_gate_hard(void *ctx, cn_gate_result_t r)
{
    (void)r;
    cn_fsm_t *f = (cn_fsm_t *)ctx;
    f->gate_violation = true;
    set_error(f, CN_ERR_GATE_REJECT);
    if (is_polling_state(f->state)) {
        cn_gate_lock(&f->gate);                    /* L2: lock at once, FAULT follows at the next evaluate */
    }
}

/* M5: the gate asks for the stop mask before it authorises any request */
static uint32_t stop_mask(const cn_fsm_t *f, uint32_t now);
static bool gate_stop_check(void *ctx, uint32_t now)
{
    const cn_fsm_t *f = (const cn_fsm_t *)ctx;
    return is_polling_state(f->state) && stop_mask(f, now) != 0u;
}

/* ---- controller mode (M3) ------------------------------------------------------------- */

/* Get the controller out of NORMAL mode no matter what: listen-only, else stopped, else the HAL's
 * hard reset (driver uninstalled, transceiver standby). Returns false if the controller may still be
 * in NORMAL mode; mode_unsafe is then retried at every evaluate. */
static bool force_listen_only(cn_fsm_t *f)
{
    const cn_hal_t *h = f->hal;
    if (h->can_set_mode(h->ctx, CN_CAN_LISTEN_ONLY) == 0) {
        f->mode_unsafe = false;
        return true;
    }
    cn_hal_event(h, CN_EV_MODE_FAULT, (uint32_t)CN_CAN_LISTEN_ONLY);
    set_error(f, CN_ERR_CAN_MODE);
    if (h->can_set_mode(h->ctx, CN_CAN_STOPPED) == 0) {
        f->mode_unsafe = false;
        return true;
    }
    cn_hal_event(h, CN_EV_MODE_FAULT, (uint32_t)CN_CAN_STOPPED);
    if (h->can_hard_reset != NULL && h->can_hard_reset(h->ctx) == 0) {
        f->mode_unsafe = false;
        return true;
    }
    f->mode_unsafe = true;
    return false;
}

/* ---- fault ---------------------------------------------------------------------------- */

static void enter_fault(cn_fsm_t *f, uint16_t code)
{
    cn_gate_lock(&f->gate);                                /* gate first */
    if (!force_listen_only(f)) {
        code = CN_ERR_CAN_MODE;
    }
    clear_vehicle_state(f);
    uint8_t tid = f->state == CN_ST_BOOT ? 2u : 12u;
    bool was_polling = is_polling_state(f->state);
    if (f->state != CN_ST_FAULT && !go(f, tid, CN_ST_FAULT)) {
        return;
    }
    f->fault_latched = true;
    f->draining = false;
    set_error(f, code);
    cn_hal_event(f->hal, CN_EV_FAULT, code);
    if (was_polling) {
        if (f->faults_24h < 255u) {
            f->faults_24h++;
        }
        if (f->faults_24h >= CN_FAULTS_24H_LATCH) {
            cn_hal_event(f->hal, CN_EV_NVS_FAULT_LATCH, f->faults_24h);
        }
    }
}

static uint16_t can_error_code(const cn_can_status_t *st)
{
    if (st->bus_off) {
        return CN_ERR_BUS_OFF;
    }
    return CN_ERR_ERROR_PASSIVE;   /* error-passive, error frame, RX error, TEC > 0 */
}

static bool can_error(const cn_can_status_t *st)
{
    return st->bus_off || st->error_passive || st->rx_error || st->error_frame || st->tec > 0u;
}

/* ---- deep sleep ----------------------------------------------------------------------- */

/* H2: enter_deep_sleep must not return on target. If it does, the CPU is awake on the 12 V battery:
 * retry with backoff (1 s, 2 s, 4 s), then ask the HAL for a chip reset (comes back through BOOT and
 * T3/T5); if even that returns, keep trying once a minute. */
static void try_deep_sleep(cn_fsm_t *f)
{
    f->sleep_pending = false;
    f->hal->enter_deep_sleep(f->hal->ctx, f->sleep_timer_wake);
    /* we are still running: the entry failed */
    if (f->sleep_fails < 255u) {
        f->sleep_fails++;
    }
    cn_hal_event(f->hal, CN_EV_SLEEP_FAIL, f->sleep_fails);
    if (f->sleep_fails > CN_SLEEP_RETRY_MAX) {
        set_error(f, CN_ERR_SLEEP_FAIL);        /* event-only while retrying; an error once the reset is requested */
    }
    f->sleep_pending = true;
    uint32_t now = f->hal->clock_ms(f->hal->ctx);
    if (f->sleep_fails > CN_SLEEP_RETRY_MAX) {
        f->sleep_retry_at = now + CN_SLEEP_RESET_REPEAT_MS;
        if (f->hal->reset_request != NULL) {
            f->hal->reset_request(f->hal->ctx);          /* must not return on target */
        }
    } else {
        f->sleep_retry_at = now + (CN_SLEEP_RETRY_MS << (f->sleep_fails - 1u));
    }
}

static void enter_sleep(cn_fsm_t *f, uint8_t tid, bool timer_wake)
{
    cn_gate_close(&f->gate);
    if (go(f, tid, CN_ST_ADAPTER_SLEEP)) {
        clear_vehicle_state(f);
        cn_hal_event(f->hal, CN_EV_BLE, 0);
        cn_hal_event(f->hal, CN_EV_SLEEP, timer_wake ? 1u : 0u);
        f->sleep_timer_wake = timer_wake;
        f->sleep_tid = tid;
        f->sleep_fails = 0;
        if (f->hal->wake_summary != NULL) {      /* MED-C: once per awake period, before the first sleep attempt */
            cn_wake_summary_t ws;
            ws.timer_wake_boot = f->boot.wake == CN_WAKE_TIMER;
            ws.hv_confirmed = f->boot.hv_wake_confirmed;
            ws.foreign_frames = f->wake_frames;
            ws.phone_bonded = f->wake_phone;
            ws.awake_ms = (uint32_t)(f->now - f->boot_ms);
            f->hal->wake_summary(f->hal->ctx, &ws);
        }
        try_deep_sleep(f);
    }
}

static void latch_uv(cn_fsm_t *f, bool announce)
{
    if (!f->uv_guard || announce) {
        cn_hal_event(f->hal, CN_EV_UV_LATCH, 0);
    }
    f->uv_guard = true;
    set_error(f, CN_ERR_UNDERVOLTAGE);
}

/* ---- stop conditions (4.5) ------------------------------------------------------------ */

#define BIT(r) (1u << (unsigned)(r))

/* 10p: the app lease. Only a BLE-requested batch has one (a web batch is kept alive by the page's own posts). */
static bool lease_expired(const cn_fsm_t *f, uint32_t now)
{
    uint32_t age = (uint32_t)(now - f->app_seen_ms);
    return f->batch_mode && f->ble_batch && f->profile != (uint8_t)CN_PROFILE_OFF && (int32_t)age >= 0 && age > CN_APP_LEASE_MS;
}

static uint32_t stop_mask(const cn_fsm_t *f, uint32_t now)
{
    uint32_t m = 0;
    bool charging = charging_now(f);
    if (cn_car_awake_sleep_drop(&f->aw)) {
        m |= BIT(CN_STOP_SLEEP_DROP);
    }
    /* 2026-12-04: no 12 V PERMIT: the car's 12 V level says nothing reliable about "unlocked" on the ID.3 (a charging car shows 14.9 V locked too).
     * Polling is started and stopped by the user's permit (app screen, EV trip, web Start/Stop); every stop takes it back.
     * 2026-12-14 (10r): the 12 V level is a BLOCK only (cn_lockgate.h): below CN_LOCK_V_BLOCK_MV, a fall of more than 1 V within 30 s, an unrecovered latch or
     * no reading at all stops every request at once (reason CN_STOP_V12_OFF, no drain) and keeps try_open / the gate shut. The bypass while AC charging is
     * decided inside cn_lockgate_state. This is the one place every request path passes: the gate (gate_stop_check), cn_fsm_request_permit and try_open. */
    if (cn_lockgate_state(&f->lg, now) != CN_LG_OPEN) {
        m |= BIT(CN_STOP_V12_OFF);
    }
    if (f->stop_silent) {
        m |= BIT(CN_STOP_ECU_SILENT);
    }
    if (f->stop_nrc) {
        m |= BIT(CN_STOP_FIRST_NRC);
    }
    /* B1, level-triggered (SAFER): a FRESH drive state of "off" after a fresh non-off one in this
     * polling session, while not (freshly) charging. Stale / unknown values never hold it off. */
    if (f->drive_state == 0u && f->drive_was_active && !charging) {
        m |= BIT(CN_STOP_DRIVE_OFF);
    }
    if (!f->silent_bus && cn_car_awake_quiet_ms(&f->aw, now) >= CN_STOP_QUIET_MS) {   /* silent bus: quiet is normal; with the request gone the stop reason is APP (and it drains), not QUIET */
        m |= BIT(CN_STOP_BUS_QUIET);
    }
    if (f->profile == (uint8_t)CN_PROFILE_OFF || (!f->web_poll && (!f->ble_connected || !f->ble_bonded)) || lease_expired(f, now)) {
        m |= BIT(CN_STOP_APP);
    }
    if (f->park_acc_ms >= CN_T_PARK_CAP_MS && f->drive_state != 2u && !charging) {
        m |= BIT(CN_STOP_PARK_CAP);
    }
    if (cn_fsm_backoff_active(f, now)) {
        m |= BIT(CN_STOP_BACKOFF);
    }
    if (!f->adc_fault && f->v12_mv < CN_V_CRANK_MV) {      /* a real undervoltage only (protects the 12 V battery); a failed ADC is no stop */
        m |= BIT(CN_STOP_V12_LOW);
    }
    if (!f->silent_bus && !cn_car_awake_qualified(&f->aw)) {      /* 2026-12-04: silent bus (the car): the request itself is the reason to poll */
        m |= BIT(CN_STOP_QUALIFY_LOST);     /* SAFER: not in the 4.5 table, but the gate would refuse anyway */
    }
    if (f->unknown_acc_ms >= CN_T_UNKNOWN_CAP_MS) {
        m |= BIT(CN_STOP_STATE_UNKNOWN);    /* SAFER (H-1): never poll on for long without knowing the car state */
    }
    return m;
}

static void do_stop(cn_fsm_t *f, cn_stop_reason_t reason)
{
    uint8_t from_tid = 9;
    cn_gate_close(&f->gate);                               /* 1. close the gate first */
    f->draining = false;
    cn_hal_event(f->hal, CN_EV_STOP, (uint32_t)reason);
    f->last_stop = (uint8_t)reason;
    f->last_stop_ms = f->now;
    f->have_stop = true;
    f->stop_count++;
    /* 2026-12-04: the permit to poll is ONE-SHOT. Every stop (a locked car, a voltage drop, a quiet bus, the app gone, ...) takes it
     * back: nothing polls again until the app (user entered the screen) or the web page (Start) asks again. */
    if (f->batch_mode) {
        f->profile = (uint8_t)CN_PROFILE_OFF;      /* a request is ONE batch: every stop takes it back, nothing resumes by itself */
        f->batch_done = false;
        f->batch_until = 0u;
        f->web_poll = false;
        cn_gate_set_app(&f->gate, f->ble_bonded);
    }
    f->ble_batch = false;
    f->cut_now = false;
    f->stop_silent = false;                                /* 10r: the stop that was due has happened */
    f->stop_nrc = false;
    f->first_req_pending = false;
    if (reason != CN_STOP_APP) {
        cn_car_awake_reset_qualify(&f->aw, f->now);        /* SAFER: requalify after every non-app stop */
    }
    if (reason == CN_STOP_PARK_CAP) {
        f->park_hold = true;
        f->park_hold_until = f->now + CN_PARK_HOLD_MS;
        f->park_acc_ms = 0;
    }
    if (reason == CN_STOP_STATE_UNKNOWN) {
        f->park_hold = true;                               /* idle until the hold ends or the bus goes quiet (T8) */
        f->park_hold_until = f->now + CN_UNKNOWN_HOLD_MS;
    }
    /* 2. then listen-only. No frame of any kind (not even a session reset) after this point.
     * SAFER: the optional 0x10 0x01 on app loss (spec 4.5) is NOT sent: INV-1/INV-7 and T9 say none. */
    clear_vehicle_state(f);                                /* B1: nothing we knew survives a stop */
    if (!force_listen_only(f)) {                           /* M3: fallback chain, else FAULT with the gate locked */
        enter_fault(f, CN_ERR_CAN_MODE);
        return;
    }
    (void)go(f, from_tid, CN_ST_CAR_AWAKE_PASSIVE);
}

static void step_polling(cn_fsm_t *f, uint32_t now, uint32_t dt)
{
    bool charging = charging_now(f);
    if (f->drive_state == 2u || charging) {
        f->park_acc_ms = 0;
    } else if (f->park_acc_ms < 0x7FFFFFFFu) {
        f->park_acc_ms += dt;
    }

    /* H-1: unknown drive state (and not known to be charging) accumulates; any known value resets it */
    if (f->drive_did != CN_DID_NONE && f->drive_state == 0xFFu && !charging) {
        if (f->unknown_acc_ms < 0x7FFFFFFFu) {
            f->unknown_acc_ms += dt;
        }
    } else {
        f->unknown_acc_ms = 0;
    }

    if (f->batch_mode && (f->batch_done || (f->batch_until != 0u && expired(now, f->batch_until)))) {         /* 2026-12-04: the batch is complete (or its time is up): end it, no fault, no backoff */
        do_stop(f, CN_STOP_BATCH_DONE);
        return;
    }
    if (lease_expired(f, now)) {
        f->cut_now = true;
        f->lease_expiries++;
    }
    uint32_t m = stop_mask(f, now);
    if (m != 0u) {
        cn_stop_reason_t reason = CN_STOP_NONE;
        for (unsigned r = 1; r <= (unsigned)CN_STOP_FIRST_NRC; r++) {
            if ((m & (1u << r)) != 0u) {
                reason = (cn_stop_reason_t)r;
                break;
            }
        }
        if ((m & BIT(CN_STOP_V12_LOW)) != 0u) {
            reason = CN_STOP_V12_LOW;               /* 10r: below the crank level is the more specific reason than the lock gate's CN_STOP_V12_OFF */
        }
        if (m == BIT(CN_STOP_APP) && cn_gate_outstanding(&f->gate) && !f->cut_now) {
            /* app lost mid-transaction: finish the current ISO-TP transaction (flow control
             * included), at most 1 s, accept no new request (spec 4.7) */
            if (!f->draining) {
                f->draining = true;
                f->drain_deadline = now + CN_DRAIN_MAX_MS;
                cn_gate_set_draining(&f->gate, true);
            }
            if (expired(now, f->drain_deadline)) {
                do_stop(f, CN_STOP_APP);
            }
        } else {
            do_stop(f, reason);
        }
        return;
    }
    if (f->draining) {
        f->draining = false;
        cn_gate_set_draining(&f->gate, false);
    }

    if (f->state == CN_ST_ACTIVE_POLLING && f->charging_reads >= 2u) {
        (void)go(f, 10, CN_ST_CHARGING_POLLING);
    } else if (f->state == CN_ST_CHARGING_POLLING && f->notcharging_reads >= 2u && f->drive_state == 2u) {
        (void)go(f, 11, CN_ST_ACTIVE_POLLING);
    }
}

/* ---- passive states ------------------------------------------------------------------- */

static void try_open(cn_fsm_t *f, uint32_t now)
{
    if (f->fault_latched || f->park_hold || f->profile == (uint8_t)CN_PROFILE_OFF || f->mode_unsafe ||
        f->gate.locked || can_error(&f->canst)) {
        return;
    }
    /* 2026-12-04: no 12 V condition to open (see stop_mask): the permit is the only start */
    if (stop_mask(f, now) != 0u) {     /* includes: qualified, bonded link, backoff, quiet, V12 floor */
        return;
    }
    if (cn_hal_tx_disabled(f->hal)) {
        /* 2026-11-18: this build cannot transmit (the real transmit is commented out). Everything else says "poll", so
         * the app asked for data while the car is awake: stay passive in listen-only, never NORMAL mode (no ACK, no
         * error frame), no FAULT, no retry. Reported once per boot as CN_ERR_TX_DISABLED, not as a bus error. */
        if (f->tx_disabled_blocks < 0xFFFFFFFFu) {
            f->tx_disabled_blocks++;
        }
        if (!f->tx_disabled_reported) {
            f->tx_disabled_reported = true;
            set_error(f, CN_ERR_TX_DISABLED);
        }
        return;
    }
    bool chg = f->profile == (uint8_t)CN_PROFILE_CHARGING || charging_now(f);
    uint8_t tid = chg ? 7u : 6u;
    cn_state_t to = chg ? CN_ST_CHARGING_POLLING : CN_ST_ACTIVE_POLLING;
    if (!go(f, tid, to)) {
        return;
    }
    f->drive_fell_off = false;
    f->first_req_pending = true;                           /* 10r: the next final answer is the first request of this batch */
    f->stop_silent = false;
    f->stop_nrc = false;
    /* gate stays closed until the controller really is in normal mode */
    if (f->hal->can_set_mode(f->hal->ctx, CN_CAN_NORMAL) != 0) {
        enter_fault(f, CN_ERR_CAN_MODE);
        return;
    }
    (void)cn_gate_open(&f->gate);
}

static void step_passive(cn_fsm_t *f, uint32_t now)
{
    if (cn_car_awake_quiet_ms(&f->aw, now) >= CN_T_QUIET_MS) {          /* T8 */
        if (go(f, 8, CN_ST_LISTEN_ONLY_ASLEEP)) {
            f->park_acc_ms = 0;
            f->park_hold = false;
            clear_vehicle_state(f);
            cn_gate_new_cycle(&f->gate);
        }
        return;
    }
    if (f->park_hold && expired(now, f->park_hold_until)) {
        f->park_hold = false;
    }
    try_open(f, now);                                                     /* T6 / T7 */
}

/* MED-C: a confirmed voltage wake (timer wake whose HAL fast path confirmed the voltage) that so far saw NO frame at all
 * and never had a bonded phone: it only listens for CN_QUIET_WAKE_LISTEN_MS (the quiet clock runs from boot) and then
 * sleeps. In voltage-poll mode this is the only way a timer wake can be quiet, because the fast path already did the
 * voltage check: the 250 ms branch in step_boot (timer wake, quiet, NOT confirmed) is live only in the RXD wake mode. */
static bool quiet_wake(const cn_fsm_t *f)
{
    return f->boot.wake == CN_WAKE_TIMER && f->boot.hv_wake_confirmed && f->wake_frames == 0u && !f->wake_phone &&
           !f->ble_connected;
}

static void step_asleep(cn_fsm_t *f, uint32_t now)
{
    if (f->sleep_requested && !f->hold_awake) {                           /* T5 (request); deferred while held */
        f->sleep_requested = false;
        enter_sleep(f, 5, !f->uv_guard && !f->adc_fault);
        return;
    }
    if (cn_car_awake_wake_detected(&f->aw)) {                             /* T4 */
        f->sleep_requested = false;                                       /* round 4: a request deferred by a hold is stale once the car woke */
        (void)go(f, 4, CN_ST_CAR_AWAKE_PASSIVE);
        return;
    }
    uint32_t quiet = cn_car_awake_quiet_ms(&f->aw, now);
    bool low = !f->adc_fault && f->v12_mv < CN_V_UV_SLEEP_MV && quiet >= CN_T_QUIET_MS;
    if (low) {                                                            /* T5 (undervoltage) */
        if (!f->uv_cand) {
            f->uv_cand = true;
            f->uv_since = now;
        } else if ((uint32_t)(now - f->uv_since) >= CN_UV_HOLD_MS) {
            latch_uv(f, true);
            enter_sleep(f, 5, false);                                     /* CAN wake only */
            return;
        }
    } else {
        f->uv_cand = false;
    }
    uint32_t limit = f->ble_connected ? CN_QUIET_SLEEP_BLE_MS : CN_QUIET_SLEEP_NO_BLE_MS;
    if (quiet_wake(f)) {
        limit = CN_QUIET_WAKE_LISTEN_MS;                                  /* MED-C: short listen window, then sleep */
    }
    if (quiet >= limit && !f->hold_awake) {                               /* T5 (quiet); deferred while held (OTA) */
        if (!f->quiet_grace || expired(f->hal->clock_ms(f->hal->ctx), f->quiet_not_before)) {   /* 2026-12-10i: and for one quiet period after the web hold ended */
            enter_sleep(f, 5, !f->uv_guard && !f->adc_fault);                // M2: ADC unknown = CAN wake only
        }
    }
}

static void step_boot(cn_fsm_t *f)
{
    if (!f->boot.init_ok) {
        /* the spec has no code for init failure; 0x0003 (bring-up / bitrate) is the closest */
        enter_fault(f, CN_ERR_BITRATE);                                   /* T2 */
        return;
    }
    if (f->boot.wdt_resets_1h >= CN_WDT_RESETS_FAULT || f->boot.fault_latched_nvs) {
        enter_fault(f, f->last_error);                                    /* T2 (SAFER: NVS latch also) */
        return;
    }
    /* quiet = we listened (a drain happened) and no frame arrived for >= 250 ms. The quiet clock
     * starts at boot, so a busy bus (a frame in every 100 ms tick) is never quiet. */
    bool quiet = f->drained && cn_car_awake_quiet_ms(&f->aw, f->now) >= CN_BOOT_QUIET_CHECK_MS;
    if (f->boot.wake == CN_WAKE_TIMER && (uint32_t)(f->now - f->boot_ms) < CN_BOOT_QUIET_CHECK_MS) {
        return;                 /* timer wake: listen first, the bus may be quiet (V12 check only) */
    }
    uint16_t thr = f->boot.uv_guard_latched ? (uint16_t)CN_V_UV_CLEAR_MV : (uint16_t)CN_V_UV_SLEEP_MV;
    if (f->v12_mv >= thr) {
        if (f->boot.wake == CN_WAKE_TIMER && quiet && !f->boot.hv_wake_confirmed) {
            enter_sleep(f, 3, !f->boot.uv_guard_latched);                 /* V12 check only, never transmit */
        } else if (f->boot.uv_guard_latched && f->boot.wake != CN_WAKE_CAN && f->boot.wake != CN_WAKE_POWERON &&
                   !f->boot.hv_wake_confirmed) {
            /* guard clears only after a CAN wake, a power-on reset (re-plug) or a timer wake whose HAL fast path
             * confirmed V12 >= clear level for the confirm time (MED-4, voltage-poll mode): else stay latched */
            if (quiet) {
                enter_sleep(f, 3, false);
            }
        } else {
            if (f->hal->can_set_mode(f->hal->ctx, CN_CAN_LISTEN_ONLY) != 0) {
                enter_fault(f, CN_ERR_BITRATE);
                return;
            }
            if (f->boot.uv_guard_latched) {
                f->uv_guard = false;
                cn_hal_event(f->hal, CN_EV_UV_CLEAR, 0);
            }
            if (go(f, 1, CN_ST_LISTEN_ONLY_ASLEEP)) {                     /* T1 */
                cn_hal_event(f->hal, CN_EV_BLE, 1);
            }
        }
    } else if (quiet) {                                                   /* T3 */
        if (!f->adc_fault) {                                              // M2: a broken ADC is not an undervoltage
            latch_uv(f, !f->boot.uv_guard_latched);
        }
        enter_sleep(f, 3, false);
    }
    /* else: low voltage but the bus is busy: wait in BOOT, gate closed */
}

static void step_fault(cn_fsm_t *f, uint32_t now)
{
    if (cn_car_awake_quiet_ms(&f->aw, now) >= CN_FAULT_SLEEP_QUIET_MS) {  /* T13 */
        enter_sleep(f, 13, !f->uv_guard && !f->adc_fault);
    }
}

/* ---- evaluation and tick -------------------------------------------------------------- */

/* M2: plausibility of the 12 V reading. Returns the value the rest of the core may use; an invalid
 * reading becomes 0 mV = "V12 unknown": no qualify second, gate closed (V12_LOW stop), CAN-wake-only
 * sleep. Detects: out of range (0, 0xFFFF, rails), a jump of more than 2 V between two samples, and an
 * identical reading for 20 s while the bus is active (stuck-high or stuck-low). */
static uint16_t adc_filter(cn_fsm_t *f, uint16_t raw, uint32_t now)
{
    uint32_t why = 0u;                                   /* diagnostic only: 1 range, 2 jump, 3 stuck */
    bool bad = raw < CN_ADC_MIN_MV || raw > CN_ADC_MAX_MV;
    if (bad) {
        why = 1u;
    }
    if (f->adc_have_prev) {
        uint16_t d = raw > f->adc_prev_raw ? (uint16_t)(raw - f->adc_prev_raw) : (uint16_t)(f->adc_prev_raw - raw);
        if (d > CN_ADC_MAX_JUMP_MV) {
            bad = true;
            if (why == 0u) {
                why = 2u;
            }
        }
    }
    if (!f->adc_have_prev || raw != f->adc_prev_raw) {
        f->adc_same_since = now;
    }
    f->adc_have_prev = true;
    f->adc_prev_raw = raw;
    bool stuck = false;
    if (!bad && (uint32_t)(now - f->adc_same_since) >= CN_ADC_STUCK_MS &&
        cn_car_awake_rate_1s(&f->aw) >= CN_R_AWAKE) {
        bad = true;
        stuck = true;
        why = 3u;
    }
    /* 2026-12-04: a glitch is not a fault. Range / jump samples build a score (good samples lower it): the fault starts at CN_ADC_FAULT_SCORE
     * (a floating pin gives it after 3 samples = 300 ms), a lone step or spike never does. The stuck reading is a fault at once (20 s already). */
    if (bad && !stuck) {
        if (f->adc_bad_score < 250u) {
            f->adc_bad_score++;
        }
        if (f->adc_bad_score < CN_ADC_FAULT_SCORE) {
            return f->adc_last_good;                   /* 0 = none yet: unknown */
        }
    } else if (!bad) {
        if (f->adc_bad_score > 0u) {
            f->adc_bad_score--;
        }
        f->adc_last_good = raw;
    }
    /* event argument: bit 0 = start(1)/end(0) as before, bits 8..15 = reason (start only), bits 16..31 = this raw reading in mV */
    if (bad && !f->adc_fault) {
        cn_hal_event(f->hal, CN_EV_ADC_FAULT, 1u | (why << 8) | ((uint32_t)raw << 16));
        set_error(f, CN_ERR_ADC);
    } else if (!bad && f->adc_fault) {
        cn_hal_event(f->hal, CN_EV_ADC_FAULT, (uint32_t)raw << 16);
    }
    f->adc_fault = bad;
    return bad ? 0u : raw;
}

/* H1: apply what the BLE task posted (owner task only) */
static void apply_mailbox(cn_fsm_t *f)
{
    /* MED-1: ONE atomic exchange takes the whole mailbox, so a post can never fall between a load and a clear.
     * Bit 3 is a sticky "a disconnect happened since the last tick": it is applied first, so a disconnect
     * followed by a reconnect inside one tick still resets the profile (spec 4.7). */
    unsigned b = atomic_exchange_explicit(&f->mb_ble, 0u, memory_order_acq_rel);
    if ((b & 4u) != 0u) {
        if ((b & 8u) != 0u && (b & 1u) != 0u) {
            cn_fsm_set_ble(f, false, false);
        }
        cn_fsm_set_ble(f, (b & 1u) != 0u, (b & 2u) != 0u);
    }
    if (atomic_exchange_explicit(&f->mb_seen, 0u, memory_order_acq_rel) != 0u) {
        f->app_seen_ms = f->hal->clock_ms(f->hal->ctx);      /* 10p: an accepted Control write renews the app lease */
    }
    unsigned p = atomic_exchange_explicit(&f->mb_profile, 0u, memory_order_acq_rel);
    if ((p & 0x100u) != 0u) {
        (void)cn_fsm_set_profile(f, (uint8_t)(p & 0xFFu));
    }
    unsigned w = atomic_exchange_explicit(&f->mb_web, 0u, memory_order_acq_rel);
    if (w == 4u) {
        if (f->profile == (uint8_t)CN_PROFILE_OFF) {
            (void)cn_fsm_set_profile(f, (uint8_t)CN_PROFILE_DASHBOARD);      /* 10p: a BLE batch (web_poll stays false): the link loss / the lease end it */
        }
    } else if (w == 2u) {
        cn_fsm_set_web_poll(f, true);
    } else if (w == 3u) {
        (void)cn_fsm_set_web_poll_profile(f, true, (uint8_t)CN_PROFILE_CHARGING);     /* 2026-12-10h: the web page's Charge section */
    } else if (w == 1u) {
        cn_fsm_set_web_poll(f, false);
    }
    unsigned r = atomic_exchange_explicit(&f->mb_req, 0u, memory_order_acq_rel);
    if ((r & 1u) != 0u) {
        (void)cn_fsm_request_sleep(f);
    }
    if ((r & 2u) != 0u) {
        (void)cn_fsm_clear_fault(f, f->ble_bonded);
    }
    if ((r & 4u) != 0u) {
        set_error(f, CN_ERR_BLE_AUTH);             /* round-2 LOW-10: reaches Status last_error, nothing else changes */
    }
}

static void withdraw_request(cn_fsm_t *f)
{
    f->profile = (uint8_t)CN_PROFILE_OFF;
    f->web_poll = false;
    f->batch_done = false;
    f->batch_until = 0u;
    f->ble_batch = false;
    f->cut_now = false;
    if (f->lock_refusals < 0xFFFFFFFFu) {
        f->lock_refusals++;
    }
    cn_gate_set_app(&f->gate, f->ble_bonded);
    cn_hal_event(f->hal, CN_EV_STOP, (uint32_t)CN_STOP_V12_OFF);
}

static void evaluate(cn_fsm_t *f)
{
    if (f->state == CN_ST_ADAPTER_SLEEP) {
        /* nothing runs except the retry of a failed deep-sleep entry (H2) */
        uint32_t t = f->hal->clock_ms(f->hal->ctx);
        f->now = t;
        if (f->sleep_pending && expired(t, f->sleep_retry_at)) {
            try_deep_sleep(f);
        }
        return;
    }
    uint32_t now = f->hal->clock_ms(f->hal->ctx);
    uint32_t dt = f->evaluated ? (uint32_t)(now - f->last_eval_ms) : 0u;
    f->now = now;
    f->last_eval_ms = now;
    f->evaluated = true;
    f->v12_mv = adc_filter(f, f->hal->adc_v12_mv(f->hal->ctx), now);
    cn_lockgate_update(&f->lg, now, f->v12_mv, !f->adc_fault && f->v12_mv != 0u);      /* 10r: before anything reads the stop mask */
    uint8_t lgs = cn_lockgate_state(&f->lg, now);
    atomic_store_explicit(&f->lock_pub, (unsigned)lgs, memory_order_release);
    if (!is_polling_state(f->state)) {
        f->stop_silent = false;                    /* 10r: only a running batch can be told to stop by the answers */
        f->stop_nrc = false;
        f->first_req_pending = false;
        if (lgs != CN_LG_OPEN && f->profile != (uint8_t)CN_PROFILE_OFF) {
            /* 10r: a request that is waiting for its session (or that arrived this tick) is WITHDRAWN while the car is locked / asleep by the 12 V rule: it must never
             * open late, when the 12 V comes back (the owner has to ask again) */
            withdraw_request(f);
        }
    }
    if (!is_polling_state(f->state) && lease_expired(f, now)) {
        f->profile = (uint8_t)CN_PROFILE_OFF;      /* 10p: a BLE request that waited for its session while the app went silent is withdrawn (never opens late) */
        f->batch_done = false;
        f->batch_until = 0u;
        f->ble_batch = false;
        f->cut_now = false;
        f->lease_expiries++;
    }
    cn_car_awake_set_permit(&f->aw, f->profile != (uint8_t)CN_PROFILE_OFF && (f->ble_bonded || f->web_poll));
    age_vehicle_state(f, now);                     /* B1: stale values become unknown */
    cn_can_status_t st;
    memset(&st, 0, sizeof st);
    f->hal->can_status(f->hal->ctx, &st);
    f->canst = st;
    if (can_error(&st)) {                          /* L1: any CAN error, in any state, keeps the bitrate unconfirmed */
        cn_car_awake_on_rx_error(&f->aw, now);
    }
    cn_car_awake_tick(&f->aw, now, f->v12_mv);
    if (f->backoff && expired(now, f->backoff_until)) {
        f->backoff = false;
    }

    /* M3: the controller must be in NORMAL mode exactly in the polling states */
    if (f->hal->can_get_mode != NULL) {
        int gm = f->hal->can_get_mode(f->hal->ctx);
        if (gm >= 0) {
            if (!is_polling_state(f->state) && gm == (int)CN_CAN_NORMAL) {
                cn_hal_event(f->hal, CN_EV_MODE_FAULT, (uint32_t)CN_CAN_NORMAL);
                set_error(f, CN_ERR_CAN_MODE);
                f->mode_unsafe = true;
            } else if (is_polling_state(f->state) && gm != (int)CN_CAN_NORMAL) {
                enter_fault(f, CN_ERR_CAN_MODE);
                return;
            }
        }
    }
    if (f->mode_unsafe && !is_polling_state(f->state)) {
        (void)force_listen_only(f);                /* retried at every evaluate until it works */
    }

    if (is_polling_state(f->state)) {
        if (can_error(&st)) {                      /* INV-10: close the gate and latch FAULT at once */
            enter_fault(f, can_error_code(&st));
            return;
        }
        if (f->gate_violation) {                   /* SAFER: a hard gate reject is a bug: latch FAULT */
            enter_fault(f, CN_ERR_GATE_REJECT);
            return;
        }
    }
    switch (f->state) {
    case CN_ST_BOOT: step_boot(f); break;
    case CN_ST_LISTEN_ONLY_ASLEEP: step_asleep(f, now); break;
    case CN_ST_CAR_AWAKE_PASSIVE: step_passive(f, now); break;
    case CN_ST_ACTIVE_POLLING:
    case CN_ST_CHARGING_POLLING: step_polling(f, now, dt); break;
    case CN_ST_FAULT: step_fault(f, now); break;
    default: break;
    }
}

static void drain_rx(cn_fsm_t *f)
{
    if (f->state == CN_ST_ADAPTER_SLEEP) {
        return;
    }
    cn_can_frame_t fr;
    f->drained = true;
    f->last_drain_ms = f->now;
    for (uint32_t i = 0; i < CN_RX_BUDGET_PER_TICK; i++) {
        if (f->hal->can_rx(f->hal->ctx, &fr) == 0) {
            break;
        }
        if (f->wake_frames < 0xFFFFFFFFu) {
            f->wake_frames++;
        }
        cn_car_awake_on_frame(&f->aw, &fr, f->now);
        cn_gate_on_rx(&f->gate, &fr);
        if (f->sink != NULL) {
            f->sink(f->sink_ctx, &fr);
        }
    }
}

void cn_fsm_tick(cn_fsm_t *f)
{
    cn_hal_assert_owner(f->hal);
    apply_mailbox(f);
    evaluate(f);
    drain_rx(f);
}

bool cn_fsm_request_permit(cn_fsm_t *f)
{
    cn_hal_assert_owner(f->hal);
    uint32_t now = f->hal->clock_ms(f->hal->ctx);
    if (!f->evaluated || now != f->last_eval_ms) {
        cn_fsm_tick(f);
    }
    /* M5: even without a full tick the stop mask is re-evaluated; any stop bit means "no" */
    if (is_polling_state(f->state) && stop_mask(f, now) != 0u) {
        return false;
    }
    return is_polling_state(f->state) && cn_gate_is_open(&f->gate) && !f->gate.draining && !f->draining;
}

void cn_fsm_set_rx_sink(cn_fsm_t *f, cn_rx_sink_fn fn, void *ctx)
{
    cn_hal_assert_owner(f->hal);
    f->sink = fn;
    f->sink_ctx = ctx;
}

/* ---- inputs from other layers --------------------------------------------------------- */

void cn_fsm_set_ble(cn_fsm_t *f, bool connected, bool bonded_encrypted)
{
    cn_hal_assert_owner(f->hal);
    f->ble_connected = connected;
    f->ble_bonded = connected && bonded_encrypted;
    if (f->ble_bonded) {
        f->wake_phone = true;                      /* MED-C: this awake period is not a quiet wake */
    }
    cn_gate_set_app(&f->gate, f->ble_bonded || f->web_poll);
    if (!connected && !f->web_poll) {
        if (f->ble_batch && f->profile != (uint8_t)CN_PROFILE_OFF) {
            f->cut_now = true;                     /* 10p: link lost under a BLE batch: no drain, nothing is sent after the tick that sees it */
        }
        f->profile = (uint8_t)CN_PROFILE_OFF;      /* spec 4.7: profile reset to OFF on disconnect (a web Start does not need the app) */
    }
}

void cn_fsm_set_web_poll(cn_fsm_t *f, bool on)
{
    (void)cn_fsm_set_web_poll_profile(f, on, (uint8_t)CN_PROFILE_DASHBOARD);
}

/* 2026-12-10h: the web page can ask for exactly two profiles, DASHBOARD (Car, Battery) and CHARGING (Charge). Anything else is refused here too
 * (false, nothing changes): a number from the web never reaches f->profile. A stop (on == false) ignores the profile. */
bool cn_fsm_set_web_poll_profile(cn_fsm_t *f, bool on, uint8_t profile)
{
    cn_hal_assert_owner(f->hal);
    if (on && profile != (uint8_t)CN_PROFILE_DASHBOARD && profile != (uint8_t)CN_PROFILE_CHARGING) {
        return false;
    }
    if (on && cn_lockgate_state(&f->lg, f->now) != CN_LG_OPEN) {
        if (f->lock_refusals < 0xFFFFFFFFu) {
            f->lock_refusals++;                    /* 10r: plain Start included; /api/poll/stop (on == false) always passes */
        }
        return false;
    }
    f->web_poll = on;
    if (on) {
        f->ble_batch = false;                       /* 10p: a web Start takes the batch over: it lives by the page's posts, not by the app lease */
        f->cut_now = false;
        if (f->batch_mode && f->profile == (uint8_t)CN_PROFILE_OFF) {
            f->batch_done = false;
            f->batch_until = f->hal->clock_ms(f->hal->ctx) + CN_BATCH_MAX_MS;
        }
        f->profile = profile;
    } else {
        f->profile = (uint8_t)CN_PROFILE_OFF;       /* the web Stop stops ALL polling, also one the app had asked for */
    }
    cn_gate_set_app(&f->gate, f->ble_bonded || f->web_poll);
    return true;
}

bool cn_fsm_set_profile(cn_fsm_t *f, uint8_t profile)
{
    cn_hal_assert_owner(f->hal);
    if (profile > (uint8_t)CN_PROFILE_CHARGING || !f->ble_bonded) {
        return false;
    }
    if (profile != (uint8_t)CN_PROFILE_OFF && cn_lockgate_state(&f->lg, f->now) != CN_LG_OPEN) {
        if (f->lock_refusals < 0xFFFFFFFFu) {
            f->lock_refusals++;                    /* 10r: car locked / asleep by the 12 V rule: the request is refused (OFF always passes) */
        }
        return false;
    }
    if (f->batch_mode && f->profile == (uint8_t)CN_PROFILE_OFF && profile != (uint8_t)CN_PROFILE_OFF) {
        f->batch_done = false;
        f->batch_until = f->hal->clock_ms(f->hal->ctx) + CN_BATCH_MAX_MS;     /* 2026-12-04: a request is ONE batch of reads */
        f->ble_batch = !f->web_poll;                                          /* 10p: a BLE batch has the app lease (stamped now: the request is a write) */
        f->cut_now = false;
        f->app_seen_ms = f->hal->clock_ms(f->hal->ctx);
    }
    if (profile == (uint8_t)CN_PROFILE_OFF && f->ble_batch && f->profile != (uint8_t)CN_PROFILE_OFF) {
        f->cut_now = true;                                                    /* 10p: OFF of a BLE batch: ends at the next tick, no drain */
    }
    f->profile = profile;
    return true;
}

void cn_fsm_set_batch_mode(cn_fsm_t *f, bool on)
{
    cn_hal_assert_owner(f->hal);
    f->batch_mode = on;
}

void cn_fsm_batch_done(cn_fsm_t *f)
{
    cn_hal_assert_owner(f->hal);
    f->batch_done = true;
}

bool cn_fsm_request_sleep(cn_fsm_t *f)
{
    cn_hal_assert_owner(f->hal);
    if (f->state != CN_ST_LISTEN_ONLY_ASLEEP) {
        return false;                              /* only while the car is known asleep */
    }
    f->sleep_requested = true;
    return true;
}

void cn_fsm_set_hold_awake(cn_fsm_t *f, bool hold)
{
    cn_hal_assert_owner(f->hal);
    f->hold_awake = hold;
}

void cn_fsm_defer_quiet_sleep(cn_fsm_t *f)
{
    cn_hal_assert_owner(f->hal);
    f->quiet_grace = true;
    f->quiet_not_before = f->hal->clock_ms(f->hal->ctx) + CN_QUIET_SLEEP_NO_BLE_MS;
}

/* H1 mailbox: callable from the BLE task, applied by the owner in cn_fsm_tick */
void cn_fsm_post_ble(cn_fsm_t *f, bool connected, bool bonded_encrypted)
{
    unsigned v = 4u | (connected ? 1u : 0u) | (bonded_encrypted ? 2u : 0u);
    unsigned old = atomic_load_explicit(&f->mb_ble, memory_order_acquire);
    unsigned nv;
    do {                                            /* keep the sticky disconnect bit (MED-1) */
        nv = v | (old & 8u) | (connected ? 0u : 8u);
    } while (!atomic_compare_exchange_weak_explicit(&f->mb_ble, &old, nv, memory_order_acq_rel, memory_order_acquire));
}

void cn_fsm_post_profile(cn_fsm_t *f, uint8_t profile)
{
    atomic_store_explicit(&f->mb_profile, 0x100u | (unsigned)profile, memory_order_release);
}

void cn_fsm_post_app_seen(cn_fsm_t *f)
{
    atomic_store_explicit(&f->mb_seen, 1u, memory_order_release);
}

void cn_fsm_post_ble_batch(cn_fsm_t *f)
{
    atomic_store_explicit(&f->mb_web, 4u, memory_order_release);
}

void cn_fsm_post_web_poll(cn_fsm_t *f, bool on)
{
    atomic_store_explicit(&f->mb_web, on ? 2u : 1u, memory_order_release);
}

/* 2026-12-10h: start a web batch with the CHARGING profile (the only other profile the web can ask for): mailbox value 3 */
void cn_fsm_post_web_poll_chg(cn_fsm_t *f)
{
    atomic_store_explicit(&f->mb_web, 3u, memory_order_release);
}

void cn_fsm_post_request_sleep(cn_fsm_t *f)
{
    (void)atomic_fetch_or_explicit(&f->mb_req, 1u, memory_order_acq_rel);
}

void cn_fsm_post_clear_fault(cn_fsm_t *f)
{
    (void)atomic_fetch_or_explicit(&f->mb_req, 2u, memory_order_acq_rel);
}

void cn_fsm_post_ble_auth_failure(cn_fsm_t *f)
{
    (void)atomic_fetch_or_explicit(&f->mb_req, 4u, memory_order_acq_rel);
}

bool cn_fsm_clear_fault(cn_fsm_t *f, bool from_bonded_app)
{
    cn_hal_assert_owner(f->hal);
    if (f->state != CN_ST_FAULT || !from_bonded_app || !f->ble_bonded) {
        return false;
    }
    /* SAFER: refuse while the 24 h fault count says "latched" (>= 3 faults) */
    if (f->faults_24h >= CN_FAULTS_24H_LATCH || f->boot.fault_latched_nvs) {
        return false;
    }
    uint32_t now = f->hal->clock_ms(f->hal->ctx);
    if (cn_car_awake_quiet_ms(&f->aw, now) < CN_T_QUIET_MS) {
        return false;                              /* car must be asleep */
    }
    /* L5: switch the controller first; nothing else changes if that fails */
    if (!force_listen_only(f)) {
        return false;
    }
    f->now = now;
    cn_car_awake_init(&f->aw, f->tbl, now);        /* reset counters: bitrate must be re-confirmed */
    cn_car_awake_set_silent_bus(&f->aw, f->silent_bus);
    memset(f->ecu_h, 0, sizeof f->ecu_h);
    memset(f->did_h, 0, sizeof f->did_h);
    f->global_to = 0;
    f->ok_streak = 0;
    f->backoff_level = 0;
    f->backoff = false;
    f->gate_violation = false;
    f->park_acc_ms = 0;
    f->park_hold = false;
    clear_vehicle_state(f);
    if (!go(f, 14, CN_ST_LISTEN_ONLY_ASLEEP)) {
        return false;
    }
    f->fault_latched = false;
    cn_gate_unlock(&f->gate);
    cn_gate_new_cycle(&f->gate);
    set_error(f, CN_ERR_NONE);
    cn_hal_event(f->hal, CN_EV_NVS_FAULT_CLEAR, 0);
    return true;
}

void cn_fsm_bind_state_dids(cn_fsm_t *f, uint8_t drive_did_idx, uint8_t charge_did_idx)
{
    f->drive_did = drive_did_idx;
    f->charge_did = charge_did_idx;
}

void cn_fsm_set_silent_bus(cn_fsm_t *f, bool on)
{
    f->silent_bus = on;
    cn_car_awake_set_silent_bus(&f->aw, on);
}

void cn_fsm_set_state_intervals(cn_fsm_t *f, uint32_t drive_ms, uint32_t charge_ms)
{
    f->drive_interval_ms = drive_ms == 0u ? CN_DRIVE_STATE_INTERVAL_MS : drive_ms;
    f->charge_interval_ms = charge_ms == 0u ? CN_CHARGE_STATE_INTERVAL_MS : charge_ms;
}

uint32_t cn_fsm_state_unknown_ms(const cn_fsm_t *f)
{
    return f->drive_did != CN_DID_NONE ? f->unknown_acc_ms : 0u;
}

void cn_fsm_report_foreign_tester(cn_fsm_t *f)
{
    cn_hal_assert_owner(f->hal);
    f->foreign_tester_events++;
    set_error(f, CN_ERR_FOREIGN_TESTER);
}

void cn_fsm_report_charge_state(cn_fsm_t *f, uint8_t cs)
{
    cn_hal_assert_owner(f->hal);
    f->charge_state = cs;
    f->charge_ts = f->hal->clock_ms(f->hal->ctx);
    if (cs == 2u || cs == 3u) {
        if (f->charging_reads < 255u) {
            f->charging_reads++;
        }
        f->notcharging_reads = 0;
    } else {
        if (f->notcharging_reads < 255u) {
            f->notcharging_reads++;
        }
        f->charging_reads = 0;
    }
}

void cn_fsm_report_drive_state(cn_fsm_t *f, uint8_t ds)
{
    cn_hal_assert_owner(f->hal);
    /* B1 level-triggered: remember that a fresh non-off value was seen; the DRIVE_OFF stop then holds
     * for as long as the FRESH value is "off" (see stop_mask). drive_fell_off mirrors it for readers. */
    if (ds != 0u && ds != 0xFFu) {
        f->drive_was_active = true;
    }
    f->drive_fell_off = ds == 0u && f->drive_was_active && !charging_now(f);
    f->drive_state = ds;
    f->drive_ts = f->hal->clock_ms(f->hal->ctx);
}

void cn_fsm_report_isotp_inconsistency(cn_fsm_t *f)
{
    cn_hal_assert_owner(f->hal);
    if (is_polling_state(f->state)) {
        enter_fault(f, CN_ERR_ERROR_PASSIVE);      /* T12; no ISO-TP specific code in the spec */
    }
}

/* ---- error handling (4.7) ------------------------------------------------------------- */

bool cn_fsm_backoff_active(const cn_fsm_t *f, uint32_t now)
{
    return f->backoff && !expired(now, f->backoff_until);
}

bool cn_fsm_ecu_allowed(const cn_fsm_t *f, uint8_t ecu, uint32_t now)
{
    if (ecu >= CN_MAX_ECUS) {
        return false;
    }
    return !f->ecu_h[ecu].skip || expired(now, f->ecu_h[ecu].skip_until);
}

bool cn_fsm_did_allowed(const cn_fsm_t *f, uint8_t did_idx, uint32_t now)
{
    if (f->tbl == NULL || did_idx >= f->tbl->n_dids) {
        return false;
    }
    const cn_did_health_t *h = &f->did_h[did_idx];
    if (h->unsupported) {
        return false;
    }
    if (h->skip && !expired(now, h->skip_until)) {
        return false;
    }
    return cn_fsm_ecu_allowed(f, f->tbl->dids[did_idx].ecu, now);
}

static uint32_t backoff_duration(uint8_t level)
{
    uint32_t d = CN_BACKOFF_FIRST_MS;
    for (uint8_t i = 0; i < level && d < CN_BACKOFF_MAX_MS; i++) {
        d *= 2u;
    }
    return d > CN_BACKOFF_MAX_MS ? CN_BACKOFF_MAX_MS : d;
}

void cn_fsm_report_uds(cn_fsm_t *f, uint8_t ecu, uint8_t did_idx, cn_uds_result_t res, uint8_t nrc)
{
    cn_hal_assert_owner(f->hal);
    uint32_t now = f->hal->clock_ms(f->hal->ctx);
    if (ecu >= CN_MAX_ECUS || f->tbl == NULL || ecu >= f->tbl->n_ecus) {
        return;
    }
    cn_did_health_t *dh = (did_idx < f->tbl->n_dids) ? &f->did_h[did_idx] : NULL;
    cn_ecu_health_t *eh = &f->ecu_h[ecu];

    /* B1: a failed read (NRC other than 0x78, timeout, ISO-TP error) of a state DID makes its value unknown */
    bool failed = (res == CN_UDS_RES_TIMEOUT) || (res == CN_UDS_RES_ISOTP_ERR) ||
                  (res == CN_UDS_RES_NRC && nrc != 0x78u);
    if (failed && did_idx != CN_DID_NONE) {
        if (did_idx == f->drive_did) {
            f->drive_state = 0xFFu;
            f->drive_fell_off = false;
        }
        if (did_idx == f->charge_did) {
            f->charge_state = 0xFFu;
            f->charging_reads = 0;
            f->notcharging_reads = 0;
        }
    }

    /* 2026-12-14 (10r) stop rules on the answers (a running batch only). An answer of any kind marks the ECU as "has answered since boot".
     * First request of a batch: a negative answer (not 0x78) stops the batch; any final result ends the "first" status. */
    bool final_res = res == CN_UDS_RES_OK || res == CN_UDS_RES_TIMEOUT || res == CN_UDS_RES_ISOTP_ERR || (res == CN_UDS_RES_NRC && nrc != 0x78u);
    if (res == CN_UDS_RES_OK || res == CN_UDS_RES_NRC) {
        f->ecu_answered = (uint8_t)(f->ecu_answered | (1u << ecu));
    }
    if (is_polling_state(f->state) && f->first_req_pending && final_res) {
        f->first_req_pending = false;
        if (res == CN_UDS_RES_NRC) {
            f->stop_nrc = true;
        }
    }

    switch (res) {
    case CN_UDS_RES_OK:
        f->have_uds_ok = true;                      /* 2026-12-10m: evidence that the car is awake (status only) */
        f->uds_ok_ms = now;
        eh->consec_to = 0;
        f->global_to = 0;
        if (f->ok_streak < 255u) {
            f->ok_streak++;
        }
        if (f->ok_streak >= CN_OK_STREAK_RESET) {
            f->backoff_level = 0;
        }
        if (dh != NULL) {
            dh->busy_level = 0;
        }
        break;
    case CN_UDS_RES_NRC:
        if (nrc == 0x78u) {
            break;                                  /* responsePending: wait up to P2*, never resend */
        }
        eh->consec_to = 0;                          /* the ECU answered: it is alive */
        f->global_to = 0;
        f->ok_streak = 0;
        if (nrc == 0x21u || nrc == 0x22u) {         /* busy / conditionsNotCorrect: skip 2x, 4x, 8x */
            if (dh != NULL) {
                uint32_t iv = f->tbl->dids[did_idx].interval_ms;
                uint32_t skip = iv;
                for (uint8_t i = 0; i <= dh->busy_level; i++) {
                    skip = (skip > CN_NRC_SKIP_MAX_MS / 2u) ? CN_NRC_SKIP_MAX_MS : skip * 2u;
                }
                if (skip > CN_NRC_SKIP_MAX_MS) {
                    skip = CN_NRC_SKIP_MAX_MS;
                }
                dh->skip = true;
                dh->skip_until = now + skip;
                if (dh->busy_level < 2u) {
                    dh->busy_level++;
                }
            }
        } else if (dh != NULL && did_idx != f->drive_did && did_idx != f->charge_did) {
            /* (H-1c: a STATE DID is never dropped for good after one NRC: the poller must still see the key come back)
             * 0x31/0x11/0x12/0x7F/0x33 and, SAFER, every other NRC: unsupported until next deep sleep,
             * never retried; 0x33 never escalates to 0x27 (the gate would deny it anyway) */
            dh->unsupported = true;
        }
        set_error(f, CN_ERR_NRC_BACKOFF);
        break;
    case CN_UDS_RES_TIMEOUT:
    case CN_UDS_RES_ISOTP_ERR:
        f->ok_streak = 0;
        eh->consec_to++;
        if (is_polling_state(f->state) && eh->consec_to >= CN_ECU_SILENT_TO_STOP && (f->ecu_answered & (1u << ecu)) != 0u &&
            !(f->tbl->ecus[ecu].req_id == CN_OBC_REQ_ID && !f->tbl->ecus[ecu].ext)) {
            f->stop_silent = true;                  /* 10r: an ECU that answered before is silent twice in a row (OBC exempt): stop the batch */
        }
        if (eh->consec_to >= CN_ECU_TO_LIMIT) {
            eh->skip = true;
            eh->skip_until = now + CN_ECU_SKIP_MS;
            eh->consec_to = 0;
        }
        f->global_to++;
        if (f->global_to >= CN_GLOBAL_TO_LIMIT) {
            f->backoff = true;
            f->backoff_until = now + backoff_duration(f->backoff_level);
            if (f->backoff_level < 8u) {
                f->backoff_level++;
            }
            f->global_to = 0;
            set_error(f, CN_ERR_UDS_TIMEOUT);
        }
        break;
    default:
        break;
    }
}

/* ---- status --------------------------------------------------------------------------- */

uint8_t cn_fsm_lock_gate(const cn_fsm_t *f)
{
    return (uint8_t)atomic_load_explicit(&f->lock_pub, memory_order_acquire);
}

void cn_fsm_set_charge_power(cn_fsm_t *f, bool valid, uint32_t power_w, uint32_t rx_ms)
{
    cn_hal_assert_owner(f->hal);
    cn_lockgate_set_charge_power(&f->lg, valid, power_w, rx_ms);
}

bool cn_fsm_uds_awake(const cn_fsm_t *f, uint32_t now)
{
    return f->have_uds_ok && f->state != CN_ST_ADAPTER_SLEEP && f->state != CN_ST_BOOT && (uint32_t)(now - f->uds_ok_ms) < CN_UDS_AWAKE_MS;
}

void cn_fsm_status(const cn_fsm_t *f, cn_status_t *out)
{
    memset(out, 0, sizeof *out);
    uint32_t now = f->now;
    out->adapter_state = (uint8_t)f->state;
    out->v12_mv = f->v12_mv;
    out->uptime_s = (uint32_t)(now - f->boot_ms) / 1000u;
    out->last_error = f->last_error;
    out->poll_profile = f->profile;
    uint32_t q = cn_car_awake_qualify_s(&f->aw);
    out->qualify_s = q > 255u ? 255u : (uint8_t)q;
    out->lock_gate = cn_lockgate_state(&f->lg, now);

    if (f->state == CN_ST_ADAPTER_SLEEP) {
        out->can_link = 0;
    } else if (f->canst.bus_off) {
        out->can_link = 5;
    } else if (f->canst.error_passive) {
        out->can_link = 4;
    } else if (f->gate.open && is_polling_state(f->state)) {
        out->can_link = 3;
    } else if (!cn_car_awake_bitrate_confirmed(&f->aw) && f->aw.total_frames > 0u) {
        out->can_link = 6;
    } else if (cn_car_awake_quiet_ms(&f->aw, now) < CN_T_QUIET_MS) {
        out->can_link = 2;
    } else {
        out->can_link = 1;
    }

    switch (f->state) {
    case CN_ST_ADAPTER_SLEEP:
        out->car_state = 1;
        break;
    case CN_ST_LISTEN_ONLY_ASLEEP:
        /* 2026-12-10m: on the silent bus of the car this state is also the rest state between two batches (bus_fps 0). A positive UDS answer within
         * CN_UDS_AWAKE_MS is real evidence that the car is awake: report it (parked / charging as the state DIDs say). Status only: the FSM state,
         * the gate, the permit and the qualification are untouched, nothing is sent to find out. */
        if (cn_fsm_uds_awake(f, now)) {
            out->car_state = f->charge_state == 2u ? 4u : f->charge_state == 3u ? 5u : f->drive_state == 2u ? 3u : 2u;
        } else {
            out->car_state = 1;
        }
        break;
    case CN_ST_CAR_AWAKE_PASSIVE:
    case CN_ST_ACTIVE_POLLING:
    case CN_ST_CHARGING_POLLING:
        if (cn_car_awake_sleep_drop(&f->aw)) {
            out->car_state = 6;
        } else if (f->charge_state == 2u) {
            out->car_state = 4;
        } else if (f->charge_state == 3u) {
            out->car_state = 5;
        } else if (f->drive_state == 2u) {
            out->car_state = 3;
        } else {
            out->car_state = 2;
        }
        break;
    default:
        out->car_state = 0;
        break;
    }

    uint8_t fl = 0;
    if (f->gate.open) {
        fl |= CN_FLAG_GATE_OPEN;
    }
    if (f->uv_guard) {
        fl |= CN_FLAG_UV_GUARD;
    }
    if (f->gate.rate_deny_seen && (uint32_t)(now - f->gate.last_rate_deny_ms) < 1000u) {
        fl |= CN_FLAG_RATE_LIMIT;
    }
    if (f->fault_latched) {
        fl |= CN_FLAG_FAULT;
    }
    if (f->mock) {
        fl |= CN_FLAG_MOCK;
    }
    if (cn_car_awake_qualified(&f->aw)) {
        fl |= CN_FLAG_QUALIFIED;
    }
    out->flags = fl;
}

/* ---- boot / T15 ----------------------------------------------------------------------- */

void cn_fsm_boot(cn_fsm_t *f, const cn_hal_t *hal, const cn_tables_t *tbl, const cn_boot_info_t *bi, bool mock)
{
    memset(f, 0, sizeof *f);        /* gate closed, qualify 0, no stale state of any kind (INV-14) */
    f->hal = hal;
    f->tbl = tbl;
    f->mock = mock;
    if (bi != NULL) {
        f->boot = *bi;
        f->boot.rtc_gate_open_stale = 0;          /* deliberately ignored */
    } else {
        f->boot.init_ok = true;
    }
    uint32_t now = hal->clock_ms(hal->ctx);
    f->boot_ms = now;
    f->now = now;
    f->state_since_ms = now;
    f->charge_state = 0xFFu;
    f->drive_state = 0xFFu;
    f->drive_interval_ms = CN_DRIVE_STATE_INTERVAL_MS;
    f->charge_interval_ms = CN_CHARGE_STATE_INTERVAL_MS;
    f->drive_did = CN_DID_NONE;
    f->charge_did = CN_DID_NONE;
    f->faults_24h = f->boot.faults_24h;
    f->uv_guard = f->boot.uv_guard_latched;
    f->last_error = f->boot.reset == CN_RST_WATCHDOG ? CN_ERR_WATCHDOG :
                    f->boot.reset == CN_RST_BROWNOUT ? CN_ERR_BROWNOUT : CN_ERR_NONE;
    f->state = CN_ST_BOOT;
    cn_car_awake_init(&f->aw, tbl, now);
    cn_lockgate_init(&f->lg);
    atomic_store_explicit(&f->lock_pub, (unsigned)CN_LG_NO_READING, memory_order_release);
    cn_gate_init(&f->gate, hal, tbl, &f->aw);
    cn_gate_set_hard_cb(&f->gate, on_gate_hard, f);
    cn_gate_set_state(&f->gate, (uint8_t)CN_ST_BOOT);
    cn_gate_set_stop_check(&f->gate, gate_stop_check, f);
    f->v12_mv = adc_filter(f, hal->adc_v12_mv(hal->ctx), now);
    cn_lockgate_update(&f->lg, now, f->v12_mv, !f->adc_fault && f->v12_mv != 0u);     /* 10r: the boot reading is the first sample of the lock gate */
    atomic_store_explicit(&f->lock_pub, (unsigned)cn_lockgate_state(&f->lg, now), memory_order_release);
    /* BOOT: stopped, then listen-only. Never normal mode. */
    (void)hal->can_set_mode(hal->ctx, CN_CAN_STOPPED);
    if (hal->can_set_mode(hal->ctx, CN_CAN_LISTEN_ONLY) != 0) {
        f->boot.init_ok = false;
    }
}

uint8_t cn_fsm_stop_age(const cn_fsm_t *f, uint32_t *age_ms)
{
    if (age_ms != NULL) {
        *age_ms = f->have_stop ? (uint32_t)(f->now - f->last_stop_ms) : 0xFFFFFFFFu;
    }
    return f->last_stop;
}
