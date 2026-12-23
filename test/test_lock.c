/* SPDX-License-Identifier: Apache-2.0
 * 2026-12-14 (10r): the car_locked_or_sleeping gate (cn_lockgate.h, wired into the core's stop mask) and the two new stop rules on the answers.
 * Incident: the car alarm sounded when the car was locked while the app polled; C5: with a locked car (12 V 13.2 V) the web guard said "awake" and the
 * car answered for 25 s. The lock is not visible on the OBD bus; 12 V is the one passive signal, used as a BLOCK only (never as a permit). */
#include <string.h>

#include "cn_adapter_fsm.h"
#include "cn_lockgate.h"
#include "cn_test.h"
#include "tenv.h"

static tenv_t E;

static bool polling(void)
{
    return E.fsm.state == CN_ST_ACTIVE_POLLING || E.fsm.state == CN_ST_CHARGING_POLLING;
}

/* the car image: silent bus, one request = one batch; the test poller does not run (a batch stays open until a stop or the 15 s limit) */
static void car_fresh(uint16_t v12_mv)
{
    tenv_init(&E, NULL);
    cn_fsm_set_silent_bus(&E.fsm, true);
    cn_fsm_set_batch_mode(&E.fsm, true);
    E.poll_on = false;
    cn_mock_set_ecu_did_len(&E.mock, 6);                      /* multi-frame answers: a drain would send a flow control */
    cn_mock_set_bus(&E.mock, 0, v12_mv);
    cn_fsm_set_ble(&E.fsm, true, true);
}

static bool start_batch(void)
{
    if (!cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD)) {
        return false;
    }
    for (uint32_t t = 0; t < 10000u && !(polling() && E.fsm.gate.open); t += 100u) {
        cn_fsm_post_app_seen(&E.fsm);
        tenv_step(&E);
    }
    return polling() && E.fsm.gate.open;
}

/* ---------------------------------------------------------------- the pure gate */

static void lock_constants_are_the_decided_values(void)
{
    CN_ASSERT_EQ(CN_LOCK_V_BLOCK_MV, 13700u);
    CN_ASSERT_EQ(CN_LOCK_V_CLEAR_MV, 14000u);
    CN_ASSERT_EQ(CN_LOCK_CLEAR_HOLD_MS, 2000u);
    CN_ASSERT_EQ(CN_LOCK_FALL_MV, 1000u);
    CN_ASSERT_EQ(CN_LOCK_FALL_WINDOW_MS, 30000u);
    CN_ASSERT_EQ(CN_LOCK_CHG_MIN_W, 1000u);
    CN_ASSERT_EQ(CN_LOCK_CHG_FRESH_MS, 10000u);
    CN_ASSERT_EQ(CN_ECU_SILENT_TO_STOP, 2u);
}

static void lock_gate_blocks_below_13700_and_only_there(void)
{
    cn_lockgate_t g;
    cn_lockgate_init(&g);
    CN_ASSERT_EQ(cn_lockgate_state(&g, 0), CN_LG_NO_READING);        /* nothing measured yet: closed */
    cn_lockgate_update(&g, 100, 14800, true);
    CN_ASSERT_EQ(cn_lockgate_state(&g, 100), CN_LG_OPEN);            /* awake */
    cn_lockgate_update(&g, 200, 13700, true);
    CN_ASSERT_EQ(cn_lockgate_state(&g, 200), CN_LG_FALL);            /* 13,700 itself is not "below", but the 1.1 V fall in 100 ms latched it */
    cn_lockgate_init(&g);
    cn_lockgate_update(&g, 100, 13700, true);                        /* a first reading exactly at the level: open (no history, no fall) */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 100), CN_LG_OPEN);
    cn_lockgate_update(&g, 200, 13699, true);                        /* one millivolt below: blocked at the very sample */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 200), CN_LG_LOW);
    cn_lockgate_init(&g);
    cn_lockgate_update(&g, 100, 13224, true);                        /* the locked plateau (13.19 .. 13.27 V) */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 100), CN_LG_LOW);
    cn_lockgate_update(&g, 200, 12400, true);                        /* the rest level after minutes */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 200), CN_LG_LOW);
    cn_lockgate_update(&g, 300, 13900, true);                        /* a low reading latches without any fall: 13.9 V afterwards is still blocked */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 300), CN_LG_FALL);
    cn_lockgate_init(&g);
    cn_lockgate_update(&g, 100, 14614, true);                        /* the lowest awake reading ever recorded (10q) */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 100), CN_LG_OPEN);
}

static void lock_gate_fall_rule_is_one_volt_in_thirty_seconds_from_the_last_high_reading(void)
{
    cn_lockgate_t g;
    cn_lockgate_init(&g);
    cn_lockgate_update(&g, 1000, 15000, true);
    cn_lockgate_update(&g, 2000, 14000, true);                       /* exactly 1.0 V down: not MORE than 1 V */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 2000), CN_LG_OPEN);
    cn_lockgate_update(&g, 3000, 13900, true);                       /* 14.9 .. wait: from the last reading >= 14.0 V (14,000 at t=2000): 0.1 V */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 3000), CN_LG_OPEN);
    cn_lockgate_init(&g);
    cn_lockgate_update(&g, 1000, 15000, true);
    cn_lockgate_update(&g, 5000, 13900, true);                       /* 1.1 V down, still above 13.7 V: the fall rule blocks it */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 5000), CN_LG_FALL);
    cn_lockgate_init(&g);
    cn_lockgate_update(&g, 1000, 15000, true);
    cn_lockgate_update(&g, 31000, 13900, true);                      /* exactly 30 s later: inside the window */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 31000), CN_LG_FALL);
    cn_lockgate_init(&g);
    cn_lockgate_update(&g, 1000, 15000, true);
    cn_lockgate_update(&g, 31001, 13900, true);                      /* 1 ms later: the high reading is too old, 13.9 V is inside the band */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 31001), CN_LG_OPEN);
}

static void lock_gate_latch_clears_only_after_two_seconds_at_14v(void)
{
    cn_lockgate_t g;
    cn_lockgate_init(&g);
    cn_lockgate_update(&g, 1000, 14800, true);
    cn_lockgate_update(&g, 1100, 13250, true);                       /* locked */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 1100), CN_LG_LOW);
    cn_lockgate_update(&g, 2000, 13900, true);                       /* the band keeps the last decision: still blocked */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 2000), CN_LG_FALL);
    cn_lockgate_update(&g, 3000, 14000, true);                       /* the hold starts */
    cn_lockgate_update(&g, 4900, 14000, true);                       /* 1.9 s */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 4900), CN_LG_FALL);
    cn_lockgate_update(&g, 5000, 13999, true);                       /* a dip below 14.0 V restarts the hold */
    cn_lockgate_update(&g, 5100, 14200, true);
    cn_lockgate_update(&g, 7000, 14200, true);                       /* 1.9 s again */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 7000), CN_LG_FALL);
    cn_lockgate_update(&g, 7100, 14200, true);                       /* 2.0 s: cleared */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 7100), CN_LG_OPEN);
    cn_lockgate_update(&g, 7200, 13900, true);                       /* and a small sag afterwards is just the band: open */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 7200), CN_LG_OPEN);
}

static void lock_gate_no_reading_fails_closed_and_needs_the_hold_to_recover(void)
{
    cn_lockgate_t g;
    cn_lockgate_init(&g);
    cn_lockgate_update(&g, 1000, 14800, true);
    cn_lockgate_update(&g, 1100, 0, false);                          /* ADC fault / glitch score reached */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 1100), CN_LG_NO_READING);
    cn_lockgate_update(&g, 1200, 14800, true);                       /* reading back: still latched */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 1200), CN_LG_FALL);
    cn_lockgate_update(&g, 3200, 14800, true);
    CN_ASSERT_EQ(cn_lockgate_state(&g, 3200), CN_LG_OPEN);
    cn_lockgate_update(&g, 3300, 0, true);                           /* a valid flag with 0 mV is no reading either */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 3300), CN_LG_NO_READING);
}

static void lock_gate_charging_bypass_rules(void)
{
    cn_lockgate_t g;
    cn_lockgate_init(&g);
    cn_lockgate_update(&g, 1000, 14800, true);
    cn_lockgate_update(&g, 1100, 13250, true);                       /* charger idle phase / locked plateau */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 1100), CN_LG_LOW);
    cn_lockgate_set_charge_power(&g, true, 999, 1000);               /* 0.999 kW: below the minimum */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 1100), CN_LG_LOW);
    cn_lockgate_set_charge_power(&g, true, 1000, 1000);              /* 1 kW, 0.1 s old */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 1100), CN_LG_OPEN);           /* bypass (the 12 V block only) */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 11000), CN_LG_OPEN);          /* exactly 10 s old */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 11001), CN_LG_LOW);           /* 10.001 s: gone */
    cn_lockgate_set_charge_power(&g, true, 9800, 20000);
    CN_ASSERT_EQ(cn_lockgate_state(&g, 20500), CN_LG_OPEN);
    cn_lockgate_set_charge_power(&g, false, 0, 20400);               /* a later read without charging withdraws it at once */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 20500), CN_LG_LOW);
    cn_lockgate_set_charge_power(&g, true, 9800, 20400);
    cn_lockgate_update(&g, 20600, 0, false);                         /* no 12 V reading: the bypass never covers it */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 20600), CN_LG_NO_READING);
    cn_lockgate_update(&g, 20700, 13250, true);
    cn_lockgate_set_charge_power(&g, true, 9800, 21000);             /* a receive stamp a little ahead of the evaluation clock still counts */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 20700), CN_LG_OPEN);
    cn_lockgate_set_charge_power(&g, true, 9800, 22000);             /* far ahead (a bad stamp): no evidence */
    CN_ASSERT_EQ(cn_lockgate_state(&g, 20700), CN_LG_LOW);
}

/* ---------------------------------------------------------------- in the core: every request path is refused, nothing is sent */

static void lock_refuses_every_request_path_and_sends_nothing(void)
{
    static const uint8_t profiles[3] = { CN_PROFILE_DASHBOARD, CN_PROFILE_DRIVING, CN_PROFILE_CHARGING };
    car_fresh(13200);                                         /* the locked plateau; the first tick closes the gate */
    tenv_run(&E, 300);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_LOW);
    for (int k = 0; k < 3; k++) {
        CN_ASSERT(!cn_fsm_set_profile(&E.fsm, profiles[k]));                 /* BLE 0x01 with a profile */
    }
    CN_ASSERT(!cn_fsm_set_web_poll_profile(&E.fsm, true, CN_PROFILE_DASHBOARD));      /* web Start (plain) */
    CN_ASSERT(!cn_fsm_set_web_poll_profile(&E.fsm, true, CN_PROFILE_CHARGING));       /* web Start charge */
    cn_fsm_set_web_poll(&E.fsm, true);
    CN_ASSERT(!E.fsm.web_poll);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT(E.fsm.lock_refusals >= 6u);
    /* the mailbox paths (BLE task / HTTP task): applied at the next tick, refused there, never opens, never opens late */
    cn_fsm_post_profile(&E.fsm, CN_PROFILE_DASHBOARD);
    tenv_run(&E, 1000);
    cn_fsm_post_web_poll(&E.fsm, true);
    tenv_run(&E, 1000);
    cn_fsm_post_web_poll_chg(&E.fsm);
    tenv_run(&E, 1000);
    cn_fsm_post_ble_batch(&E.fsm);                            /* the BLE fault-code read's own batch (0x04) and the cell check ride on a batch too */
    tenv_run(&E, 1000);
    cn_mock_set_bus(&E.mock, 0, 14800);                       /* the 12 V comes back: nothing asked meanwhile may open late */
    tenv_run(&E, 20000);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, 0u);                        /* nothing was ever sent */
    CN_ASSERT_EQ(E.fsm.gate.stats.requests_authorised, 0u);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT_EQ(E.fsm.stop_count, 0);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* a request that is waiting for its session (not yet qualified, a normal bus) when the car is locked is WITHDRAWN: it must not open late when the 12 V returns */
static void lock_a_pending_request_is_withdrawn_and_never_opens_late(void)
{
    tenv_init(&E, NULL);
    E.poll_on = false;
    cn_mock_set_bus(&E.mock, 400, 14800);                    /* a busy bus: the 30 s qualification has to run before the gate may open */
    cn_fsm_set_ble(&E.fsm, true, true);
    tenv_run(&E, 3000);
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));       /* accepted: the gate is open, the car awake */
    tenv_run(&E, 5000);
    CN_ASSERT(!polling());                                    /* still qualifying */
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_DASHBOARD);
    cn_mock_set_bus(&E.mock, 400, 13200);                     /* the car is locked while the request waits */
    tenv_run(&E, 3000);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);     /* withdrawn */
    CN_ASSERT(E.fsm.lock_refusals >= 1u);
    cn_mock_set_bus(&E.mock, 400, 14800);                     /* the 12 V is back: nothing may open now */
    tenv_run(&E, 90000);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
    CN_ASSERT_EQ(E.fsm.gate.stats.requests_authorised, 0u);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void lock_off_and_stop_always_pass(void)
{
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_mock_set_bus(&E.mock, 0, 13200);
    tenv_run(&E, 500);
    CN_ASSERT(!polling());
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_OFF));              /* OFF: accepted while the gate is closed */
    CN_ASSERT(cn_fsm_set_web_poll_profile(&E.fsm, false, CN_PROFILE_OFF));   /* web Stop: accepted */
    cn_fsm_post_web_poll(&E.fsm, false);
    cn_fsm_post_profile(&E.fsm, 0);
    tenv_run(&E, 500);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
}

static void lock_stops_a_running_batch_at_once_without_a_drain(void)
{
    car_fresh(14800);
    CN_ASSERT(start_batch());
    tenv_run(&E, 1000);
    uint32_t tx = E.mock.tx_count;
    uint32_t t0 = E.now;
    cn_mock_set_bus(&E.mock, 0, 13200);                       /* the lock: 14.8 -> 13.2 V */
    CN_ASSERT(tenv_run_until_not_polling(&E, 1000));
    CN_ASSERT(E.now - t0 <= 200u);                            /* within two ticks */
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_V12_OFF);
    CN_ASSERT(!E.fsm.draining);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    tenv_run(&E, 20000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);                        /* not even a session reset after the stop */
    CN_ASSERT_EQ(tenv_violations(&E), 0);
    cn_status_t st;
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.lock_gate, CN_LG_LOW);
}

static void lock_fall_rule_blocks_above_13v7_and_the_latch_needs_14v_for_2s(void)
{
    car_fresh(15000);
    tenv_run(&E, 300);
    cn_mock_set_bus(&E.mock, 0, 13900);                       /* 1.1 V down within 30 s: blocked although above 13.7 V */
    tenv_run(&E, 300);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_FALL);
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 40000);                                      /* the band keeps the block, also after the fall window is over */
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_FALL);
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    cn_mock_set_bus(&E.mock, 0, 14000);
    tenv_run(&E, 1800);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_FALL);       /* 1.8 s: not yet */
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 400);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_OPEN);
    CN_ASSERT(start_batch());                                 /* only now a request is taken */
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void lock_charging_bypass_in_the_core(void)
{
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_mock_set_bus(&E.mock, 0, 13200);                       /* charger idle phase / locked and charging: 12 V low */
    for (int i = 0; i < 30; i++) {                            /* the poller reads 7 kW every second: the evidence is refreshed */
        cn_fsm_set_charge_power(&E.fsm, true, 7000u, E.now);
        cn_fsm_post_app_seen(&E.fsm);
        tenv_step(&E);
        if (E.fsm.state != CN_ST_ACTIVE_POLLING && E.fsm.state != CN_ST_CHARGING_POLLING) {
            break;
        }
    }
    CN_ASSERT(polling());                                     /* 3 s at 13.2 V and still polling: bypassed */
    CN_ASSERT_EQ(E.fsm.stop_count, 0);
    uint32_t last_read = E.now;
    for (int i = 0; i < 200 && polling(); i++) {              /* the evidence is no longer refreshed (nothing read) */
        cn_fsm_post_app_seen(&E.fsm);
        tenv_step(&E);
    }
    CN_ASSERT(!polling());
    CN_ASSERT(E.now - last_read >= 10000u && E.now - last_read <= 10400u);   /* 10 s after the last 7 kW read */
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_V12_OFF);
    /* a read of 0.5 kW (the charger paused) takes the bypass away at once */
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_mock_set_bus(&E.mock, 0, 13200);
    cn_fsm_set_charge_power(&E.fsm, true, 7000u, E.now);
    tenv_run(&E, 500);
    CN_ASSERT(polling());
    cn_fsm_set_charge_power(&E.fsm, true, 500u, E.now);
    CN_ASSERT(tenv_run_until_not_polling(&E, 500));
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_V12_OFF);
    /* without any evidence a non-charging car at 13.2 V is blocked (the locked plateau) */
    car_fresh(13200);
    tenv_run(&E, 300);
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void lock_sensor_failure_fails_closed_even_while_charging(void)
{
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_fsm_set_charge_power(&E.fsm, true, 7000u, E.now);
    E.mock.adc_force_on = true;                               /* floating pin */
    E.mock.adc_force = 0xFFFF;
    for (int i = 0; i < 20 && polling(); i++) {
        cn_fsm_set_charge_power(&E.fsm, true, 7000u, E.now);
        cn_fsm_post_app_seen(&E.fsm);
        tenv_step(&E);
    }
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_V12_OFF);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_NO_READING);
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    CN_ASSERT(!cn_fsm_set_web_poll_profile(&E.fsm, true, CN_PROFILE_CHARGING));
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void lock_the_uds_awake_evidence_opens_nothing(void)
{
    car_fresh(13200);
    tenv_run(&E, 300);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);        /* a positive answer: car_state says awake (status text) ... */
    cn_status_t st;
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.car_state, 2);
    CN_ASSERT(cn_fsm_uds_awake(&E.fsm, E.fsm.now));
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));      /* ... but it is no permit */
    CN_ASSERT_EQ(st.lock_gate, CN_LG_LOW);
}

/* ---------------------------------------------------------------- stop rules on the answers */

static void stop_two_timeouts_on_an_ecu_that_answered_stop_the_batch(void)
{
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);        /* the ECU answered: now it counts */
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    tenv_run(&E, 300);
    CN_ASSERT(polling());                                     /* one timeout is nothing */
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);        /* consecutive: an answer in between resets it */
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    tenv_run(&E, 300);
    CN_ASSERT(polling());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_ISOTP_ERR, 0); /* the second in a row (an ISO-TP error counts as a timeout) */
    CN_ASSERT(!cn_fsm_request_permit(&E.fsm));                /* refused before the next tick: no request goes out */
    CN_ASSERT(tenv_run_until_not_polling(&E, 500));
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_ECU_SILENT);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    /* an ECU that never answered in this boot: two timeouts are not this rule (the 3-in-a-row skip rule is unchanged) */
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    tenv_run(&E, 300);
    CN_ASSERT(polling());
    /* a negative answer is an answer: NRC first (that is the first-request rule, so use a second ECU request) then two timeouts stop it */
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x22);
    cn_fsm_report_uds(&E.fsm, 0, 1, CN_UDS_RES_TIMEOUT, 0);
    cn_fsm_report_uds(&E.fsm, 0, 1, CN_UDS_RES_TIMEOUT, 0);
    CN_ASSERT(tenv_run_until_not_polling(&E, 500));
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_ECU_SILENT);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void stop_the_obc_is_exempt_from_the_silent_ecu_rule(void)
{
    static cn_ecu_t ecus[1];
    static cn_tables_t alt;
    car_fresh(14800);
    memcpy(ecus, cn_mock_tables.ecus, sizeof ecus);                 /* the mock table has ONE ECU */
    ecus[0].req_id = CN_OBC_REQ_ID;                           /* ECU 0 plays the OBC (request id 0x744) */
    ecus[0].ext = false;
    alt = cn_mock_tables;
    alt.ecus = ecus;
    E.fsm.tbl = &alt;                                         /* the core reads only the ids of the table in cn_fsm_report_uds */
    CN_ASSERT(start_batch());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    tenv_run(&E, 1000);
    CN_ASSERT(polling());                                     /* exempt: the OBC is legitimately silent without a charge session */
    CN_ASSERT_EQ(E.fsm.stop_count, 0);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void stop_a_nrc_on_the_first_request_of_a_batch_stops_it(void)
{
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x78);    /* responsePending is no final answer */
    tenv_run(&E, 300);
    CN_ASSERT(polling());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x22);    /* the first final answer is negative */
    CN_ASSERT(!cn_fsm_request_permit(&E.fsm));
    CN_ASSERT(tenv_run_until_not_polling(&E, 500));
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_FIRST_NRC);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    /* the same NRC as the SECOND request (after a positive first one) only skips the DID, as before */
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);
    cn_fsm_report_uds(&E.fsm, 0, 1, CN_UDS_RES_NRC, 0x22);
    tenv_run(&E, 1000);
    CN_ASSERT(polling());
    CN_ASSERT_EQ(E.fsm.stop_count, 0);
    /* a timeout as the first answer is not an NRC */
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    tenv_run(&E, 1000);
    CN_ASSERT(polling());
    /* the next batch starts with a first request again */
    car_fresh(14800);
    CN_ASSERT(start_batch());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_OFF));
    CN_ASSERT(tenv_run_until_not_polling(&E, 2000));
    CN_ASSERT(start_batch());
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x31);
    CN_ASSERT(tenv_run_until_not_polling(&E, 500));
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_FIRST_NRC);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

const cn_test_case_t cn_suite_lock[] = {
    { "lock_constants_are_the_decided_values", lock_constants_are_the_decided_values },
    { "lock_gate_blocks_below_13700_and_only_there", lock_gate_blocks_below_13700_and_only_there },
    { "lock_gate_fall_rule_is_one_volt_in_thirty_seconds_from_the_last_high_reading", lock_gate_fall_rule_is_one_volt_in_thirty_seconds_from_the_last_high_reading },
    { "lock_gate_latch_clears_only_after_two_seconds_at_14v", lock_gate_latch_clears_only_after_two_seconds_at_14v },
    { "lock_gate_no_reading_fails_closed_and_needs_the_hold_to_recover", lock_gate_no_reading_fails_closed_and_needs_the_hold_to_recover },
    { "lock_gate_charging_bypass_rules", lock_gate_charging_bypass_rules },
    { "lock_refuses_every_request_path_and_sends_nothing", lock_refuses_every_request_path_and_sends_nothing },
    { "lock_a_pending_request_is_withdrawn_and_never_opens_late", lock_a_pending_request_is_withdrawn_and_never_opens_late },
    { "lock_off_and_stop_always_pass", lock_off_and_stop_always_pass },
    { "lock_stops_a_running_batch_at_once_without_a_drain", lock_stops_a_running_batch_at_once_without_a_drain },
    { "lock_fall_rule_blocks_above_13v7_and_the_latch_needs_14v_for_2s", lock_fall_rule_blocks_above_13v7_and_the_latch_needs_14v_for_2s },
    { "lock_charging_bypass_in_the_core", lock_charging_bypass_in_the_core },
    { "lock_sensor_failure_fails_closed_even_while_charging", lock_sensor_failure_fails_closed_even_while_charging },
    { "lock_the_uds_awake_evidence_opens_nothing", lock_the_uds_awake_evidence_opens_nothing },
    { "stop_two_timeouts_on_an_ecu_that_answered_stop_the_batch", stop_two_timeouts_on_an_ecu_that_answered_stop_the_batch },
    { "stop_the_obc_is_exempt_from_the_silent_ecu_rule", stop_the_obc_is_exempt_from_the_silent_ecu_rule },
    { "stop_a_nrc_on_the_first_request_of_a_batch_stops_it", stop_a_nrc_on_the_first_request_of_a_batch_stops_it },
};
const size_t cn_suite_lock_n = sizeof cn_suite_lock / sizeof cn_suite_lock[0];
