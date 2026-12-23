/* SPDX-License-Identifier: Apache-2.0
 * MED-C (round-3 review): a confirmed voltage wake on a silent bus (surface charge, 12 V maintainer) must not keep the
 * adapter awake 10 min out of every 10 s. Two layers are tested:
 *   - the pure back-off state machine (cn_wake_backoff.h): quiet/active sequences, voltage step, phone, cap
 *   - the core's quiet-wake rule: listen CN_QUIET_WAKE_LISTEN_MS, then sleep, and report the awake summary to the HAL
 * The core tests fail on the code as reviewed (it stayed up for the 10 min T5 timer and had no summary hook). */
#include <string.h>

#include "cn_test.h"
#include "cn_wake_backoff.h"
#include "tenv.h"

#define BASE 10u
#define MAXP 600u

static cn_wbo_cfg_t cfg(void)
{
    return cn_wbo_cfg_make(BASE, MAXP, 3, 400);
}

static void wbo_quiet_wakes_double_the_period_after_n_up_to_the_cap(void)
{
    cn_wbo_cfg_t c = cfg();
    cn_wbo_t s;
    cn_wbo_init(&s);
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), 10);
    static const uint32_t expect[] = { 10, 10, 20, 40, 80, 160, 320, 600, 600, 600 };   /* period after wake 1..10 */
    for (unsigned i = 0; i < sizeof expect / sizeof expect[0]; i++) {
        cn_wbo_on_wake_end(&s, true, 0, false);
        CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), expect[i]);
    }
}

static void wbo_activity_resets_the_back_off(void)
{
    cn_wbo_cfg_t c = cfg();
    cn_wbo_t s;
    cn_wbo_init(&s);
    for (int i = 0; i < 6; i++) {
        cn_wbo_on_wake_end(&s, true, 0, false);
    }
    CN_ASSERT(cn_wbo_period_s(&c, &s) > BASE);
    cn_wbo_on_wake_end(&s, true, 1, false);                  /* one single foreign frame */
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), BASE);
    CN_ASSERT_EQ(s.quiet_wakes, 0);
    for (int i = 0; i < 5; i++) {
        cn_wbo_on_wake_end(&s, true, 0, false);
    }
    CN_ASSERT(cn_wbo_period_s(&c, &s) > BASE);
    cn_wbo_on_wake_end(&s, true, 0, true);                   /* the bonded phone connected during the wake */
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), BASE);
}

static void wbo_non_voltage_wakes_reset_it(void)
{
    cn_wbo_cfg_t c = cfg();
    cn_wbo_t s;
    cn_wbo_init(&s);
    for (int i = 0; i < 6; i++) {
        cn_wbo_on_wake_end(&s, true, 0, false);
    }
    cn_wbo_on_wake_end(&s, false, 0, false);                 /* power-on / CAN wake / unconfirmed timer wake */
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), BASE);
}

static void wbo_voltage_step_resets_the_back_off(void)
{
    cn_wbo_cfg_t c = cfg();
    cn_wbo_t s;
    cn_wbo_init(&s);
    CN_ASSERT(!cn_wbo_on_voltage(&c, &s, 13200));            /* first sample: reference only */
    for (int i = 0; i < 7; i++) {
        cn_wbo_on_wake_end(&s, true, 0, false);
    }
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), 320);
    CN_ASSERT(!cn_wbo_on_voltage(&c, &s, 13190));            /* decaying surface charge: small drift */
    CN_ASSERT(!cn_wbo_on_voltage(&c, &s, 13590));            /* exactly 400 mV above: not a step (strictly more) */
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), 320);
    CN_ASSERT(cn_wbo_on_voltage(&c, &s, 13991));             /* 401 mV: the DC/DC switched on */
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), BASE);
    for (int i = 0; i < 7; i++) {
        cn_wbo_on_wake_end(&s, true, 0, false);
    }
    CN_ASSERT(cn_wbo_on_voltage(&c, &s, 13500));             /* a step DOWN counts as well (charger removed) */
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), BASE);
}

static void wbo_cap_and_degenerate_configs(void)
{
    cn_wbo_cfg_t c = cn_wbo_cfg_make(10, 5, 0, 400);         /* max below base -> base; n_quiet 0 -> 1 */
    cn_wbo_t s;
    cn_wbo_init(&s);
    for (int i = 0; i < 20; i++) {
        cn_wbo_on_wake_end(&s, true, 0, false);
    }
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), 10);
    c = cn_wbo_cfg_make(10, 600, 1, 400);                    /* the counter saturates, the period stays at the cap */
    for (int i = 0; i < 400; i++) {
        cn_wbo_on_wake_end(&s, true, 0, false);
    }
    CN_ASSERT_EQ(s.quiet_wakes, 255);
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), 600);
    c = cn_wbo_cfg_make(500, 600, 1, 400);                   /* doubling never overshoots the cap */
    cn_wbo_init(&s);
    cn_wbo_on_wake_end(&s, true, 0, false);
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), 600);
}

/* ---- the core ---- */

static tenv_t E;

static void timer_wake(uint16_t fps, uint16_t mv)
{
    tenv_init(&E, NULL);
    E.poll_on = false;
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_TIMER;
    bi.hv_wake_confirmed = true;
    cn_mock_set_bus(&E.mock, fps, mv);
    tenv_reboot(&E, &bi);
}

static void quiet_confirmed_wake_listens_60_s_then_sleeps(void)
{
    timer_wake(0, 13600);
    tenv_run(&E, CN_QUIET_WAKE_LISTEN_MS - 2000u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);     /* still listening */
    CN_ASSERT_EQ(E.mock.sleep_calls, 0);
    tenv_run(&E, 4000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(E.mock.sleep_calls >= 1u);                     /* the host mock returns, so the core retries: the summary still came once */
    CN_ASSERT(E.mock.last_sleep_timer_wake);                 /* keeps the voltage poll */
    CN_ASSERT_EQ(E.mock.summary_calls, 1);
    CN_ASSERT(E.mock.last_summary.timer_wake_boot);
    CN_ASSERT(E.mock.last_summary.hv_confirmed);
    CN_ASSERT_EQ(E.mock.last_summary.foreign_frames, 0);
    CN_ASSERT(!E.mock.last_summary.phone_bonded);
    CN_ASSERT(E.mock.last_summary.awake_ms >= CN_QUIET_WAKE_LISTEN_MS && E.mock.last_summary.awake_ms < 62000u);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

static void a_wake_with_bus_activity_keeps_the_normal_quiet_timers(void)
{
    timer_wake(400, 13600);                                  /* the car is really awake */
    tenv_run(&E, CN_QUIET_WAKE_LISTEN_MS + 5000u);
    CN_ASSERT(E.fsm.state != CN_ST_ADAPTER_SLEEP);
    CN_ASSERT_EQ(E.mock.sleep_calls, 0);
    CN_ASSERT(E.fsm.wake_frames > 0u);
    cn_mock_set_bus(&E.mock, 0, 13600);                      /* then the bus goes quiet: T5 after the 10 min timer */
    tenv_run(&E, CN_QUIET_SLEEP_NO_BLE_MS - 20000u);
    CN_ASSERT(E.fsm.state != CN_ST_ADAPTER_SLEEP);
    tenv_run(&E, 30000u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(E.mock.last_summary.foreign_frames > 0u);
}

static void a_bonded_phone_makes_the_wake_a_full_one(void)
{
    timer_wake(0, 13600);
    tenv_run(&E, 30000u);
    cn_fsm_post_ble(&E.fsm, true, true);                     /* the owner's phone connects and is secure */
    tenv_run(&E, 40000u);                                    /* 70 s awake: the short window no longer applies */
    CN_ASSERT(E.fsm.state != CN_ST_ADAPTER_SLEEP);
    cn_fsm_post_ble(&E.fsm, false, false);
    tenv_run(&E, CN_QUIET_SLEEP_NO_BLE_MS + 5000u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(E.mock.last_summary.phone_bonded);
}

static void an_unconfirmed_or_power_on_wake_does_not_use_the_short_window(void)
{
    tenv_init(&E, NULL);
    E.poll_on = false;
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_POWERON;
    bi.hv_wake_confirmed = false;
    cn_mock_set_bus(&E.mock, 0, 13600);
    tenv_reboot(&E, &bi);
    tenv_run(&E, CN_QUIET_WAKE_LISTEN_MS + 5000u);           /* the owner just plugged it in: stays up (pairing window) */
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT_EQ(E.mock.sleep_calls, 0);
}

/* OTA second review M2: while an OTA session holds the core awake, quiet and requested sleep are deferred (so a PAUSED
 * session survives a link drop after 10 min of quiet uptime), the undervoltage sleep is not; release = normal again */
static void hold_awake_defers_quiet_and_requested_sleep_not_undervoltage(void)
{
    tenv_init(&E, NULL);
    E.poll_on = false;
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_POWERON;
    cn_mock_set_bus(&E.mock, 0, 12400);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 2000u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    cn_fsm_set_hold_awake(&E.fsm, true);
    tenv_run(&E, CN_QUIET_SLEEP_NO_BLE_MS + 60000u);         /* 11 min of quiet, no phone */
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT_EQ(E.mock.sleep_calls, 0);
    CN_ASSERT(cn_fsm_request_sleep(&E.fsm));                 /* a sleep request is kept, not lost */
    tenv_run(&E, 5000u);
    CN_ASSERT_EQ(E.mock.sleep_calls, 0);
    cn_fsm_set_hold_awake(&E.fsm, false);                    /* session over */
    tenv_run(&E, 1000u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    /* undervoltage still sleeps while held */
    tenv_init(&E, NULL);
    E.poll_on = false;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_POWERON;
    cn_mock_set_bus(&E.mock, 0, 12400);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 2000u);
    cn_fsm_set_hold_awake(&E.fsm, true);
    cn_mock_set_bus(&E.mock, 0, 11500);
    tenv_run(&E, CN_UV_HOLD_MS + CN_T_QUIET_MS + 5000u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

/* 2026-12-10i (car test, Wi-Fi switched off after 12 min of uptime): the quiet clock of a silent bus runs from boot, so the end of the web hold used to put the
 * adapter to deep sleep at once (a timer wake, which looked like a restart). cn_fsm_defer_quiet_sleep gives the quiet sleep a full quiet period after the release;
 * a sleep REQUEST and the undervoltage sleep are not delayed. */
static void the_end_of_the_web_hold_does_not_sleep_the_adapter_at_once(void)
{
    cn_boot_info_t bi;
    for (unsigned variant = 0; variant < 2u; variant++) {
        tenv_init(&E, NULL);
        E.poll_on = false;
        tenv_boot_default(&bi);
        bi.wake = CN_WAKE_POWERON;
        cn_mock_set_bus(&E.mock, 0, 14900);
        tenv_reboot(&E, &bi);
        tenv_run(&E, 2000u);
        CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
        cn_fsm_set_hold_awake(&E.fsm, true);
        tenv_run(&E, CN_QUIET_SLEEP_NO_BLE_MS + 60000u);     /* 11 min: the web hold keeps it awake */
        CN_ASSERT_EQ(E.mock.sleep_calls, 0);
        cn_fsm_set_hold_awake(&E.fsm, false);                /* Wi-Fi switched off */
        if (variant == 0u) {
            cn_fsm_defer_quiet_sleep(&E.fsm);                /* what main.c does at the end of the web hold */
            tenv_run(&E, CN_QUIET_SLEEP_NO_BLE_MS - 20000u);
            CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);   /* 10h: asleep within a second */
            CN_ASSERT_EQ(E.mock.sleep_calls, 0);
            tenv_run(&E, 40000u);                            /* the grace is over: the normal quiet sleep */
            CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
        } else {
            cn_fsm_defer_quiet_sleep(&E.fsm);
            CN_ASSERT(cn_fsm_request_sleep(&E.fsm));         /* an explicit request is not delayed */
            tenv_run(&E, 2000u);
            CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
        }
    }
}

/* round 4 (re-check I-d): a sleep request that a hold deferred is dropped when the car wakes (T4); it must not fire at the
 * next LISTEN_ONLY_ASLEEP entry. Sleeping is the safe direction, so this only removes a stale convenience request. */
static void a_deferred_sleep_request_does_not_survive_a_car_wake(void)
{
    tenv_init(&E, NULL);
    E.poll_on = false;
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_POWERON;
    cn_mock_set_bus(&E.mock, 0, 12400);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 2000u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    cn_fsm_set_hold_awake(&E.fsm, true);
    CN_ASSERT(cn_fsm_request_sleep(&E.fsm));
    tenv_run(&E, 3000u);
    CN_ASSERT(E.fsm.sleep_requested);                        /* deferred, latched */
    cn_mock_set_bus(&E.mock, 400, 14200);                    /* the car wakes up */
    tenv_run(&E, 5000u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT(!E.fsm.sleep_requested);                       /* dropped at T4 */
    cn_fsm_set_hold_awake(&E.fsm, false);
    cn_mock_set_bus(&E.mock, 0, 12400);                      /* the car goes quiet again */
    tenv_run(&E, CN_T_QUIET_MS + 5000u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    tenv_run(&E, 3000u);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);     /* the old request would sleep it now */
    CN_ASSERT_EQ(E.mock.sleep_calls, 0);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

static void core_plus_backoff_sequence_reaches_the_cap_and_resets_on_activity(void)
{
    cn_wbo_cfg_t c = cfg();
    cn_wbo_t s;
    cn_wbo_init(&s);
    uint32_t periods[10];
    for (int w = 0; w < 10; w++) {
        timer_wake(0, 13600);
        tenv_run(&E, 62000u);
        CN_ASSERT_EQ(E.mock.summary_calls, 1);
        cn_wbo_on_wake_end(&s, E.mock.last_summary.timer_wake_boot && E.mock.last_summary.hv_confirmed,
                           E.mock.last_summary.foreign_frames, E.mock.last_summary.phone_bonded);
        periods[w] = cn_wbo_period_s(&c, &s);
    }
    CN_ASSERT_EQ(periods[0], 10);
    CN_ASSERT_EQ(periods[2], 20);
    CN_ASSERT_EQ(periods[7], 600);
    CN_ASSERT_EQ(periods[9], 600);
    timer_wake(300, 14000);                                  /* the car wakes up: activity */
    tenv_run(&E, 5000);
    cn_mock_set_bus(&E.mock, 0, 13600);
    tenv_run(&E, CN_QUIET_SLEEP_NO_BLE_MS + 10000u);
    CN_ASSERT_EQ(E.mock.summary_calls, 1);
    cn_wbo_on_wake_end(&s, true, E.mock.last_summary.foreign_frames, E.mock.last_summary.phone_bonded);
    CN_ASSERT_EQ(cn_wbo_period_s(&c, &s), BASE);
}

const cn_test_case_t cn_suite_backoff[] = {
    { "wbo_quiet_wakes_double_the_period_after_n_up_to_the_cap", wbo_quiet_wakes_double_the_period_after_n_up_to_the_cap },
    { "wbo_activity_resets_the_back_off", wbo_activity_resets_the_back_off },
    { "wbo_non_voltage_wakes_reset_it", wbo_non_voltage_wakes_reset_it },
    { "wbo_voltage_step_resets_the_back_off", wbo_voltage_step_resets_the_back_off },
    { "wbo_cap_and_degenerate_configs", wbo_cap_and_degenerate_configs },
    { "quiet_confirmed_wake_listens_60_s_then_sleeps", quiet_confirmed_wake_listens_60_s_then_sleeps },
    { "a_wake_with_bus_activity_keeps_the_normal_quiet_timers", a_wake_with_bus_activity_keeps_the_normal_quiet_timers },
    { "a_bonded_phone_makes_the_wake_a_full_one", a_bonded_phone_makes_the_wake_a_full_one },
    { "an_unconfirmed_or_power_on_wake_does_not_use_the_short_window", an_unconfirmed_or_power_on_wake_does_not_use_the_short_window },
    { "core_plus_backoff_sequence_reaches_the_cap_and_resets_on_activity", core_plus_backoff_sequence_reaches_the_cap_and_resets_on_activity },
    { "hold_awake_defers_quiet_and_requested_sleep_not_undervoltage", hold_awake_defers_quiet_and_requested_sleep_not_undervoltage },
    { "the_end_of_the_web_hold_does_not_sleep_the_adapter_at_once", the_end_of_the_web_hold_does_not_sleep_the_adapter_at_once },
    { "a_deferred_sleep_request_does_not_survive_a_car_wake", a_deferred_sleep_request_does_not_survive_a_car_wake },
};
const size_t cn_suite_backoff_n = sizeof cn_suite_backoff / sizeof cn_suite_backoff[0];
