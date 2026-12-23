/* SPDX-License-Identifier: Apache-2.0
 * 2026-11-18: the real CAN transmit is commented out in the hardware layer. The core must stay correct when the HAL
 * cannot (tx_disabled hook) or does not (can_tx refuses every frame) transmit: no NORMAL mode, no FAULT, no bus-error
 * code, no retry storm, one report. Also round-2 LOW-10 (BLE auth failure in Status) and round-2 LOW-7 (the STOPPED
 * step of the listen-only fallback chain). */
#include <string.h>

#include "cn_test.h"
#include "tenv.h"

static tenv_t E;
static bool g_txdis;
static uint32_t g_txdis_calls;

static bool txdis_hook(void *ctx)
{
    (void)ctx;
    g_txdis_calls++;
    return g_txdis;
}

static void fresh_txdis(bool disabled)
{
    tenv_init(&E, NULL);
    E.poll_on = true;
    g_txdis = disabled;
    g_txdis_calls = 0;
    E.hal.tx_disabled = txdis_hook;                 /* the FSM holds a pointer to E.hal */
}

static bool is_bus_error(uint16_t e)
{
    return e == CN_ERR_BUS_OFF || e == CN_ERR_ERROR_PASSIVE || e == CN_ERR_BITRATE || e == CN_ERR_CAN_MODE ||
           e == CN_ERR_GATE_REJECT;
}

static void txdis_core_stays_passive_never_normal_and_reports_once(void)
{
    fresh_txdis(true);
    uint32_t errs0 = E.mock.ev_count[CN_EV_ERROR];
    CN_ASSERT(!tenv_to_polling(&E, CN_PROFILE_DASHBOARD));     /* car awake, bonded app, profile: still no polling */
    uint32_t sets = E.mock.mode_sets;
    for (int i = 0; i < 6000; i++) {                            /* 10 more minutes with the app asking */
        tenv_step(&E);
        CN_ASSERT(E.mock.mode != CN_CAN_NORMAL);
        if (E.mock.mode == CN_CAN_NORMAL) {
            break;
        }
    }
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT(!cn_gate_is_open(&E.fsm.gate));
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_TX_DISABLED);
    CN_ASSERT(E.fsm.tx_disabled_reported);
    CN_ASSERT(E.fsm.tx_disabled_blocks > 100u);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_ERROR], errs0 + 1u);    /* ONE report, not one per evaluation */
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_FAULT], 0);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_MODE_FAULT], 0);
    CN_ASSERT_EQ(E.mock.mode_sets, sets);                      /* no mode switching storm either */
    CN_ASSERT(!E.fsm.fault_latched);
    cn_status_t st;
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT(st.can_link != 5u && st.can_link != 4u && st.can_link != 3u);   /* not bus-off / error-passive / normal */
    CN_ASSERT_EQ(st.flags & (CN_FLAG_GATE_OPEN | CN_FLAG_FAULT), 0);
    CN_ASSERT(!is_bus_error(st.last_error));
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void txdis_core_still_sleeps_when_the_car_sleeps(void)
{
    fresh_txdis(true);
    CN_ASSERT(!tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    cn_mock_set_bus(&E.mock, 0, 12400);                         /* car goes to sleep */
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ADAPTER_SLEEP, 40u * 60u * 1000u));
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    CN_ASSERT(E.mock.ev_count[CN_EV_SLEEP] >= 1u);
}

static void txdis_hook_reports_again_only_after_a_reboot(void)
{
    fresh_txdis(true);
    CN_ASSERT(!tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_TX_DISABLED);
    cn_fsm_post_ble_auth_failure(&E.fsm);                        /* another error replaces it in Status ... */
    tenv_step(&E);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_BLE_AUTH);
    tenv_run(&E, 60000);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_BLE_AUTH);             /* ... and the tx-disabled report is not repeated */
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

static void txdis_hook_false_or_absent_changes_nothing(void)
{
    fresh_txdis(false);
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    CN_ASSERT(g_txdis_calls >= 1u);
    CN_ASSERT(E.mock.tx_count > 0u || cn_gate_is_open(&E.fsm.gate));
    CN_ASSERT(!E.fsm.tx_disabled_reported);
    tenv_init(&E, NULL);                                         /* tenv default: hook NULL */
    CN_ASSERT(E.hal.tx_disabled == NULL);
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    CN_ASSERT(E.fsm.last_error != CN_ERR_TX_DISABLED);
}

/* Defence in depth: a HAL WITHOUT the hook whose can_tx refuses every frame (what hal_can_tx does while the transmit is
 * commented out). The gate counts soft TX_FAIL denies, the FSM never faults, never reports a bus error, and the attempts
 * stay bounded (the 4.7 timeout / backoff rules) instead of a retry storm. */
static void hal_refusing_every_frame_is_bounded_and_not_a_bus_fault(void)
{
    tenv_init(&E, NULL);
    E.poll_on = true;
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    E.mock.fail_tx = true;
    uint32_t tx0 = E.mock.tx_count;
    tenv_run(&E, 10u * 60u * 1000u);
    uint32_t attempts = E.mock.tx_count - tx0;
    CN_ASSERT(attempts > 0u);
    CN_ASSERT(attempts <= 600u);                                 /* at most one attempt per second on average */
    CN_ASSERT(E.fsm.state != CN_ST_FAULT);
    CN_ASSERT(!E.fsm.fault_latched);
    CN_ASSERT(!is_bus_error(E.fsm.last_error));
    CN_ASSERT_EQ(E.fsm.gate.stats.denied_hard, 0);
    CN_ASSERT(E.fsm.gate.stats.by_reason[CN_GATE_TX_FAIL] >= 1u);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* round-2 LOW-10: a BLE authentication failure reaches Status last_error through the mailbox, nothing else changes */
static void low10_ble_auth_failure_reaches_last_error(void)
{
    tenv_init(&E, NULL);
    tenv_run(&E, 1000);
    cn_state_t s = E.fsm.state;
    cn_fsm_post_ble_auth_failure(&E.fsm);
    CN_ASSERT(E.fsm.last_error != CN_ERR_BLE_AUTH);              /* applied by the owner at the next tick */
    tenv_step(&E);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_BLE_AUTH);
    CN_ASSERT_EQ(E.fsm.state, s);
    cn_status_t st;
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.last_error, CN_ERR_BLE_AUTH);
}

/* round-2 LOW-7: the STOPPED step of the listen-only fallback chain (force_listen_only). Listen-only fails, STOPPED
 * works: the stop must succeed WITHOUT the hard reset and without FAULT. A mutation that drops the STOPPED step makes the
 * chain go to can_hard_reset (or FAULT) and fails here. */
static int g_lom_fail;
static uint32_t g_hard_resets;
static int (*g_mock_set_mode)(void *ctx, cn_can_mode_t m);
static int set_mode_lom_fails(void *ctx, cn_can_mode_t m)
{
    if (g_lom_fail && m == CN_CAN_LISTEN_ONLY) {
        return -1;
    }
    return g_mock_set_mode(ctx, m);
}
static int hard_reset_count(void *ctx)
{
    (void)ctx;
    g_hard_resets++;
    return 0;
}

static void low7_stopped_step_of_the_listen_only_fallback(void)
{
    tenv_init(&E, NULL);
    g_mock_set_mode = E.hal.can_set_mode;
    E.hal.can_set_mode = set_mode_lom_fails;
    E.hal.can_hard_reset = hard_reset_count;
    g_lom_fail = 0;
    g_hard_resets = 0;
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    g_lom_fail = 1;
    cn_fsm_post_profile(&E.fsm, CN_PROFILE_OFF);                 /* stop: listen-only fails, STOPPED must be used */
    tenv_step(&E);
    CN_ASSERT(!cn_fsm_is_polling(&E.fsm));
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_STOPPED);
    CN_ASSERT_EQ(g_hard_resets, 0);
    CN_ASSERT(E.fsm.state != CN_ST_FAULT);
    CN_ASSERT(!E.fsm.mode_unsafe);
    g_lom_fail = 0;
}

const cn_test_case_t cn_suite_txdis[] = {
    { "txdis_core_stays_passive_never_normal_and_reports_once", txdis_core_stays_passive_never_normal_and_reports_once },
    { "txdis_core_still_sleeps_when_the_car_sleeps", txdis_core_still_sleeps_when_the_car_sleeps },
    { "txdis_hook_reports_again_only_after_a_reboot", txdis_hook_reports_again_only_after_a_reboot },
    { "txdis_hook_false_or_absent_changes_nothing", txdis_hook_false_or_absent_changes_nothing },
    { "hal_refusing_every_frame_is_bounded_and_not_a_bus_fault", hal_refusing_every_frame_is_bounded_and_not_a_bus_fault },
    { "low10_ble_auth_failure_reaches_last_error", low10_ble_auth_failure_reaches_last_error },
    { "low7_stopped_step_of_the_listen_only_fallback", low7_stopped_step_of_the_listen_only_fallback },
};
const size_t cn_suite_txdis_n = sizeof cn_suite_txdis / sizeof cn_suite_txdis[0];
