/* SPDX-License-Identifier: Apache-2.0 - state machine: one test per transition row, illegal
 * transitions, preconditions, error handling */
#include <string.h>

#include "cn_test.h"
#include "tenv.h"

static tenv_t E;

static void fresh(void)
{
    tenv_init(&E, NULL);
}

static void fresh_bi(const cn_boot_info_t *bi)
{
    tenv_init(&E, bi);
}

static void to_asleep(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 300);
}

static void fsm_t01_boot_to_listen_only_asleep(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 0, 12500);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_BOOT);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);               /* stopped, then listen-only, never normal */
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_BLE], 1);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

static void fsm_t02_boot_to_fault(void)
{
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.init_ok = false;
    fresh_bi(&bi);
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT(E.fsm.gate.locked);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_BITRATE);

    tenv_boot_default(&bi);
    bi.reset = CN_RST_WATCHDOG;
    bi.wdt_resets_1h = 3;
    fresh_bi(&bi);
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_WATCHDOG);

    bi.wdt_resets_1h = 2;                                         /* two resets: not yet */
    fresh_bi(&bi);
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_WATCHDOG);              /* reset reason is reported */

    tenv_boot_default(&bi);
    bi.reset = CN_RST_BROWNOUT;
    fresh_bi(&bi);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_BROWNOUT);

    tenv_boot_default(&bi);
    bi.fault_latched_nvs = true;
    fresh_bi(&bi);
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);

    tenv_boot_default(&bi);                                       /* controller refuses listen-only */
    fresh();
    E.mock.fail_set_mode = true;
    tenv_reboot(&E, &bi);
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
}

static void fsm_t03_boot_to_adapter_sleep(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 0, 11900);
    tenv_run(&E, 500);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT_EQ(E.mock.sleep_calls, 1);
    CN_ASSERT(!E.mock.last_sleep_timer_wake);                     /* CAN wake only */
    CN_ASSERT(E.fsm.uv_guard);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_UV_LATCH], 1);
    CN_ASSERT_EQ(E.mock.tx_count, 0);

    fresh();                                                      /* low voltage but the bus is busy: wait */
    cn_mock_set_bus(&E.mock, 400, 11900);
    tenv_run(&E, 5000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_BOOT);
    CN_ASSERT_EQ(E.mock.sleep_calls, 0);
}

static void fsm_t04_asleep_to_passive(void)
{
    to_asleep();
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    cn_mock_set_bus(&E.mock, 400, 12500);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_CAR_AWAKE_PASSIVE, 1500));
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    /* below R_WAKE (9 frames in 500 ms = 18 fps) the car is not woken */
    to_asleep();
    cn_mock_set_bus(&E.mock, 16, 12500);
    tenv_run(&E, 20000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
}

static void fsm_t05_asleep_to_adapter_sleep(void)
{
    to_asleep();                                                  /* quiet 10 min, no BLE link */
    tenv_run(&E, 580000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    tenv_run(&E, 25000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(E.mock.last_sleep_timer_wake);                      /* 4 h V12 check allowed */

    to_asleep();                                                  /* with BLE link: 30 min */
    cn_fsm_set_ble(&E.fsm, true, true);
    tenv_run(&E, 1700000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    tenv_run(&E, 110000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);

    to_asleep();                                                  /* REQUEST_ADAPTER_SLEEP */
    CN_ASSERT(cn_fsm_request_sleep(&E.fsm));
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT_EQ(E.mock.sleep_calls, 1);

    to_asleep();                                                  /* undervoltage: see inv13 for the ramp */
    cn_mock_set_bus(&E.mock, 0, 11900);
    tenv_run(&E, 59000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    tenv_run(&E, 3000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(!E.mock.last_sleep_timer_wake);
}

static void run_never_polling(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 100u) {
        tenv_step(&E);
        CN_ASSERT(E.fsm.state != CN_ST_ACTIVE_POLLING && E.fsm.state != CN_ST_CHARGING_POLLING);
    }
}

static void fsm_t06_passive_to_active(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ACTIVE_POLLING);
    CN_ASSERT(E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_NORMAL);
    CN_ASSERT(cn_car_awake_qualified(&E.fsm.aw));
    CN_ASSERT_EQ(tenv_violations(&E), 0);

    fresh();                                                      /* no app */
    cn_mock_set_bus(&E.mock, 400, 14200);
    run_never_polling(70000);

    fresh();                                                      /* connected, not bonded/encrypted */
    cn_mock_set_bus(&E.mock, 400, 14200);
    cn_fsm_set_ble(&E.fsm, true, false);
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    run_never_polling(70000);

    fresh();                                                      /* profile OFF */
    cn_mock_set_bus(&E.mock, 400, 14200);
    cn_fsm_set_ble(&E.fsm, true, true);
    run_never_polling(70000);

    {                                                             /* 2026-12-04: the 12 V level is no start criterion: 13.0 V and 12.0 V poll ... */
        static const uint16_t lvl[2] = { 13000, 12000 };
        for (int k = 0; k < 2; k++) {
            fresh();
            cn_mock_set_bus(&E.mock, 400, lvl[k]);
            CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
            CN_ASSERT_EQ(tenv_violations(&E), 0);
        }
    }
    fresh();                                                      /* ... but below V_CRANK (11.5 V) nothing ever starts */
    cn_mock_set_bus(&E.mock, 400, 11000);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    run_never_polling(70000);

    fresh();                                                      /* backoff active, then it ends */
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_run(&E, 200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    for (int i = 0; i < 5; i++) {
        cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    }
    CN_ASSERT(cn_fsm_backoff_active(&E.fsm, E.now));
    run_never_polling(55000);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 30000));
    CN_ASSERT_EQ(E.mock.tx_count, 0);

    fresh();                                                      /* controller cannot enter normal mode */
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_CAR_AWAKE_PASSIVE, 3000));
    E.mock.fail_set_mode = true;
    tenv_run(&E, 60000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

static void fsm_t07_passive_to_charging(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_CHARGING));
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CHARGING_POLLING);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_NORMAL);

    fresh();                                                      /* DASHBOARD but charge state known passively */
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    cn_fsm_report_charge_state(&E.fsm, 2);                        /* AC */
    for (uint32_t t = 0; t < 90000u && E.fsm.state != CN_ST_CHARGING_POLLING; t += 100u) {
        tenv_step(&E);
        tenv_connect(&E, CN_PROFILE_DASHBOARD);
        cn_fsm_report_charge_state(&E.fsm, 2);
    }
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CHARGING_POLLING);
}

static void fsm_t08_passive_to_asleep(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_CAR_AWAKE_PASSIVE, 3000));
    tenv_run(&E, 5000);
    cn_mock_set_bus(&E.mock, 0, 14200);
    tenv_run(&E, 1500);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CAR_AWAKE_PASSIVE);           /* quiet < T_QUIET */
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_LISTEN_ONLY_ASLEEP, 1500));
    cn_status_t st;
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.car_state, 1);
}

static void fsm_t09_polling_to_passive_gate_first(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 3000);
    cn_fsm_set_ble(&E.fsm, false, false);
    CN_ASSERT(tenv_run_until_not_polling(&E, 2000));
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT_EQ(E.v_close_order, 0);                             /* gate closed before the mode switch */
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_APP);
    CN_ASSERT_EQ(E.fsm.gate.stats.denied_hard, 0);
    /* qualification is continuous: reconnect while the car stays awake -> immediate T6 */
    CN_ASSERT(cn_car_awake_qualified(&E.fsm.aw));
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    tenv_run(&E, 300);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ACTIVE_POLLING);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void fsm_t10_active_to_charging(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    cn_fsm_report_charge_state(&E.fsm, 2);
    tenv_run(&E, 300);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ACTIVE_POLLING);              /* one read is not enough */
    cn_fsm_report_charge_state(&E.fsm, 3);                        /* DC counts as well */
    tenv_run(&E, 300);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CHARGING_POLLING);
    CN_ASSERT(E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_NORMAL);
}

static void fsm_t11_charging_to_active(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_CHARGING));
    cn_fsm_report_charge_state(&E.fsm, 0);
    cn_fsm_report_charge_state(&E.fsm, 0);
    cn_fsm_report_drive_state(&E.fsm, 1);                         /* accessory: not ready */
    tenv_run(&E, 500);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CHARGING_POLLING);
    cn_fsm_report_drive_state(&E.fsm, 2);                         /* ready */
    tenv_run(&E, 300);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ACTIVE_POLLING);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void fsm_t12_polling_to_fault(void)
{
    for (int variant = 0; variant < 2; variant++) {
        fresh();
        CN_ASSERT(tenv_to_polling(&E, variant == 0 ? CN_PROFILE_DASHBOARD : CN_PROFILE_CHARGING));
        CN_ASSERT_EQ(E.fsm.state, variant == 0 ? CN_ST_ACTIVE_POLLING : CN_ST_CHARGING_POLLING);
        E.mock.inj_bus_off = true;
        tenv_run(&E, 100);
        CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
        CN_ASSERT(E.fsm.gate.locked);
        CN_ASSERT(!E.fsm.gate.open);
        CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
        CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_BUS_OFF);
        CN_ASSERT_EQ(E.mock.ev_count[CN_EV_FAULT], 1);
    }
}

static void fsm_t13_fault_to_adapter_sleep(void)
{
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.init_ok = false;
    fresh_bi(&bi);
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 590000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    tenv_run(&E, 15000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_SLEEP], 1);                /* entered once (host mock returns: retries are H2) */
}

static void fsm_t14_fault_to_asleep_by_clear_fault(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    E.mock.inj_error_passive = true;
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_ERROR_PASSIVE);
    CN_ASSERT(!cn_fsm_clear_fault(&E.fsm, false));                /* not from the bonded app */
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(!cn_fsm_clear_fault(&E.fsm, true));                 /* car still awake */
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 2500);
    cn_fsm_set_ble(&E.fsm, true, false);
    CN_ASSERT(!cn_fsm_clear_fault(&E.fsm, true));                 /* link not bonded/encrypted */
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(cn_fsm_clear_fault(&E.fsm, true));
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT_EQ(E.fsm.last_error, 0);
    CN_ASSERT(!E.fsm.gate.locked);
    CN_ASSERT(!E.fsm.fault_latched);
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&E.fsm.aw), 0);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_NVS_FAULT_CLEAR], 1);
    CN_ASSERT(!cn_fsm_clear_fault(&E.fsm, true));                 /* only valid in FAULT */

    /* three faults in 24 h: latched, CLEAR_FAULT refused */
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.faults_24h = 2;
    fresh_bi(&bi);
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    E.mock.inj_rx_error = true;
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_NVS_FAULT_LATCH], 1);
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 2500);
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(!cn_fsm_clear_fault(&E.fsm, true));
}

static void fsm_t15_adapter_sleep_to_boot(void)
{
    cn_boot_info_t bi;
    to_asleep();
    CN_ASSERT(cn_fsm_request_sleep(&E.fsm));
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    tenv_run(&E, 5000);                                           /* a sleeping adapter does nothing */
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_CAN;
    tenv_reboot(&E, &bi);                                         /* always a full reset */
    CN_ASSERT_EQ(E.fsm.state, CN_ST_BOOT);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&E.fsm.aw), 0);
    cn_mock_set_bus(&E.mock, 400, 13500);
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
}

typedef struct { cn_state_t from, to; } pair_t;

static void fsm_transition_table_is_exactly_the_spec(void)
{
    static const pair_t spec[] = {
        { CN_ST_BOOT, CN_ST_LISTEN_ONLY_ASLEEP }, { CN_ST_BOOT, CN_ST_FAULT }, { CN_ST_BOOT, CN_ST_ADAPTER_SLEEP },
        { CN_ST_LISTEN_ONLY_ASLEEP, CN_ST_CAR_AWAKE_PASSIVE }, { CN_ST_LISTEN_ONLY_ASLEEP, CN_ST_ADAPTER_SLEEP },
        { CN_ST_CAR_AWAKE_PASSIVE, CN_ST_ACTIVE_POLLING }, { CN_ST_CAR_AWAKE_PASSIVE, CN_ST_CHARGING_POLLING },
        { CN_ST_CAR_AWAKE_PASSIVE, CN_ST_LISTEN_ONLY_ASLEEP },
        { CN_ST_ACTIVE_POLLING, CN_ST_CAR_AWAKE_PASSIVE }, { CN_ST_CHARGING_POLLING, CN_ST_CAR_AWAKE_PASSIVE },
        { CN_ST_ACTIVE_POLLING, CN_ST_CHARGING_POLLING }, { CN_ST_CHARGING_POLLING, CN_ST_ACTIVE_POLLING },
        { CN_ST_ACTIVE_POLLING, CN_ST_FAULT }, { CN_ST_CHARGING_POLLING, CN_ST_FAULT },
        { CN_ST_FAULT, CN_ST_ADAPTER_SLEEP }, { CN_ST_FAULT, CN_ST_LISTEN_ONLY_ASLEEP },
        { CN_ST_ADAPTER_SLEEP, CN_ST_BOOT },
    };
    CN_ASSERT_EQ(sizeof spec / sizeof spec[0], CN_N_TRANSITIONS);
    for (int from = 0; from < (int)CN_ST_COUNT; from++) {
        for (int to = 0; to < (int)CN_ST_COUNT; to++) {
            bool in_spec = false;
            for (size_t i = 0; i < sizeof spec / sizeof spec[0]; i++) {
                if ((int)spec[i].from == from && (int)spec[i].to == to) {
                    in_spec = true;
                }
            }
            CN_ASSERT_EQ(cn_fsm_transition_allowed((cn_state_t)from, (cn_state_t)to), in_spec);
        }
    }
    for (size_t i = 0; i < CN_N_TRANSITIONS; i++) {
        CN_ASSERT(cn_fsm_transitions[i].id >= 1 && cn_fsm_transitions[i].id <= 15);
    }
}

static void fsm_illegal_inputs_are_rejected(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_run(&E, 5000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT(!cn_fsm_request_sleep(&E.fsm));                     /* car awake: no sleep request */
    CN_ASSERT(!cn_fsm_clear_fault(&E.fsm, true));                 /* not in FAULT */
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD)); /* no bonded link */
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, 4));
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, 255));
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_DRIVING));
    cn_fsm_set_ble(&E.fsm, false, false);
    CN_ASSERT_EQ(E.fsm.profile, CN_PROFILE_OFF);                  /* disconnect resets the profile */
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.illegal_transitions, 0);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

static void fsm_status_fields(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DRIVING));
    cn_fsm_report_drive_state(&E.fsm, 2);
    tenv_run(&E, 200);
    cn_status_t st;
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.adapter_state, CN_ST_ACTIVE_POLLING);
    CN_ASSERT_EQ(st.can_link, 3);
    CN_ASSERT_EQ(st.car_state, 3);
    CN_ASSERT_EQ(st.poll_profile, CN_PROFILE_DRIVING);
    CN_ASSERT(st.v12_mv >= 14200 && st.v12_mv <= 14201);        /* mock ADC jitters by 1 mV (M2 stuck detection) */
    CN_ASSERT(st.qualify_s >= 30u);
    CN_ASSERT((st.flags & CN_FLAG_GATE_OPEN) != 0u);
    CN_ASSERT((st.flags & CN_FLAG_QUALIFIED) != 0u);
    CN_ASSERT((st.flags & CN_FLAG_MOCK) != 0u);
    CN_ASSERT((st.flags & CN_FLAG_FAULT) == 0u);
    CN_ASSERT(st.uptime_s > 30u);
}

static void fsm_nrc_and_timeout_policy(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_run(&E, 200);
    uint32_t now = E.now;
    /* NRC 0x78: nothing happens */
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x78);
    CN_ASSERT(cn_fsm_did_allowed(&E.fsm, 0, now));
    /* busy / conditionsNotCorrect: 2x, 4x, 8x the interval (DID 0 interval 1000 ms) */
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x21);
    CN_ASSERT(!cn_fsm_did_allowed(&E.fsm, 0, now + 1999));
    CN_ASSERT(cn_fsm_did_allowed(&E.fsm, 0, now + 2000));
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x22);
    CN_ASSERT(!cn_fsm_did_allowed(&E.fsm, 0, now + 3999));
    CN_ASSERT(cn_fsm_did_allowed(&E.fsm, 0, now + 4000));
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x22);
    CN_ASSERT(!cn_fsm_did_allowed(&E.fsm, 0, now + 7999));
    CN_ASSERT(cn_fsm_did_allowed(&E.fsm, 0, now + 8000));
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_NRC_BACKOFF);
    /* the 5 minute cap: DID 4 has interval 10 s -> 20 s, 40 s, 80 s; never above 300 s */
    for (int i = 0; i < 6; i++) {
        cn_fsm_report_uds(&E.fsm, 0, 4, CN_UDS_RES_NRC, 0x21);
    }
    CN_ASSERT(!cn_fsm_did_allowed(&E.fsm, 4, now + 79999));
    CN_ASSERT(cn_fsm_did_allowed(&E.fsm, 4, now + 80000));
    /* hard NRCs: unsupported for the rest of the wake cycle */
    uint8_t hard[] = { 0x31, 0x11, 0x12, 0x7F, 0x33, 0x10 };
    for (size_t i = 0; i < sizeof hard; i++) {
        fresh();
        cn_fsm_report_uds(&E.fsm, 0, 1, CN_UDS_RES_NRC, hard[i]);
        CN_ASSERT(!cn_fsm_did_allowed(&E.fsm, 1, E.now + 100000000u));
        CN_ASSERT(cn_fsm_did_allowed(&E.fsm, 2, E.now));
    }
    /* success clears the busy ladder */
    fresh();
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x21);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x21);
    CN_ASSERT(cn_fsm_did_allowed(&E.fsm, 0, E.now + 2000));
}

static void fsm_timeout_policy_ecu_skip_and_global_backoff(void)
{
    fresh();
    uint32_t now = E.now;
    for (int i = 0; i < 2; i++) {
        cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    }
    CN_ASSERT(cn_fsm_ecu_allowed(&E.fsm, 0, now));
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);      /* 3 in a row: ECU skipped 5 min */
    CN_ASSERT(!cn_fsm_ecu_allowed(&E.fsm, 0, now + 299999));
    CN_ASSERT(cn_fsm_ecu_allowed(&E.fsm, 0, now + 300000));
    CN_ASSERT(!cn_fsm_did_allowed(&E.fsm, 3, now + 1000));       /* all DIDs of that ECU */
    CN_ASSERT(!cn_fsm_backoff_active(&E.fsm, now));
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_ISOTP_ERR, 0);    /* ISO-TP errors count as timeouts */
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);      /* 5th overall: global backoff 60 s */
    CN_ASSERT(cn_fsm_backoff_active(&E.fsm, now + 59999));
    CN_ASSERT(!cn_fsm_backoff_active(&E.fsm, now + 60000));
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_UDS_TIMEOUT);
    /* an answer in between resets the global count */
    fresh();
    for (int i = 0; i < 4; i++) {
        cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    }
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    CN_ASSERT(!cn_fsm_backoff_active(&E.fsm, E.now));
}

static void fsm_isotp_inconsistency_latches_fault(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    cn_fsm_report_isotp_inconsistency(&E.fsm);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT(E.fsm.gate.locked);
    fresh();
    cn_fsm_report_isotp_inconsistency(&E.fsm);                    /* not polling: nothing to do */
    CN_ASSERT_EQ(E.fsm.state, CN_ST_BOOT);
}

/* ---- WP2: silent-bus mode, whole FSM with the mock HAL, a bus with NO foreign frame at all ---- */

static void fsm_silent_bus_default_never_polls_on_a_silent_bus(void)
{
    fresh();                                                      /* the original rules: V12 alone is not enough */
    CN_ASSERT(!E.fsm.silent_bus);
    cn_mock_set_bus(&E.mock, 0, 14200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    run_never_polling(120000);
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void fsm_silent_bus_continuous_profile_polls_on_the_request_alone_and_ignores_v12(void)
{
    /* 2026-12-04: on a silent bus the request alone (profile != OFF + bonded app, continuous profile = batch mode off) starts and keeps polling.
     * 2026-12-14 (10r): 14.7 / 14.2 V make no difference; a sag that stays above the lock gate's block level (13.9 V, less than 1 V down) is no stop; the 13.2 V / 12.0 V
     * levels now BLOCK (test_lock.c) */
    static const uint16_t lvl[2] = { 14700, 14200 };
    for (int k = 0; k < 2; k++) {
        fresh();
        cn_fsm_set_silent_bus(&E.fsm, true);
        E.poll_on = true;                                         /* the test poller sends its reads once the gate is open */
        cn_mock_set_bus(&E.mock, 0, lvl[k]);                      /* the bus carries nothing but our own traffic */
        tenv_connect(&E, CN_PROFILE_DASHBOARD);
        CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 120000));
        CN_ASSERT(E.fsm.gate.open);
        CN_ASSERT_EQ(E.mock.mode, CN_CAN_NORMAL);
        tenv_run(&E, 20000);                                      /* a quiet bus never stops it (no BUS_QUIET stop) */
        CN_ASSERT_EQ(E.fsm.state, CN_ST_ACTIVE_POLLING);
        CN_ASSERT(E.reqs_ok > 3u);
        uint32_t ok = E.reqs_ok;
        cn_mock_set_bus(&E.mock, 0, 13900);                       /* V12 sags a little (above the lock gate's 13.7 V, less than 1 V): no stop of any kind */
        tenv_run(&E, 20000);
        CN_ASSERT_EQ(E.fsm.state, CN_ST_ACTIVE_POLLING);
        CN_ASSERT(E.reqs_ok > ok);
        CN_ASSERT_EQ(E.fsm.stop_count, 0);
        CN_ASSERT_EQ(tenv_violations(&E), 0);
    }
}

static void fsm_silent_bus_batch_stops_below_v_crank_and_clears_the_request(void)
{
    fresh();
    cn_fsm_set_silent_bus(&E.fsm, true);
    cn_fsm_set_batch_mode(&E.fsm, true);
    E.poll_on = true;
    cn_mock_set_bus(&E.mock, 0, 14200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 120000));
    cn_mock_set_bus(&E.mock, 0, 11000);                           /* a real undervoltage: gate first, then listen-only */
    CN_ASSERT(tenv_run_until_not_polling(&E, 5000));
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_V12_LOW);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT_EQ(E.fsm.profile, CN_PROFILE_OFF);                  /* the permit is gone ... */
    uint32_t tx = E.mock.tx_count;
    cn_mock_set_bus(&E.mock, 0, 14200);                           /* ... and a recovered voltage does not give it back */
    run_never_polling(120000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);                       /* the app asks again */
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 120000));
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void fsm_silent_bus_without_a_request_never_polls(void)
{
    fresh();
    cn_fsm_set_silent_bus(&E.fsm, true);
    cn_mock_set_bus(&E.mock, 0, 14200);                           /* a perfect 14.2 V, no app asked (profile OFF) */
    cn_fsm_set_ble(&E.fsm, true, true);
    run_never_polling(120000);
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
    CN_ASSERT(!cn_car_awake_wake_detected(&E.fsm.aw));
    fresh();                                                      /* an app that is not bonded: no permit either */
    cn_fsm_set_silent_bus(&E.fsm, true);
    cn_mock_set_bus(&E.mock, 0, 14200);
    cn_fsm_set_ble(&E.fsm, true, false);
    run_never_polling(120000);
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
}

/* 2026-12-10m: adapter.car follows a real UDS answer (evidence) and nothing else; the poll guards and the gate are untouched, nothing is sent */
static void fsm_car_state_follows_a_recent_uds_answer_and_changes_no_guard(void)
{
    cn_status_t st;
    to_asleep();
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.car_state, 1);                                /* no evidence: asleep */
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);       /* a timeout, an NRC and a late 0x78 are no evidence */
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x31);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_NRC, 0x78);
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.car_state, 1);
    CN_ASSERT(!cn_fsm_uds_awake(&E.fsm, E.fsm.now));
    uint32_t tx = E.mock.tx_count;
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);            /* a valid answer arrived (as it does at the end of a batch) */
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.car_state, 2);                                /* awake, parked, although the bus is silent (bus_fps 0) */
    CN_ASSERT_EQ(st.adapter_state, CN_ST_LISTEN_ONLY_ASLEEP);     /* the state machine did not move */
    CN_ASSERT((st.flags & CN_FLAG_GATE_OPEN) == 0u);
    tenv_run(&E, 30000);
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.car_state, 2);                                /* 30 s later: still evidence */
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.tx_count, tx);                            /* never sent anything to find out */
    tenv_run(&E, 31000);
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.car_state, 1);                                /* > 60 s without an answer: asleep again */
    CN_ASSERT(!cn_fsm_uds_awake(&E.fsm, E.fsm.now));
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    /* the evidence is no permit: a silent-bus car with an answer 1 s ago still never polls without a request */
    fresh();
    cn_fsm_set_silent_bus(&E.fsm, true);
    cn_mock_set_bus(&E.mock, 0, 14200);
    cn_fsm_set_ble(&E.fsm, true, true);
    tenv_run(&E, 1000);
    cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT_EQ(st.car_state, 2);
    run_never_polling(120000);
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
    CN_ASSERT(!cn_car_awake_wake_detected(&E.fsm.aw));
    CN_ASSERT(!cn_car_awake_qualified(&E.fsm.aw));
}

static void fsm_silent_bus_survives_a_fault_clear(void)
{
    fresh();
    cn_fsm_set_silent_bus(&E.fsm, true);
    E.poll_on = true;
    cn_mock_set_bus(&E.mock, 0, 14200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 120000));
    E.mock.inj_error_passive = true;                              /* a controller fault: FAULT, gate locked */
    tenv_run(&E, 100);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    E.mock.inj_error_passive = false;
    /* FAULT does not take the permit back (only do_stop does): while it stands the silent-bus car never counts as quiet, so a
     * clear is refused until the app leaves the screen (profile OFF) */
    CN_ASSERT(!cn_fsm_clear_fault(&E.fsm, true));
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_OFF));
    tenv_run(&E, 4000);
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(cn_fsm_clear_fault(&E.fsm, true));                  /* rebuilds the car-awake detector ... */
    CN_ASSERT(E.fsm.aw.silent_bus);                               /* ... and the silent-bus mode must survive it */
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 120000));   /* and the car polls again on the permit alone */
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

const cn_test_case_t cn_suite_fsm[] = {
    { "fsm_t01_boot_to_listen_only_asleep", fsm_t01_boot_to_listen_only_asleep },
    { "fsm_t02_boot_to_fault", fsm_t02_boot_to_fault },
    { "fsm_t03_boot_to_adapter_sleep", fsm_t03_boot_to_adapter_sleep },
    { "fsm_t04_asleep_to_passive", fsm_t04_asleep_to_passive },
    { "fsm_t05_asleep_to_adapter_sleep", fsm_t05_asleep_to_adapter_sleep },
    { "fsm_t06_passive_to_active", fsm_t06_passive_to_active },
    { "fsm_t07_passive_to_charging", fsm_t07_passive_to_charging },
    { "fsm_t08_passive_to_asleep", fsm_t08_passive_to_asleep },
    { "fsm_t09_polling_to_passive_gate_first", fsm_t09_polling_to_passive_gate_first },
    { "fsm_t10_active_to_charging", fsm_t10_active_to_charging },
    { "fsm_t11_charging_to_active", fsm_t11_charging_to_active },
    { "fsm_t12_polling_to_fault", fsm_t12_polling_to_fault },
    { "fsm_t13_fault_to_adapter_sleep", fsm_t13_fault_to_adapter_sleep },
    { "fsm_t14_fault_to_asleep_by_clear_fault", fsm_t14_fault_to_asleep_by_clear_fault },
    { "fsm_t15_adapter_sleep_to_boot", fsm_t15_adapter_sleep_to_boot },
    { "fsm_transition_table_is_exactly_the_spec", fsm_transition_table_is_exactly_the_spec },
    { "fsm_illegal_inputs_are_rejected", fsm_illegal_inputs_are_rejected },
    { "fsm_status_fields", fsm_status_fields },
    { "fsm_nrc_and_timeout_policy", fsm_nrc_and_timeout_policy },
    { "fsm_timeout_policy_ecu_skip_and_global_backoff", fsm_timeout_policy_ecu_skip_and_global_backoff },
    { "fsm_isotp_inconsistency_latches_fault", fsm_isotp_inconsistency_latches_fault },
    { "fsm_silent_bus_default_never_polls_on_a_silent_bus", fsm_silent_bus_default_never_polls_on_a_silent_bus },
    { "fsm_silent_bus_continuous_profile_polls_on_the_request_alone_and_ignores_v12", fsm_silent_bus_continuous_profile_polls_on_the_request_alone_and_ignores_v12 },
    { "fsm_silent_bus_batch_stops_below_v_crank_and_clears_the_request", fsm_silent_bus_batch_stops_below_v_crank_and_clears_the_request },
    { "fsm_silent_bus_without_a_request_never_polls", fsm_silent_bus_without_a_request_never_polls },
    { "fsm_silent_bus_survives_a_fault_clear", fsm_silent_bus_survives_a_fault_clear },
    { "fsm_car_state_follows_a_recent_uds_answer_and_changes_no_guard", fsm_car_state_follows_a_recent_uds_answer_and_changes_no_guard },
};
const size_t cn_suite_fsm_n = sizeof cn_suite_fsm / sizeof cn_suite_fsm[0];
