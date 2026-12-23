/* SPDX-License-Identifier: Apache-2.0
 * Round-2 review (2026-11-13): MED-1 (BLE mailbox loses a disconnect) and MED-4 (undervoltage guard that can never
 * clear in voltage-poll mode). Both fail on the code as reviewed. */
#include <string.h>

#include "cn_test.h"
#include "tenv.h"

static tenv_t E;

static void fresh(void)
{
    tenv_init(&E, NULL);
    E.poll_on = false;
}

/* MED-1: a disconnect followed by a reconnect inside ONE 100 ms tick must still reset the profile to OFF (spec 4.7).
 * "Latest wins" mailbox: the disconnect was erased and the old profile survived the reconnect. */
static void med1_disconnect_then_reconnect_in_one_tick_resets_profile(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    CN_ASSERT_EQ(E.fsm.profile, CN_PROFILE_DASHBOARD);
    cn_fsm_post_ble(&E.fsm, false, false);               /* link lost ... */
    cn_fsm_post_ble(&E.fsm, true, true);                 /* ... and back before the owner ran */
    tenv_step(&E);
    CN_ASSERT_EQ(E.fsm.profile, CN_PROFILE_OFF);
    CN_ASSERT(E.fsm.ble_connected && E.fsm.ble_bonded);  /* the final level is applied */
    CN_ASSERT(!cn_fsm_is_polling(&E.fsm));               /* and polling stopped (profile OFF / APP stop) */
}

/* MED-1: connect then disconnect in one tick ends disconnected, never "connected and bonded" */
static void med1_connect_then_disconnect_ends_disconnected(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_run(&E, 500);
    cn_fsm_post_ble(&E.fsm, true, true);
    cn_fsm_post_ble(&E.fsm, false, false);
    tenv_step(&E);
    CN_ASSERT(!E.fsm.ble_connected);
    CN_ASSERT(!E.fsm.ble_bonded);
}

/* MED-1: the sticky bit is consumed once; a plain re-post of the same level later does not reset the profile again */
static void med1_sticky_bit_is_consumed_once(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    cn_fsm_post_ble(&E.fsm, true, true);                 /* level re-post (the BLE layer repeats the state) */
    tenv_step(&E);
    CN_ASSERT_EQ(E.fsm.profile, CN_PROFILE_DASHBOARD);
    CN_ASSERT(cn_fsm_is_polling(&E.fsm));
}

/* MED-4: voltage-poll mode. A timer wake whose HAL fast path confirmed V12 >= clear level clears the latched guard.
 * Before: the guard could only be cleared by a CAN wake or a power-on reset, which never happen in this mode. */
static void med4_confirmed_high_voltage_timer_wake_clears_the_guard(void)
{
    fresh();
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_TIMER;
    bi.uv_guard_latched = true;
    bi.hv_wake_confirmed = true;
    cn_mock_set_bus(&E.mock, 0, 13600);                  /* quiet OBD segment, DC/DC running */
    uint32_t clears = E.mock.ev_count[CN_EV_UV_CLEAR];
    tenv_reboot(&E, &bi);
    tenv_run(&E, 600);
    CN_ASSERT(!E.fsm.uv_guard);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_UV_CLEAR], clears + 1u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

/* MED-4: the same wake without the HAL confirmation, or with the voltage below the clear level, keeps the guard */
static void med4_unconfirmed_or_low_voltage_keeps_the_guard(void)
{
    fresh();
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_TIMER;
    bi.uv_guard_latched = true;
    bi.hv_wake_confirmed = false;
    cn_mock_set_bus(&E.mock, 0, 13600);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 600);
    CN_ASSERT(E.fsm.uv_guard);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(!E.mock.last_sleep_timer_wake);

    bi.hv_wake_confirmed = true;                         /* HAL claims it, but the core's own reading is 12.3 V */
    cn_mock_set_bus(&E.mock, 0, 12300);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 600);
    CN_ASSERT(E.fsm.uv_guard);
    CN_ASSERT(E.fsm.state != CN_ST_LISTEN_ONLY_ASLEEP);
}

/* A confirmed high-voltage wake without a guard stays up (the car is awake: DC/DC running) instead of bouncing back
 * to sleep after 250 ms, which would give a full boot every poll period. The T5 quiet timers still apply. */
static void med4_confirmed_wake_does_not_bounce_back_to_sleep(void)
{
    fresh();
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_TIMER;
    bi.hv_wake_confirmed = true;
    cn_mock_set_bus(&E.mock, 0, 13600);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 2000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

/* LOW-7 (mutation survivor): an implausible ADC reading at BOOT must not latch the undervoltage guard. A broken ADC is
 * not an undervoltage: the adapter sleeps (CAN wake only) but nothing is persisted as "battery low". */
static void low7_adc_fault_at_boot_does_not_latch_the_guard(void)
{
    fresh();
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_POWERON;
    uint32_t latches = E.mock.ev_count[CN_EV_UV_LATCH];
    cn_mock_set_bus(&E.mock, 0, 3000);                   /* below 6 V: implausible */
    tenv_reboot(&E, &bi);
    tenv_run(&E, 800);
    CN_ASSERT(!E.fsm.uv_guard);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_UV_LATCH], latches);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

const cn_test_case_t cn_suite_med[] = {
    { "low7_adc_fault_at_boot_does_not_latch_the_guard", low7_adc_fault_at_boot_does_not_latch_the_guard },
    { "med1_disconnect_then_reconnect_in_one_tick_resets_profile", med1_disconnect_then_reconnect_in_one_tick_resets_profile },
    { "med1_connect_then_disconnect_ends_disconnected", med1_connect_then_disconnect_ends_disconnected },
    { "med1_sticky_bit_is_consumed_once", med1_sticky_bit_is_consumed_once },
    { "med4_confirmed_high_voltage_timer_wake_clears_the_guard", med4_confirmed_high_voltage_timer_wake_clears_the_guard },
    { "med4_unconfirmed_or_low_voltage_keeps_the_guard", med4_unconfirmed_or_low_voltage_keeps_the_guard },
    { "med4_confirmed_wake_does_not_bounce_back_to_sleep", med4_confirmed_wake_does_not_bounce_back_to_sleep },
};
const size_t cn_suite_med_n = sizeof cn_suite_med / sizeof cn_suite_med[0];
