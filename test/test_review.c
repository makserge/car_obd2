/* SPDX-License-Identifier: Apache-2.0
 * Tests for the independent safety review of the core (2026-11-12): B1, H1, H2, M1..M5, L1..L5 and the
 * three mutation survivors (V12_OFF masked by QUALIFY_LOST, app-loss drain combined with another stop,
 * a real INV-14 reset test). Every test here fails on the pre-review code or on the named mutation. */
#include <string.h>

#include "cn_test.h"
#include "tenv.h"

static tenv_t E;

static bool polling(void)
{
    return E.fsm.state == CN_ST_ACTIVE_POLLING || E.fsm.state == CN_ST_CHARGING_POLLING;
}

static void fresh(void)
{
    tenv_init(&E, NULL);
    E.poll_on = true;
}

/* polling reached, test poller OFF: the test drives the gate by hand */
static void fresh_manual(void)
{
    tenv_init(&E, NULL);
    E.poll_on = false;
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
}

static cn_can_frame_t sf_rd1(void)
{
    cn_can_frame_t f;
    memset(&f, (int)CN_ISOTP_PAD, sizeof f);
    f.id = CN_MOCK_ECU0_REQ;
    f.ext = false;
    f.len = 8;
    f.data[0] = 3; f.data[1] = 0x22; f.data[2] = 0xE0; f.data[3] = 0x01;
    return f;
}

static const uint8_t k_rd1[3] = { 0x22, 0xE0, 0x01 };

static cn_can_frame_t fc_frame(void)
{
    cn_can_frame_t f;
    memset(&f, (int)CN_ISOTP_PAD, sizeof f);
    f.id = CN_MOCK_ECU0_REQ;
    f.ext = false;
    f.len = 8;
    f.data[0] = 0x30; f.data[1] = 0; f.data[2] = 0;
    return f;
}

static void ecu_ff(void)
{
    cn_can_frame_t f;
    memset(&f, 0, sizeof f);
    f.id = CN_MOCK_ECU0_RESP;
    f.len = 8;
    f.data[0] = 0x10; f.data[1] = 0x0A;
    cn_gate_on_rx(&E.fsm.gate, &f);
}

static void ecu_pending(void)
{
    cn_can_frame_t f;
    memset(&f, (int)CN_ISOTP_PAD, sizeof f);
    f.id = CN_MOCK_ECU0_RESP;
    f.ext = false;
    f.len = 8;
    f.data[0] = 0x03; f.data[1] = 0x7F; f.data[2] = 0x22; f.data[3] = 0x78;
    cn_gate_on_rx(&E.fsm.gate, &f);
}

/* start a request and put its single frame on the wire */
static void start_request(void)
{
    CN_ASSERT_EQ(cn_gate_request(&E.fsm.gate, 0, k_rd1, 3, E.now), CN_GATE_OK);
    cn_can_frame_t f = sf_rd1();
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &f), CN_GATE_OK);
}

/* ======================================================================================= B1 */

/* A frozen "ready" must not switch T_PARK_CAP off. v: 0 = value just stops arriving, 1 = NRC 0x22,
 * 2 = NRC 0x13 (unsupported), 3 = timeout. */
static void b1_stale_ready_variant(int v)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    uint32_t t_poll = E.now;
    cn_fsm_bind_state_dids(&E.fsm, 0, 1);
    cn_fsm_report_drive_state(&E.fsm, 2);
    tenv_run(&E, 500);
    switch (v) {
    case 1: cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x22); break;
    case 2: cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x13); break;
    case 3: cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0); break;
    default: break;
    }
    bool stopped = false;
    for (int i = 0; i < 7200 && !stopped; i++) {                  /* up to 12 min */
        tenv_step(&E);
        stopped = !polling();
    }
    CN_ASSERT(stopped);
    /* round 4 (H-1): a frozen / failed state DID is UNKNOWN, which now stops polling after CN_T_UNKNOWN_CAP_MS (120 s),
     * long before the 10 min park cap. Either way a stale "ready" never keeps polling alive. */
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_STATE_UNKNOWN);
    CN_ASSERT(E.now - t_poll >= 115000u && E.now - t_poll <= 140000u);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void b1_stale_drive_ready_does_not_defeat_park_cap(void)
{
    for (int v = 0; v < 4; v++) {
        b1_stale_ready_variant(v);
    }
}

static void b1_stale_charging_does_not_defeat_park_cap(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    uint32_t t_poll = E.now;
    cn_fsm_report_charge_state(&E.fsm, 2);
    cn_fsm_report_charge_state(&E.fsm, 2);
    tenv_run(&E, 300);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CHARGING_POLLING);
    bool stopped = false;                                         /* the charge ended, the DID never answers again */
    for (int i = 0; i < 7200 && !stopped; i++) {
        tenv_step(&E);
        stopped = !polling();
    }
    CN_ASSERT(stopped);
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_PARK_CAP);
    CN_ASSERT(E.now - t_poll >= 590000u && E.now - t_poll <= 640000u);
}

static void b1_values_age_out_after_3_intervals(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DRIVING));
    cn_fsm_report_drive_state(&E.fsm, 2);                         /* interval 1 s: unknown after 3 s */
    cn_fsm_report_charge_state(&E.fsm, 0);                        /* interval 5 s: unknown after 15 s */
    tenv_run(&E, 2500);
    CN_ASSERT_EQ(E.fsm.drive_state, 2);
    tenv_run(&E, 1000);
    CN_ASSERT_EQ(E.fsm.drive_state, 0xFF);
    CN_ASSERT_EQ(E.fsm.charge_state, 0);
    tenv_run(&E, 11000);
    CN_ASSERT_EQ(E.fsm.charge_state, 0);
    tenv_run(&E, 1500);
    CN_ASSERT_EQ(E.fsm.charge_state, 0xFF);
    cn_fsm_set_state_intervals(&E.fsm, 2000, 10000);              /* configurable */
    cn_fsm_report_drive_state(&E.fsm, 2);
    tenv_run(&E, 5000);
    CN_ASSERT_EQ(E.fsm.drive_state, 2);
    tenv_run(&E, 1500);
    CN_ASSERT_EQ(E.fsm.drive_state, 0xFF);
}

static void b1_failed_read_makes_value_unknown(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DRIVING));
    cn_fsm_bind_state_dids(&E.fsm, 0, 1);
    cn_fsm_report_drive_state(&E.fsm, 2);
    cn_fsm_report_charge_state(&E.fsm, 2);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_ISOTP_ERR, 0);
    CN_ASSERT_EQ(E.fsm.drive_state, 0xFF);
    CN_ASSERT_EQ(E.fsm.charge_state, 2);                          /* other DID: untouched */
    cn_fsm_report_uds(&E.fsm, 0, 1, CN_UDS_RES_NRC, 0x78);        /* responsePending is not a failure */
    CN_ASSERT_EQ(E.fsm.charge_state, 2);
    cn_fsm_report_uds(&E.fsm, 0, 1, CN_UDS_RES_NRC, 0x31);
    CN_ASSERT_EQ(E.fsm.charge_state, 0xFF);
}

/* level-triggered DRIVE_OFF: drive "off" while charging is no stop; when the charge ends the still
 * fresh "off" stops polling (the edge-triggered version never fired here) */
static void b1_drive_off_is_level_triggered(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    cn_fsm_report_drive_state(&E.fsm, 2);
    cn_fsm_report_charge_state(&E.fsm, 2);
    cn_fsm_report_charge_state(&E.fsm, 2);
    tenv_run(&E, 300);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CHARGING_POLLING);
    for (int i = 0; i < 40; i++) {                                /* 4 s, readings refreshed like a poller */
        if (i % 10 == 0) {
            cn_fsm_report_drive_state(&E.fsm, 0);
            cn_fsm_report_charge_state(&E.fsm, 2);
        }
        tenv_step(&E);
        CN_ASSERT(polling());
    }
    cn_fsm_report_charge_state(&E.fsm, 0);                        /* the fresh "off" from <1 s ago is not re-read */
    tenv_run(&E, 300);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_DRIVE_OFF);

    fresh();                                                      /* "off" without ever having been active: no stop */
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    for (int i = 0; i < 100; i++) {
        if (i % 10 == 0) {
            cn_fsm_report_drive_state(&E.fsm, 0);
        }
        tenv_step(&E);
    }
    CN_ASSERT(polling());
}

static void b1_every_stop_and_fault_clears_both_values(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DRIVING));
    cn_fsm_report_drive_state(&E.fsm, 2);
    cn_fsm_report_charge_state(&E.fsm, 3);
    cn_fsm_set_ble(&E.fsm, false, false);                         /* stop (app) */
    CN_ASSERT(tenv_run_until_not_polling(&E, 3000));
    CN_ASSERT_EQ(E.fsm.drive_state, 0xFF);
    CN_ASSERT_EQ(E.fsm.charge_state, 0xFF);
    CN_ASSERT(!E.fsm.drive_was_active);

    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DRIVING));
    cn_fsm_report_drive_state(&E.fsm, 2);
    cn_fsm_report_charge_state(&E.fsm, 3);
    E.mock.inj_rx_error = true;                                   /* T12 */
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT_EQ(E.fsm.drive_state, 0xFF);
    CN_ASSERT_EQ(E.fsm.charge_state, 0xFF);

    fresh();                                                      /* bus quiet stop with a "charging" value */
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DRIVING));
    cn_fsm_report_charge_state(&E.fsm, 2);
    cn_mock_set_bus(&E.mock, 0, 14200);
    CN_ASSERT(tenv_run_until_not_polling(&E, 3000));
    CN_ASSERT_EQ(E.fsm.charge_state, 0xFF);
}

static void b1_reset_forgets_vehicle_state(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DRIVING));
    cn_fsm_report_drive_state(&E.fsm, 2);
    cn_fsm_report_charge_state(&E.fsm, 2);
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    tenv_reboot(&E, &bi);
    CN_ASSERT_EQ(E.fsm.drive_state, 0xFF);
    CN_ASSERT_EQ(E.fsm.charge_state, 0xFF);
    CN_ASSERT(!E.fsm.drive_was_active);
}

/* ======================================================================================= H1 */

static int cur_task;                    /* 0 = owner task, 1 = BLE task */
static uint32_t owner_violations;
static void owner_hook(void *c)
{
    (void)c;
    if (cur_task != 0) {
        owner_violations++;
    }
}

#define FROM_BLE(call) do { uint32_t b_ = owner_violations; cur_task = 1; call; cur_task = 0; \
    CN_ASSERT(owner_violations > b_); } while (0)

static void h1_owner_guard_on_every_mutating_entry(void)
{
    fresh_manual();
    owner_violations = 0;
    cur_task = 0;
    E.mock.owner_hook = owner_hook;
    cn_can_frame_t fr = sf_rd1();
    cn_can_frame_t rx;
    memset(&rx, 0, sizeof rx);
    rx.id = 0x300; rx.len = 8;
    FROM_BLE(cn_fsm_report_charge_state(&E.fsm, 0));
    FROM_BLE(cn_fsm_report_drive_state(&E.fsm, 2));
    FROM_BLE(cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0));
    FROM_BLE((void)cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    FROM_BLE((void)cn_fsm_request_sleep(&E.fsm));
    FROM_BLE((void)cn_fsm_clear_fault(&E.fsm, true));
    FROM_BLE(cn_fsm_set_ble(&E.fsm, true, true));
    FROM_BLE(cn_fsm_set_rx_sink(&E.fsm, E.fsm.sink, E.fsm.sink_ctx));
    FROM_BLE(cn_gate_on_rx(&E.fsm.gate, &rx));
    FROM_BLE((void)cn_gate_request(&E.fsm.gate, 0, k_rd1, 3, E.now));
    FROM_BLE((void)cn_can_tx_gate_submit(&E.fsm.gate, &fr));
    FROM_BLE(cn_gate_request_done(&E.fsm.gate));
    FROM_BLE(cn_gate_set_draining(&E.fsm.gate, false));
    FROM_BLE(cn_gate_close(&E.fsm.gate));
    FROM_BLE(cn_gate_new_cycle(&E.fsm.gate));
    FROM_BLE(cn_fsm_tick(&E.fsm));
    FROM_BLE((void)cn_fsm_request_permit(&E.fsm));
}

static void h1_ble_task_uses_the_mailbox_only(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_run(&E, 500);
    owner_violations = 0;
    cur_task = 1;                                                 /* the BLE task */
    E.mock.owner_hook = owner_hook;
    cn_fsm_post_ble(&E.fsm, true, true);
    cn_fsm_post_profile(&E.fsm, CN_PROFILE_DASHBOARD);
    CN_ASSERT(!cn_gate_is_open(&E.fsm.gate));
    cur_task = 0;
    CN_ASSERT_EQ(owner_violations, 0);
    CN_ASSERT(!E.fsm.ble_bonded);                                 /* nothing applied yet: owner has not run */
    tenv_step(&E);
    CN_ASSERT(E.fsm.ble_bonded && E.fsm.ble_connected);
    CN_ASSERT_EQ(E.fsm.profile, CN_PROFILE_DASHBOARD);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 60000));
    cur_task = 1;
    cn_fsm_post_ble(&E.fsm, false, false);
    cur_task = 0;
    CN_ASSERT(tenv_run_until_not_polling(&E, 3000));
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_APP);
    CN_ASSERT_EQ(owner_violations, 0);
}

/* "task B" closes the gate and switches to listen-only while "task A" is between the precondition
 * check and can_tx. The simulated pre-emption fires at the first critical_enter of the submit. */
static bool crit_armed;
static int crit_fired;
static void crit_hook(void *c)
{
    (void)c;
    if (!crit_armed) {
        return;
    }
    crit_armed = false;                 /* disarm first: close() itself enters the critical section */
    crit_fired++;
    cn_gate_close(&E.fsm.gate);
    (void)E.hal.can_set_mode(E.hal.ctx, CN_CAN_LISTEN_ONLY);
}

static void h1_close_wins_against_a_submit_in_flight(void)
{
    fresh_manual();
    uint32_t tx0 = E.mock.tx_count;
    CN_ASSERT_EQ(cn_gate_request(&E.fsm.gate, 0, k_rd1, 3, E.now), CN_GATE_OK);
    E.mock.crit_hook = crit_hook;
    crit_armed = true;
    crit_fired = 0;
    cn_can_frame_t f = sf_rd1();
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &f), CN_GATE_DENY_CLOSED);
    CN_ASSERT_EQ(crit_fired, 1);                                  /* the pre-emption really happened */
    CN_ASSERT_EQ(E.mock.tx_count, tx0);                           /* ... and nothing reached the HAL */
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT_EQ(E.v_tx_mode, 0);
    CN_ASSERT(!cn_gate_is_open(&E.fsm.gate));
    CN_ASSERT_EQ(E.mock.crit_depth, 0);                           /* enter/exit balanced */
    E.mock.crit_hook = NULL;
    uint32_t ce = E.mock.crit_enters;
    cn_gate_close(&E.fsm.gate);
    CN_ASSERT(E.mock.crit_enters > ce);                           /* close() waits at the barrier */
}

/* ======================================================================================= H2 */

static void h2_failed_deep_sleep_retries_then_resets(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 300);
    CN_ASSERT(cn_fsm_request_sleep(&E.fsm));
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT_EQ(E.mock.sleep_calls, 1);                          /* the HAL stub returned: failure */
    CN_ASSERT_EQ(E.mock.reset_calls, 0);
    tenv_run(&E, 600);
    CN_ASSERT_EQ(E.mock.sleep_calls, 1);                          /* backoff 1 s */
    tenv_run(&E, 600);
    CN_ASSERT_EQ(E.mock.sleep_calls, 2);
    tenv_run(&E, 2000);
    CN_ASSERT_EQ(E.mock.sleep_calls, 3);                          /* +2 s */
    tenv_run(&E, 4000);
    CN_ASSERT_EQ(E.mock.sleep_calls, 4);                          /* +4 s, then the hard fallback */
    CN_ASSERT_EQ(E.mock.reset_calls, 1);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_SLEEP_FAIL], 4);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_SLEEP_FAIL);
    tenv_run(&E, 59000);
    CN_ASSERT_EQ(E.mock.reset_calls, 1);                          /* no tight loop even if reset returns */
    CN_ASSERT(E.mock.sleep_calls <= 4);
    tenv_run(&E, 3000);
    CN_ASSERT_EQ(E.mock.reset_calls, 2);
    CN_ASSERT_EQ(E.mock.tx_count, 0);

    fresh();                                                      /* no reset hook available: still bounded, no crash */
    E.hal.reset_request = NULL;
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 300);
    CN_ASSERT(cn_fsm_request_sleep(&E.fsm));
    tenv_run(&E, 20000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(E.mock.sleep_calls >= 4 && E.mock.sleep_calls <= 5);
    CN_ASSERT_EQ(E.mock.reset_calls, 0);
}

/* ======================================================================================= M1 */

static void m1_flow_control_credit_is_not_rearmed(void)
{
    fresh_manual();
    start_request();
    ecu_ff();
    cn_can_frame_t fc = fc_frame();
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_OK);
    for (int i = 0; i < 10; i++) {                                /* a misbehaving ECU / spoofed node */
        ecu_ff();
    }
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_DENY_NO_FC_CREDIT);
    CN_ASSERT_EQ(E.fsm.gate.stats.frames_sent, 2);                /* SF + exactly one FC */

    fresh_manual();                                               /* 10 first frames in one tick: one FC */
    start_request();
    for (int i = 0; i < 10; i++) {
        ecu_ff();
    }
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_OK);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_DENY_NO_FC_CREDIT);

    fresh_manual();                                               /* 0x78 pending then multi-frame: two */
    start_request();
    ecu_pending();
    ecu_ff();
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_OK);
    ecu_ff();
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_OK);
    ecu_ff();
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_DENY_NO_FC_CREDIT);

    fresh_manual();                                               /* a second 0x78 buys nothing */
    start_request();
    ecu_pending();
    ecu_pending();
    ecu_pending();
    ecu_ff();
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_OK);
    ecu_ff();
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_OK);
    ecu_ff();
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_DENY_NO_FC_CREDIT);
}

static void m1_flow_control_frames_are_rate_limited(void)
{
    fresh_manual();
    cn_can_frame_t fc = fc_frame();
    cn_gate_result_t last = CN_GATE_OK;
    int sent = 0;
    for (int i = 0; i < 8; i++) {
        tenv_step(&E);                                            /* 100 ms per request */
        start_request();
        ecu_pending();
        for (int k = 0; k < 2; k++) {
            ecu_ff();
            last = cn_can_tx_gate_submit(&E.fsm.gate, &fc);
            if (last == CN_GATE_OK) {
                sent++;
            }
        }
        cn_gate_request_done(&E.fsm.gate);
    }
    CN_ASSERT_EQ(sent, 10);                                       /* never more than 10 FC per second */
    CN_ASSERT_EQ(last, CN_GATE_DENY_RATE_WINDOW);
}

/* ======================================================================================= M2 */

static void m2_stuck_high_adc_is_a_failure(void)
{
    /* 2026-12-14 (10r): a failed ADC is detected and reported (event, last_error) AND the lock gate fails closed: no 12 V reading = every request refused, a
     * running batch stops at once (reason V12_OFF). It is no undervoltage (V12_LOW is not raised for a dead reading). After the sensor is back the gate
     * needs 2 s at or above 14.0 V (the latch) before anything can be asked again. */
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 2000);
    E.mock.adc_force_on = true;                                   /* floating pin: 0xFFFF */
    E.mock.adc_force = 0xFFFF;
    tenv_run(&E, 300);
    CN_ASSERT(E.fsm.adc_fault);
    CN_ASSERT_EQ(E.fsm.v12_mv, 0);                                /* V12 unknown reads 0 */
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_ADC);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_ADC_FAULT], 1);
    CN_ASSERT(!polling());                                        /* stopped at once ... */
    CN_ASSERT(!E.fsm.gate.open);                                  /* ... the gate is shut ... */
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_V12_OFF);               /* ... by the lock gate, not as an undervoltage */
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_NO_READING);
    uint32_t tx = E.mock.tx_count;
    tenv_run(&E, 90000);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    E.mock.adc_force_on = false;                                  /* sensor back */
    tenv_run(&E, 3000);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_ADC_FAULT], 2);
    CN_ASSERT(!E.fsm.adc_fault);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_OPEN);           /* 2 s at 14.2 V passed: open again (nobody asks: no polling by itself) */
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void m2_stuck_adc_with_bus_active_is_detected(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 2000);
    uint32_t t0 = E.now;
    E.mock.adc_stuck = true;                                      /* plausible value, but never changes */
    for (uint32_t t = 0; t < 40000u && !E.fsm.adc_fault; t += 100u) {
        tenv_step(&E);
    }
    CN_ASSERT(E.fsm.adc_fault);                                   /* detected after the stuck time (~20 s) */
    CN_ASSERT(E.now - t0 >= 19000u && E.now - t0 <= 23000u);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_ADC);
    tenv_run(&E, 1000);
    CN_ASSERT(!polling());                                        /* 10r: a failed ADC is no reading: the lock gate fails closed */
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_V12_OFF);
    E.mock.adc_stuck = false;
    tenv_run(&E, 3000);
    CN_ASSERT(!E.fsm.adc_fault);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_OPEN);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void m2_implausible_and_jumping_values_are_invalid(void)
{
    /* 2026-12-04: a lone glitch (one sample) is no fault and leaves no error: the last good reading is shown meanwhile;
     * a persistent implausible reading (3 samples net) is the ADC fault with CN_ERR_ADC and V12 unknown (0) */
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_run(&E, 1000);
    CN_ASSERT_EQ(E.fsm.last_error, 0);
    E.mock.adc_force_on = true;
    E.mock.adc_force = 5000;                                      /* below 6 V, for one sample only */
    tenv_run(&E, 100);
    CN_ASSERT(!E.fsm.adc_fault);
    CN_ASSERT(E.fsm.v12_mv >= 14190 && E.fsm.v12_mv <= 14210);                            /* the last good reading */
    E.mock.adc_force = 14200;
    tenv_run(&E, 300);
    CN_ASSERT(!E.fsm.adc_fault);
    CN_ASSERT_EQ(E.fsm.last_error, 0);                            /* nothing latched */
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_ADC_FAULT], 0);
    E.mock.adc_force = 14200 + 2500;                              /* one 2.5 V step: a jump sample, then the new level is plausible */
    tenv_run(&E, 300);
    CN_ASSERT(!E.fsm.adc_fault);
    CN_ASSERT_EQ(E.fsm.last_error, 0);
    E.mock.adc_force = 5000;                                      /* below 6 V and staying there: fault after 3 samples */
    tenv_run(&E, 200);
    CN_ASSERT(!E.fsm.adc_fault);
    tenv_run(&E, 100);
    CN_ASSERT(E.fsm.adc_fault);
    CN_ASSERT_EQ(E.fsm.v12_mv, 0);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_ADC);
    E.mock.adc_force = 14200;                                     /* plausible again: the fault ends after the score has run down */
    tenv_run(&E, 100);
    tenv_run(&E, 300);
    CN_ASSERT(!E.fsm.adc_fault);
    E.mock.adc_force = 19000;                                     /* above 18 V and staying there */
    tenv_run(&E, 400);
    CN_ASSERT(E.fsm.adc_fault);
}

static void m2_adc_failure_allows_only_can_wake_sleep(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 300);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    E.mock.adc_force_on = true;
    E.mock.adc_force = 0xFFFF;
    tenv_run(&E, 610000);                                         /* quiet for 10 min: deep sleep */
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(!E.mock.last_sleep_timer_wake);
    CN_ASSERT(!E.fsm.uv_guard);                                   /* a broken ADC is not an undervoltage */
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_UV_LATCH], 0);
}

/* ======================================================================================= M3 */

static void m3_failed_mode_switch_never_leaves_normal_mode_open(void)
{
    fresh();                                                      /* a: listen-only and stopped fail, hard reset works */
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    E.mock.fail_set_mode = true;
    cn_fsm_set_ble(&E.fsm, false, false);
    CN_ASSERT(tenv_run_until_not_polling(&E, 3000));
    CN_ASSERT(E.mock.mode != CN_CAN_NORMAL);
    CN_ASSERT_EQ(E.mock.hard_reset_calls, 1);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT(E.mock.ev_count[CN_EV_MODE_FAULT] >= 1u);

    fresh();                                                      /* b: nothing works: FAULT, gate locked, retried */
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    E.mock.fail_set_mode = true;
    E.mock.fail_hard_reset = true;
    cn_fsm_set_ble(&E.fsm, false, false);
    CN_ASSERT(tenv_run_until_not_polling(&E, 3000));
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT(E.fsm.gate.locked && !E.fsm.gate.open);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_CAN_MODE);
    CN_ASSERT(E.fsm.mode_unsafe);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_NORMAL);                     /* the HAL really cannot do it */
    E.mock.fail_set_mode = false;                                 /* the next evaluate retries */
    tenv_run(&E, 200);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT(!E.fsm.mode_unsafe);

    fresh();                                                      /* c: read-back finds NORMAL outside polling */
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_run(&E, 3000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    E.mock.mode = CN_CAN_NORMAL;                                  /* e.g. a stray driver call */
    tenv_run(&E, 200);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT(E.mock.ev_count[CN_EV_MODE_FAULT] >= 1u);

    fresh();                                                      /* d: polling but the controller is not in NORMAL */
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    E.mock.mode = CN_CAN_LISTEN_ONLY;
    tenv_run(&E, 200);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_CAN_MODE);
}

/* ======================================================================================= M4/M5 */

static void m5_gate_checks_stop_conditions_per_request(void)
{
    fresh_manual();
    cn_mock_set_bus(&E.mock, 0, 14200);                           /* the bus goes quiet ... */
    E.now += 600;                                                 /* ... and nobody ticked the FSM yet */
    CN_ASSERT_EQ(cn_gate_request(&E.fsm.gate, 0, k_rd1, 3, E.now), CN_GATE_DENY_STOP);
}

/* ======================================================================================= L */

static void l1_error_passive_outside_polling_keeps_bitrate_unconfirmed(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_run(&E, 1500);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT(cn_car_awake_bitrate_confirmed(&E.fsm.aw));
    E.mock.inj_error_passive = true;
    tenv_run(&E, 100);
    CN_ASSERT(!cn_car_awake_bitrate_confirmed(&E.fsm.aw));
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&E.fsm.aw), 0);
}

static void l2_hard_reject_locks_the_gate_at_once(void)
{
    fresh_manual();
    cn_can_frame_t bad = sf_rd1();
    bad.id = 0x7DF;                                               /* functional OBD request */
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &bad), CN_GATE_DENY_ID);
    CN_ASSERT(E.fsm.gate.locked);                                 /* not at the next 100 ms tick */
    CN_ASSERT(!cn_gate_is_open(&E.fsm.gate));
    cn_can_frame_t good = sf_rd1();
    CN_ASSERT_EQ(cn_gate_request(&E.fsm.gate, 0, k_rd1, 3, E.now), CN_GATE_DENY_LOCKED);
    tenv_run(&E, 200);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    (void)good;
}

static void l4_padding_bytes_are_validated(void)
{
    fresh_manual();                                               /* single frame */
    CN_ASSERT_EQ(cn_gate_request(&E.fsm.gate, 0, k_rd1, 3, E.now), CN_GATE_OK);
    cn_can_frame_t f = sf_rd1();
    f.data[6] = 0x00;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &f), CN_GATE_DENY_ISOTP_FORMAT);
    CN_ASSERT_EQ(E.mock.tx_count, 0);

    fresh_manual();                                               /* flow control, bytes 3..7 */
    start_request();
    ecu_ff();
    cn_can_frame_t fc = fc_frame();
    fc.data[3] = 0x01;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &fc), CN_GATE_DENY_ISOTP_FORMAT);
    CN_ASSERT_EQ(E.mock.tx_count, 1);

    fresh_manual();                                               /* consecutive frame */
    uint8_t req[9] = { 0x22, 0xE0, 0x01, 0xE0, 0x02, 0xE0, 0x04, 0xE0, 0x05 };
    CN_ASSERT_EQ(cn_gate_request(&E.fsm.gate, 0, req, sizeof req, E.now), CN_GATE_OK);
    cn_can_frame_t ff;
    memset(&ff, (int)CN_ISOTP_PAD, sizeof ff);
    ff.id = CN_MOCK_ECU0_REQ; ff.ext = false; ff.len = 8; ff.data[0] = 0x10; ff.data[1] = 9;
    memcpy(&ff.data[2], req, 6);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &ff), CN_GATE_OK);
    cn_can_frame_t cf;
    memset(&cf, (int)CN_ISOTP_PAD, sizeof cf);
    cf.id = CN_MOCK_ECU0_REQ; cf.ext = false; cf.len = 8; cf.data[0] = 0x21;
    memcpy(&cf.data[1], &req[6], 3);
    cf.data[7] = 0x55;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &cf), CN_GATE_DENY_ISOTP_FORMAT);
    CN_ASSERT(E.fsm.gate.locked);                                 /* hard reject: locked at once (L2) */

    fresh_manual();                                               /* the same frames with correct padding pass */
    CN_ASSERT_EQ(cn_gate_request(&E.fsm.gate, 0, req, sizeof req, E.now), CN_GATE_OK);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &ff), CN_GATE_OK);
    cf.data[7] = (uint8_t)CN_ISOTP_PAD;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &cf), CN_GATE_OK);
}

static void l5_failed_clear_fault_changes_nothing(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    E.mock.inj_rx_error = true;
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 2500);
    cn_fsm_set_ble(&E.fsm, true, true);
    E.mock.fail_set_mode = true;
    E.mock.fail_hard_reset = true;
    CN_ASSERT(!cn_fsm_clear_fault(&E.fsm, true));
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT(E.fsm.gate.locked);                                 /* not unlocked */
    CN_ASSERT(E.fsm.fault_latched);                               /* not half cleared */
    E.mock.fail_set_mode = false;
    E.mock.fail_hard_reset = false;
    CN_ASSERT(cn_fsm_clear_fault(&E.fsm, true));
    CN_ASSERT(!E.fsm.gate.locked);
}

/* L3: the non-default session flag is per ECU and ends with every gate close */
static const cn_ecu_t l3_ecus[2] = { { 0x5A1, 0x5A9, false }, { 0x5B1, 0x5B9, false } };
static const cn_did_t l3_dids[2] = { { 0xE001, 0, true, 1000 }, { 0xE003, 1, false, 1000 } };
static const cn_tables_t l3_tbl = { l3_ecus, 2, l3_dids, 2, { 0u, 0u, 0u } };

typedef struct {
    uint32_t now;
    cn_mock_t mock;
    cn_hal_t hal;
    cn_car_awake_t aw;
    cn_gate_t g;
} l3_t;

static uint32_t l3_clk(void *c) { return ((l3_t *)c)->now; }

static void l3_per_ecu_session_flag(void)
{
    static l3_t e;
    memset(&e, 0, sizeof e);
    e.now = 1000;
    cn_mock_init(&e.mock, l3_clk, &e, &l3_tbl);
    cn_mock_hal(&e.mock, &e.hal);
    cn_car_awake_init(&e.aw, &l3_tbl, e.now);
    cn_gate_init(&e.g, &e.hal, &l3_tbl, &e.aw);
    for (int i = 0; i < 600 && !cn_car_awake_qualified(&e.aw); i++) {
        e.now += 100;
        cn_car_awake_tick(&e.aw, e.now, 14200);
        for (uint32_t k = 0; k < 40; k++) {
            cn_can_frame_t f;
            memset(&f, 0, sizeof f);
            f.id = 0x200u + (k % 16u);
            f.len = 8;
            cn_car_awake_on_frame(&e.aw, &f, e.now);
        }
    }
    cn_gate_set_state(&e.g, 3);
    cn_gate_set_app(&e.g, true);
    CN_ASSERT(cn_gate_open(&e.g));
    uint8_t s3[2] = { 0x10, 0x03 }, tp[2] = { 0x3E, 0x80 };
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, s3, 2, e.now), CN_GATE_OK);
    cn_gate_request_done(&e.g);
    e.now += 100;
    CN_ASSERT_EQ(cn_gate_request(&e.g, 1, tp, 2, e.now), CN_GATE_DENY_SESSION);   /* ECU 1 never entered 0x03 */
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, tp, 2, e.now), CN_GATE_OK);
    cn_gate_request_done(&e.g);
    cn_gate_close(&e.g);                                          /* T9 / T12 / sleep: sessions end */
    CN_ASSERT(cn_gate_open(&e.g));
    e.now += 3000;
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, tp, 2, e.now), CN_GATE_DENY_SESSION);
}

/* ======================================================================================= section 5 */

/* survivor 1: the V12_LOW stop must fire as V12_LOW, not be hidden by QUALIFY_LOST. The qualify second boundary is pushed out
 * so that it (which would only reset the qualify counter on a failing second) is not reached in the next tick.
 * 2026-12-04: the 12 V level above V_CRANK is no stop at all: V12_OFF is never raised. */
static void s5_v12_low_stop_is_not_masked_by_qualify_lost(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 3000);
    cn_mock_set_bus(&E.mock, 400, 11000);                         /* below V_CRANK (11.5 V): immediate */
    E.fsm.aw.sec_start = E.now + 100u;                            /* no qualify second boundary in the next tick (re-armed for the second one) */
    CN_ASSERT(cn_car_awake_qualified(&E.fsm.aw));
    tenv_step(&E);                                                /* the first reading is a plausibility jump (14.2 -> 11.0 V): ADC fault, no stop */
    CN_ASSERT(polling());
    E.fsm.aw.sec_start = E.now + 100u;
    tenv_step(&E);                                                /* the second one is plain low */
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_V12_LOW);

    fresh();                                                      /* negative control: 13.8 V (a sag of 0.4 V, above the lock gate's block level) stops nothing */
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 3000);
    cn_mock_set_bus(&E.mock, 400, 13800);
    tenv_run(&E, 15000);
    CN_ASSERT(polling());
    CN_ASSERT_EQ(E.fsm.stop_count, 0);
    fresh();                                                      /* 12.5 V is above V_CRANK but below the lock gate's level: V12_OFF, the lock gate's own reason */
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 3000);
    cn_mock_set_bus(&E.mock, 400, 12500);
    CN_ASSERT(tenv_run_until_not_polling(&E, 2000));
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_V12_OFF);
}

/* survivor 2: app loss drains ONLY if it is the only stop bit. App loss + bus quiet in one tick while a
 * multi-frame transaction is outstanding: stop at once, no drain, no frame afterwards. */
static void s5_app_loss_plus_another_stop_does_not_drain(void)
{
    fresh_manual();
    uint8_t req[9] = { 0x22, 0xE0, 0x01, 0xE0, 0x02, 0xE0, 0x04, 0xE0, 0x05 };
    CN_ASSERT_EQ(cn_gate_request(&E.fsm.gate, 0, req, sizeof req, E.now), CN_GATE_OK);
    cn_can_frame_t ff;
    memset(&ff, (int)CN_ISOTP_PAD, sizeof ff);
    ff.id = CN_MOCK_ECU0_REQ; ff.ext = false; ff.len = 8; ff.data[0] = 0x10; ff.data[1] = 9;
    memcpy(&ff.data[2], req, 6);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&E.fsm.gate, &ff), CN_GATE_OK);
    CN_ASSERT(cn_gate_outstanding(&E.fsm.gate));
    E.fsm.aw.last_foreign_ms = E.now - 600u;                      /* quiet for >= 500 ms ... */
    cn_mock_set_bus(&E.mock, 0, 14200);
    cn_fsm_set_ble(&E.fsm, false, false);                         /* ... and the app is gone, same tick */
    uint32_t tx = E.mock.tx_count;
    tenv_step(&E);
    CN_ASSERT(!polling());                                        /* no 1 s drain */
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_BUS_QUIET);
    CN_ASSERT(!E.fsm.draining);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    cn_can_frame_t cf;
    memset(&cf, (int)CN_ISOTP_PAD, sizeof cf);
    cf.id = CN_MOCK_ECU0_REQ; cf.ext = false; cf.len = 8; cf.data[0] = 0x21;
    memcpy(&cf.data[1], &req[6], 3);
    CN_ASSERT(cn_can_tx_gate_submit(&E.fsm.gate, &cf) != CN_GATE_OK);
    tenv_run(&E, 3000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);                            /* nothing after that tick */
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* survivor 3: INV-14 for real. Dirty running state + stale RTC "gate open" + garbage in the old struct:
 * after a reset the gate is closed, the counter is 0, the controller is not in normal mode and the first
 * frame goes out only after a full T_QUALIFY of foreign traffic. */
static void s5_inv14_reset_really_closes_everything(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 5000);
    CN_ASSERT(E.mock.tx_count > 0u);
    CN_ASSERT(cn_gate_is_open(&E.fsm.gate));
    memset(&E.fsm, 0xFF, sizeof E.fsm);                           /* the old RAM is garbage, not zero */
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.rtc_gate_open_stale = 1u;                                  /* RTC memory still says "open" */
    bi.wake = CN_WAKE_CAN;
    tenv_reboot(&E, &bi);
    CN_ASSERT(!cn_gate_is_open(&E.fsm.gate));
    CN_ASSERT(!E.fsm.gate.open && !E.fsm.gate.locked && !E.fsm.gate.outstanding && !E.fsm.gate.auth_active);
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&E.fsm.aw), 0);
    CN_ASSERT_EQ(E.fsm.boot.rtc_gate_open_stale, 0);
    CN_ASSERT(E.mock.mode != CN_CAN_NORMAL);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_BOOT);
    /* busy bus, bonded app, profile set: nothing may be sent before 30 s of qualification */
    E.poll_on = true;
    cn_mock_set_bus(&E.mock, 400, 14200);
    uint32_t t_boot = E.now;
    uint32_t tx = E.mock.tx_count;
    uint32_t t_first = 0;
    for (int i = 0; i < 600; i++) {
        tenv_step(&E);
        tenv_connect(&E, CN_PROFILE_DASHBOARD);
        if (t_first == 0u && E.mock.tx_count != tx) {
            t_first = E.now;
        }
        if (E.now - t_boot < 29000u) {
            CN_ASSERT_EQ(E.mock.tx_count, tx);
            CN_ASSERT(E.mock.mode != CN_CAN_NORMAL);
        }
    }
    CN_ASSERT(t_first != 0u);
    CN_ASSERT(t_first - t_boot >= 30000u);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* ======================================================================== round 4 (poller review): H-1, L-2 */

static const uint8_t k_dsc01[2] = { 0x10, 0x01 };

/* H-1: with the state DIDs bound, a drive state that stays unknown stops polling after CN_T_UNKNOWN_CAP_MS (STATE_UNKNOWN),
 * and the hold keeps the gate shut (30 min) even though the car stays awake and requalifies */
static void r4_unknown_drive_state_stops_polling_and_holds(void)
{
    fresh_manual();
    cn_fsm_bind_state_dids(&E.fsm, 0, 1);
    uint32_t t0 = E.now;
    while (polling() && E.now - t0 < 400000u) {
        tenv_step(&E);
    }
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_STATE_UNKNOWN);
    CN_ASSERT(E.now - t0 >= 118000u && E.now - t0 <= 125000u);
    CN_ASSERT(E.fsm.park_hold);
    CN_ASSERT_EQ(cn_fsm_state_unknown_ms(&E.fsm), 0);                 /* cleared by the stop */
    uint32_t t1 = E.now;
    while (E.now - t1 < 1700000u) {                                   /* 28 min: the bus is awake, qualify is long over */
        tenv_step(&E);
        tenv_connect(&E, CN_PROFILE_DASHBOARD);                       /* the stop took the permit back: the app keeps asking, the HOLD keeps the gate shut */
        CN_ASSERT(!polling());
        if (!polling() && E.now - t1 > 60000u && E.fsm.state == CN_ST_CAR_AWAKE_PASSIVE) {
            CN_ASSERT(!cn_gate_is_open(&E.fsm.gate));
        }
    }
    bool again = false;
    for (unsigned i = 0; i < 3000u && !again; i++) {                  /* the hold ends, the gate may open again (the app is still asking) */
        tenv_step(&E);
        tenv_connect(&E, CN_PROFILE_DASHBOARD);
        again = polling();
    }
    CN_ASSERT(again);
}

static void r4_unknown_rule_needs_bound_state_dids_and_ends_with_any_known_value(void)
{
    fresh_manual();                                                   /* not bound (no poller): the rule is off */
    uint32_t t0 = E.now;
    tenv_run(&E, 300000);
    CN_ASSERT(polling());
    CN_ASSERT_EQ(cn_fsm_state_unknown_ms(&E.fsm), 0);
    CN_ASSERT(E.now - t0 == 300000u);

    fresh_manual();                                                   /* bound, drive state refreshed: "ready" */
    cn_fsm_bind_state_dids(&E.fsm, 0, 1);
    for (int i = 0; i < 3000; i++) {
        if (i % 10 == 0) {
            cn_fsm_report_drive_state(&E.fsm, 2);
        }
        tenv_step(&E);
    }
    CN_ASSERT(polling());
    CN_ASSERT_EQ(cn_fsm_state_unknown_ms(&E.fsm), 0);

    fresh_manual();                                                   /* bound, charging known, drive unknown */
    cn_fsm_bind_state_dids(&E.fsm, 0, 1);
    for (int i = 0; i < 3000; i++) {
        if (i % 10 == 0) {
            cn_fsm_report_charge_state(&E.fsm, 2);
        }
        tenv_step(&E);
    }
    CN_ASSERT(polling());
    CN_ASSERT_EQ(cn_fsm_state_unknown_ms(&E.fsm), 0);

    fresh_manual();                                                   /* bound, "not ready" but KNOWN (1): only the park cap ends it */
    cn_fsm_bind_state_dids(&E.fsm, 0, 1);
    bool stopped = false;
    for (int i = 0; i < 7500 && !stopped; i++) {
        if (i % 10 == 0) {
            cn_fsm_report_drive_state(&E.fsm, 1);
        }
        tenv_step(&E);
        stopped = !polling();
    }
    CN_ASSERT(stopped);
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_PARK_CAP);

    fresh_manual();                                                   /* unknown for a while, then known again: counter restarts */
    cn_fsm_bind_state_dids(&E.fsm, 0, 1);
    tenv_run(&E, 90000);
    CN_ASSERT(cn_fsm_state_unknown_ms(&E.fsm) >= 85000u);
    cn_fsm_report_drive_state(&E.fsm, 2);
    tenv_run(&E, 500);
    CN_ASSERT_EQ(cn_fsm_state_unknown_ms(&E.fsm), 0);
    CN_ASSERT(polling());
}

/* H-1c: a state DID is never marked unsupported for good after one NRC */
static void r4_state_did_never_unsupported_after_nrc(void)
{
    fresh_manual();
    cn_fsm_bind_state_dids(&E.fsm, 0, 1);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x31);
    cn_fsm_report_uds(&E.fsm, 0, 1, CN_UDS_RES_NRC, 0x11);
    CN_ASSERT(!E.fsm.did_h[0].unsupported);
    CN_ASSERT(!E.fsm.did_h[1].unsupported);
    CN_ASSERT(cn_fsm_did_allowed(&E.fsm, 0, E.now));
    cn_fsm_report_uds(&E.fsm, 0, 2, CN_UDS_RES_NRC, 0x31);            /* every other DID still is */
    CN_ASSERT(E.fsm.did_h[2].unsupported);
    CN_ASSERT(!cn_fsm_did_allowed(&E.fsm, 2, E.now));
}

/* foreign-tester report: the event / error code reaches the HAL and the status */
static void r4_foreign_tester_report_sets_error_code(void)
{
    fresh_manual();
    CN_ASSERT_EQ(E.fsm.foreign_tester_events, 0);
    cn_fsm_report_foreign_tester(&E.fsm);
    CN_ASSERT_EQ(E.fsm.foreign_tester_events, 1);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_FOREIGN_TESTER);
}

/* L-2: read-only (0x22 only) whitelist: every other service, sub-function and length is denied */
static void r4_whitelist_read_only_denies_everything_but_0x22(void)
{
    const cn_tables_t *t = &cn_mock_tables;
    uint8_t p[16];
    for (unsigned sid = 0; sid < 256u; sid++) {
        if (sid == 0x22u) {
            continue;
        }
        for (unsigned len = 1; len <= 8u; len++) {
            memset(p, 0, sizeof p);
            p[0] = (uint8_t)sid;
            for (unsigned sub = 0; sub < 256u; sub += (len >= 2u ? 1u : 256u)) {
                p[1] = (uint8_t)sub;
                CN_ASSERT(cn_uds_whitelist_check_ro(t, 0, p, len, true) != CN_GATE_OK);
            }
        }
    }
    /* the two services the default whitelist still lets through: DSC default session, TesterPresent suppress-response */
    uint8_t tp[2] = { 0x3E, 0x80 };
    CN_ASSERT_EQ(cn_uds_whitelist_check(t, 0, k_dsc01, 2), CN_GATE_OK);
    CN_ASSERT_EQ(cn_uds_whitelist_check(t, 0, tp, 2), CN_GATE_OK);
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(t, 0, k_dsc01, 2, false), CN_GATE_OK);
    CN_ASSERT(cn_uds_whitelist_check_ro(t, 0, k_dsc01, 2, true) != CN_GATE_OK);
    CN_ASSERT(cn_uds_whitelist_check_ro(t, 0, tp, 2, true) != CN_GATE_OK);
    uint8_t wr[4] = { 0x2E, 0xE0, 0x01, 0 };                          /* WriteDataByIdentifier keeps its specific verdict */
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(t, 0, wr, 4, true), cn_uds_whitelist_check(t, 0, wr, 4));
    /* 0x22 itself works unchanged: every table DID, nothing else */
    for (unsigned k = 0; k < t->n_dids; k++) {
        p[0] = 0x22; p[1] = (uint8_t)(t->dids[k].did >> 8); p[2] = (uint8_t)t->dids[k].did;
        CN_ASSERT_EQ(cn_uds_whitelist_check_ro(t, t->dids[k].ecu, p, 3, true), CN_GATE_OK);
    }
    p[0] = 0x22; p[1] = 0xDE; p[2] = 0xAD;
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(t, 0, p, 3, true), CN_GATE_DENY_DID);
}

static void r4_gate_read_only_mode_at_gate_level_is_one_way(void)
{
    static const uint8_t rd[3] = { 0x22, 0xE0, 0x01 };
    fresh_manual();                                                   /* baseline: the default gate lets the DSC through */
    CN_ASSERT_EQ(cn_gate_request(&E.fsm.gate, 0, k_dsc01, 2, E.now), CN_GATE_OK);

    fresh_manual();
    cn_gate_set_read_only(&E.fsm.gate, true);
    CN_ASSERT(E.fsm.gate.read_only);
    cn_gate_set_read_only(&E.fsm.gate, false);                        /* cannot be loosened again */
    CN_ASSERT(E.fsm.gate.read_only);
    CN_ASSERT_EQ(cn_gate_request(&E.fsm.gate, 0, rd, 3, E.now), CN_GATE_OK);
    cn_gate_request_done(&E.fsm.gate);
    tenv_run(&E, 200);
    CN_ASSERT(cn_gate_request(&E.fsm.gate, 0, k_dsc01, 2, E.now) != CN_GATE_OK);

    fresh_manual();                                                   /* a reboot of the FSM (cn_gate_init) clears it */
    cn_gate_set_read_only(&E.fsm.gate, true);
    cn_gate_init(&E.fsm.gate, &E.hal, &cn_mock_tables, &E.fsm.aw);
    CN_ASSERT(!E.fsm.gate.read_only);
}

const cn_test_case_t cn_suite_review[] = {
    { "r4_unknown_drive_state_stops_polling_and_holds", r4_unknown_drive_state_stops_polling_and_holds },
    { "r4_unknown_rule_needs_bound_state_dids_and_ends_with_any_known_value", r4_unknown_rule_needs_bound_state_dids_and_ends_with_any_known_value },
    { "r4_state_did_never_unsupported_after_nrc", r4_state_did_never_unsupported_after_nrc },
    { "r4_foreign_tester_report_sets_error_code", r4_foreign_tester_report_sets_error_code },
    { "r4_whitelist_read_only_denies_everything_but_0x22", r4_whitelist_read_only_denies_everything_but_0x22 },
    { "r4_gate_read_only_mode_at_gate_level_is_one_way", r4_gate_read_only_mode_at_gate_level_is_one_way },
    { "b1_stale_drive_ready_does_not_defeat_park_cap", b1_stale_drive_ready_does_not_defeat_park_cap },
    { "b1_stale_charging_does_not_defeat_park_cap", b1_stale_charging_does_not_defeat_park_cap },
    { "b1_values_age_out_after_3_intervals", b1_values_age_out_after_3_intervals },
    { "b1_failed_read_makes_value_unknown", b1_failed_read_makes_value_unknown },
    { "b1_drive_off_is_level_triggered", b1_drive_off_is_level_triggered },
    { "b1_every_stop_and_fault_clears_both_values", b1_every_stop_and_fault_clears_both_values },
    { "b1_reset_forgets_vehicle_state", b1_reset_forgets_vehicle_state },
    { "h1_owner_guard_on_every_mutating_entry", h1_owner_guard_on_every_mutating_entry },
    { "h1_ble_task_uses_the_mailbox_only", h1_ble_task_uses_the_mailbox_only },
    { "h1_close_wins_against_a_submit_in_flight", h1_close_wins_against_a_submit_in_flight },
    { "h2_failed_deep_sleep_retries_then_resets", h2_failed_deep_sleep_retries_then_resets },
    { "m1_flow_control_credit_is_not_rearmed", m1_flow_control_credit_is_not_rearmed },
    { "m1_flow_control_frames_are_rate_limited", m1_flow_control_frames_are_rate_limited },
    { "m2_stuck_high_adc_is_a_failure", m2_stuck_high_adc_is_a_failure },
    { "m2_stuck_adc_with_bus_active_is_detected", m2_stuck_adc_with_bus_active_is_detected },
    { "m2_implausible_and_jumping_values_are_invalid", m2_implausible_and_jumping_values_are_invalid },
    { "m2_adc_failure_allows_only_can_wake_sleep", m2_adc_failure_allows_only_can_wake_sleep },
    { "m3_failed_mode_switch_never_leaves_normal_mode_open", m3_failed_mode_switch_never_leaves_normal_mode_open },
    { "m5_gate_checks_stop_conditions_per_request", m5_gate_checks_stop_conditions_per_request },
    { "l1_error_passive_outside_polling_keeps_bitrate_unconfirmed", l1_error_passive_outside_polling_keeps_bitrate_unconfirmed },
    { "l2_hard_reject_locks_the_gate_at_once", l2_hard_reject_locks_the_gate_at_once },
    { "l3_per_ecu_session_flag", l3_per_ecu_session_flag },
    { "l4_padding_bytes_are_validated", l4_padding_bytes_are_validated },
    { "l5_failed_clear_fault_changes_nothing", l5_failed_clear_fault_changes_nothing },
    { "s5_v12_low_stop_is_not_masked_by_qualify_lost", s5_v12_low_stop_is_not_masked_by_qualify_lost },
    { "s5_app_loss_plus_another_stop_does_not_drain", s5_app_loss_plus_another_stop_does_not_drain },
    { "s5_inv14_reset_really_closes_everything", s5_inv14_reset_really_closes_everything },
};
const size_t cn_suite_review_n = sizeof cn_suite_review / sizeof cn_suite_review[0];
