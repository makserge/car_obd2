/* SPDX-License-Identifier: Apache-2.0 - invariants INV-1 .. INV-17 (spec 4.9), scenario runs */
#include <string.h>

#ifdef CN_TEST_USE_STDIO
#include <stdio.h>
#endif

#include "cn_test.h"
#include "tenv.h"

static tenv_t E;
static cn_scenario_t g_scn;

static bool polling(void)
{
    return E.fsm.state == CN_ST_ACTIVE_POLLING || E.fsm.state == CN_ST_CHARGING_POLLING;
}

static void fresh(void)
{
    tenv_init(&E, NULL);
    E.poll_on = true;
}

/* 10p: a BLE batch has an app lease (CN_APP_LEASE_MS since the last accepted Control write). These helpers model an app that stays and writes every 2 s
 * (its profile ticker); the tests of the 15 s batch bound need it, a silent app is the subject of the p10_* tests. */
static void run_with_app_writes(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 100u) {
        if (t % 2000u == 0u) {
            cn_fsm_post_app_seen(&E.fsm);
        }
        tenv_step(&E);
    }
}

static bool run_until_not_polling_with_app_writes(uint32_t max_ms)
{
    for (uint32_t t = 0; t < max_ms; t += 100u) {
        if (!polling()) {
            return true;
        }
        if (t % 2000u == 0u) {
            cn_fsm_post_app_seen(&E.fsm);
        }
        tenv_step(&E);
    }
    return !polling();
}

static void boot_fresh(const cn_boot_info_t *bi)
{
    tenv_init(&E, bi);
    E.poll_on = true;
}

static cn_can_frame_t valid_looking_request(void)
{
    cn_can_frame_t f;
    memset(&f, 0xAA, sizeof f);
    f.id = CN_MOCK_ECU0_REQ;
    f.ext = false;
    f.len = 8;
    f.data[0] = 3; f.data[1] = 0x22; f.data[2] = 0xE0; f.data[3] = 0x01;
    return f;
}

/* ---- INV-1 ---- */
static void inv01_no_tx_in_states_0_1_2_5_6(void)
{
    cn_can_frame_t rq = valid_looking_request();
    /* state 0: BOOT with low voltage and a busy bus (waits) */
    fresh();
    cn_mock_set_bus(&E.mock, 400, 11900);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    tenv_run(&E, 20000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_BOOT);
    CN_ASSERT(cn_can_tx_gate_submit(&E.fsm.gate, &rq) != CN_GATE_OK);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    /* state 1 */
    fresh();
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    tenv_run(&E, 60000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT(cn_can_tx_gate_submit(&E.fsm.gate, &rq) != CN_GATE_OK);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    /* state 2: car awake, app connected and bonded but it asked for nothing (profile OFF): the gate may never open */
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    cn_fsm_set_ble(&E.fsm, true, true);
    tenv_run(&E, 120000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT(cn_can_tx_gate_submit(&E.fsm.gate, &rq) != CN_GATE_OK);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    /* state 5 */
    fresh();
    cn_mock_set_bus(&E.mock, 0, 11900);
    tenv_run(&E, 20000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(cn_can_tx_gate_submit(&E.fsm.gate, &rq) != CN_GATE_OK);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    /* state 6 */
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.init_ok = false;
    boot_fresh(&bi);
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    tenv_run(&E, 120000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
    CN_ASSERT(cn_can_tx_gate_submit(&E.fsm.gate, &rq) != CN_GATE_OK);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* ---- INV-1/2/3/4/9 as a property over random event sequences ---- */
static uint32_t rng_state;
static uint32_t rnd(void)
{
    rng_state = rng_state * 1664525u + 1013904223u;
    return rng_state >> 8;
}

static void inv02_property_random_event_sequences(void)
{
    static const uint16_t fps_set[] = { 400, 400, 400, 400, 400, 400, 400, 400, 60, 16, 0 };
    static const uint16_t v_set[] = { 14200, 14200, 14200, 14200, 14200, 14200, 13000, 12400, 11000 };
    uint32_t polling_steps = 0;
    for (uint32_t seed = 1; seed <= 6; seed++) {
        rng_state = seed * 7919u;
        fresh();
        cn_mock_set_bus(&E.mock, 400, 14200);
        uint32_t base_tx = 0;
        uint32_t bad = 0;
        for (int step = 0; step < 12000; step++) {
            uint32_t r = rnd();
            if (r % 300u == 0u) {
                /* two rnd() calls in one argument list: evaluation order is unspecified in C,
                 * gcc and clang swap the values. Sequence the draws explicitly. */
                uint16_t fps = fps_set[rnd() % 11u];
                uint16_t v12 = v_set[rnd() % 9u];
                cn_mock_set_bus(&E.mock, fps, v12);
            }
            if (r % 31u == 1u) {
                tenv_connect(&E, (uint8_t)(1u + rnd() % 3u));
            }
            if (r % 900u == 2u) {
                cn_fsm_set_ble(&E.fsm, false, false);
            }
            if (r % 1500u == 3u) {
                switch (rnd() % 5u) {
                case 0: E.mock.inj_rx_error = true; break;
                case 1: E.mock.inj_error_passive = true; break;
                case 2: E.mock.inj_bus_off = true; break;
                case 3: E.mock.inj_tec = 1; break;
                default: break;
                }
            }
            if (r % 173u == 4u) {
                E.mock.uds = (uint8_t)(rnd() % 4u);
            }
            if (r % 61u == 5u) {
                static const uint8_t cs[] = { 0, 1, 2, 3, 0xFF };
                cn_fsm_report_charge_state(&E.fsm, cs[rnd() % 5u]);
            }
            if (r % 67u == 6u) {
                static const uint8_t ds[] = { 0, 1, 2, 0xFF };
                cn_fsm_report_drive_state(&E.fsm, ds[rnd() % 4u]);
            }
            if (E.fsm.state == CN_ST_FAULT && r % 300u == 7u) {
                cn_fsm_set_ble(&E.fsm, true, true);
                (void)cn_fsm_clear_fault(&E.fsm, true);
            }
            if (E.fsm.state == CN_ST_ADAPTER_SLEEP && r % 20u == 8u) {
                cn_boot_info_t bi;
                tenv_boot_default(&bi);
                bi.wake = CN_WAKE_CAN;
                bi.uv_guard_latched = E.fsm.uv_guard;
                bi.faults_24h = E.fsm.faults_24h;
                tenv_reboot(&E, &bi);
                base_tx = E.mock.tx_count;
            }
            tenv_step(&E);
            if (polling()) {
                polling_steps++;
            }
            if (E.fsm.gate.stats.frames_sent != E.mock.tx_count - base_tx) {
                bad++;
            }
            if (E.fsm.illegal_transitions != 0u) {
                bad++;
            }
        }
        CN_ASSERT_EQ(bad, 0);
        CN_ASSERT_EQ(tenv_violations(&E), 0);
        CN_ASSERT(E.max_req_per_s <= CN_MAX_REQ_PER_S);
    }
    /* the property run must actually poll, else it proves nothing. The sequence is deterministic (fixed draw order),
     * so the count is the same on every compiler: 1635 at the time of writing. The floor is well below it. */
    CN_ASSERT(polling_steps > 1000u);
}

/* ---- INV-3 ---- */
static void inv03_gate_not_before_t_qualify(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 0, 14200);                       /* 10r: a request at 12.5 V would be withdrawn by the lock gate (test_lock.c) */
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    tenv_run(&E, 1000);
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_run(&E, 29000);                                      /* 29 s awake */
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    cn_mock_set_bus(&E.mock, 0, 14200);
    tenv_run(&E, 1000);                                       /* 1 s gap */
    uint32_t t_gap_end = E.now;
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_run(&E, 28000);                                      /* 28 s more: counter restarted at the gap */
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    CN_ASSERT(cn_car_awake_qualify_s(&E.fsm.aw) < CN_T_QUALIFY_S);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 15000));   /* >= 30 s: allowed */
    CN_ASSERT(E.now - t_gap_end >= 29000u);
    CN_ASSERT(cn_car_awake_qualify_s(&E.fsm.aw) >= CN_T_QUALIFY_S);
    tenv_run(&E, 3000);
    CN_ASSERT(E.mock.tx_count > 0u);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv03_low_v12_blocks_gate_even_with_traffic(void)
{
    /* 2026-12-04: only a real undervoltage (below V_CRANK, 11.5 V) blocks the gate; 13.1 V (a locked ID.3 at rest) is no criterion */
    fresh();
    cn_mock_set_bus(&E.mock, 400, 11400);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    for (uint32_t t = 0; t < 120000u; t += 100u) {
        tenv_step(&E);
        tenv_connect(&E, CN_PROFILE_DASHBOARD);
        CN_ASSERT(!polling());
    }
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    fresh();
    cn_mock_set_bus(&E.mock, 400, 13100);
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* ---- INV-4 ---- */
#ifdef CN_TEST_USE_STDIO
static size_t count_occurrences(const char *file, const char *needle)
{
    static char buf[200000];
    char path[512];
    size_t pl = 0;
    const char *dir = CN_SRC_DIR;
    while (dir[pl] != '\0' && pl < 400u) {
        path[pl] = dir[pl];
        pl++;
    }
    path[pl++] = '/';
    for (size_t i = 0; file[i] != '\0'; i++) {
        path[pl++] = file[i];
    }
    path[pl] = '\0';
    FILE *fp = fopen(path, "rb");
    if (fp == NULL) {
        return 1000000u;
    }
    size_t n = fread(buf, 1, sizeof buf - 1u, fp);
    fclose(fp);
    buf[n] = '\0';
    size_t cnt = 0;
    for (const char *p = strstr(buf, needle); p != NULL; p = strstr(p + 1, needle)) {
        cnt++;
    }
    return cnt;
}
#endif

static void inv04_gate_is_the_only_transmitter(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 20000);
    CN_ASSERT(E.mock.tx_count > 10u);
    CN_ASSERT_EQ(E.fsm.gate.stats.frames_sent, E.mock.tx_count);   /* every frame went through the gate */
#ifdef CN_TEST_USE_STDIO
    static const char *const files[] = { "cn_adapter_fsm.c", "cn_car_awake.c", "cn_isotp.c", "cn_tables.c" };
    for (size_t i = 0; i < sizeof files / sizeof files[0]; i++) {
        CN_ASSERT_EQ(count_occurrences(files[i], "can_tx("), 0);
    }
    CN_ASSERT_EQ(count_occurrences("cn_uds_gate.c", "->can_tx("), 1);
#endif
}

/* ---- INV-5 ---- */
static void inv05_only_responses_never_qualify_and_polling_stops(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 0, 14200);
    E.mock.resp_noise_fps = 400;                               /* only ECU-id frames on the bus */
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    tenv_run(&E, 90000);
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&E.fsm.aw), 0);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT_EQ(E.mock.tx_count, 0);

    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 5000);
    CN_ASSERT(E.reqs_ok > 3u);                                 /* real request/response traffic is flowing */
    cn_mock_set_bus(&E.mock, 0, 14200);                        /* the car goes quiet ... */
    E.mock.resp_noise_fps = 400;                               /* ... but the bus still shows ECU frames */
    CN_ASSERT(tenv_run_until_not_polling(&E, 1500));           /* stops within T_QUIET (500 ms + tick) */
    uint32_t tx = E.mock.tx_count;
    tenv_run(&E, 8000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&E.fsm.aw), 0);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* ---- INV-7 / INV-8 ---- */
static void stop_case(int which)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 4000);
    CN_ASSERT(E.mock.tx_count > 0u);
    switch (which) {
    case 0: cn_mock_set_bus(&E.mock, 100, 14200); break;        /* SLEEP_DROP: 25 % of the median */
    case 1: cn_mock_set_bus(&E.mock, 400, 11400); break;        /* V12 just below V_CRANK */
    case 2: cn_mock_set_bus(&E.mock, 0, 14200); break;          /* bus quiet */
    case 3: cn_mock_set_bus(&E.mock, 400, 11000); break;        /* cranking / defect */
    default: cn_fsm_set_ble(&E.fsm, false, false); break;       /* app gone */
    }
    CN_ASSERT(tenv_run_until_not_polling(&E, 8000));
    uint32_t tx = E.mock.tx_count;
    tenv_run(&E, 10000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);                          /* nothing more, not even a session reset */
    CN_ASSERT_EQ(E.fsm.state == CN_ST_CAR_AWAKE_PASSIVE || E.fsm.state == CN_ST_LISTEN_ONLY_ASLEEP, 1);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
    switch (which) {
    case 0: CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_SLEEP_DROP); break;
    case 1: CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_V12_LOW); break;
    case 2: CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_BUS_QUIET); break;
    case 3: CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_V12_LOW); break;
    default: CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_APP); break;
    }
}

static void inv07_no_tx_after_stop_condition(void)
{
    for (int c = 0; c < 5; c++) {
        stop_case(c);
    }
}

/* 2026-12-04, alarm after UDS reads on a LOCKED ID.3: its Li-ion 12 V battery rests at 13.19..13.24 V when locked (awake 14.7..15 V).
 * 2026-12-04 the 12 V level was rejected as a start / stop criterion; 2026-12-14 (10r, owner decision after the H3 alarm) it is a BLOCK (never a permit): the lock
 * gate (cn_lockgate.h) stops polling at once below 13.7 V or after a fall of more than 1 V within 30 s; levels at or above 13.7 V that did not fall that far stop nothing. */
static void inv07_voltage_above_crank_never_stops_polling(void)
{
    static const uint16_t ok_lvl[3] = { 14700, 14000, 13900 };      /* the last one is a 0.1 V sag: inside the band */
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 4000);
    CN_ASSERT(E.mock.tx_count > 0u);
    for (int k = 0; k < 3; k++) {
        cn_mock_set_bus(&E.mock, 400, ok_lvl[k]);
        uint32_t tx = E.mock.tx_count;
        tenv_run(&E, 20000);
        CN_ASSERT(polling());
        CN_ASSERT(E.fsm.gate.open);
        CN_ASSERT(E.mock.tx_count > tx);
        CN_ASSERT_EQ(E.fsm.stop_count, 0);
        CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_DASHBOARD);
    }
    static const uint16_t block_lvl[3] = { 13224, 13600, 12000 };    /* the locked plateau, just below the level, the rest level of a sleeping car */
    for (int k = 0; k < 3; k++) {
        fresh();
        CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
        tenv_run(&E, 4000);
        cn_mock_set_bus(&E.mock, 400, block_lvl[k]);
        CN_ASSERT(tenv_run_until_not_polling(&E, 1000));
        CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_V12_OFF);
        tenv_run(&E, 300);
        CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);       /* the request is withdrawn, it never reopens late */
        uint32_t tx = E.mock.tx_count;
        tenv_run(&E, 20000);
        CN_ASSERT(!polling());
        CN_ASSERT_EQ(E.mock.tx_count, tx);
    }
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* Before EVERY request the poller asks cn_fsm_request_permit(): once a stop took the permit back (or the app dropped it between
 * two ticks) the very next request is refused, whatever the voltage and the bus say. */
static void inv07_a_request_after_a_stop_is_refused_because_the_request_is_gone(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 4000);
    CN_ASSERT(cn_fsm_request_permit(&E.fsm));                   /* polling: allowed */
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_OFF));      /* the app leaves the screen ... */
    E.now += 10u;                                               /* ... 10 ms later, nobody ticked the FSM */
    uint32_t tx = E.mock.tx_count;
    CN_ASSERT(!cn_fsm_request_permit(&E.fsm));                  /* the permit itself looked at the new situation */
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT(tenv_run_until_not_polling(&E, 2000));            /* (a transaction in flight is drained first) */
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_APP);
    tx = E.mock.tx_count;
    for (int i = 0; i < 100; i++) {                             /* a stop took the permit back: every later request is refused */
        E.now += 100u;
        CN_ASSERT(!cn_fsm_request_permit(&E.fsm));
    }
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* 2026-12-04: the permit to poll is one-shot. After ANY stop nothing polls again until the app / web page asks again, even when
 * every condition (awake voltage, busy bus, bonded app) is back. */
static void inv07_a_stop_clears_the_request_until_it_is_asked_again(void)
{
    for (int c = 0; c < 5; c++) {
        fresh();
        cn_fsm_set_batch_mode(&E.fsm, true);                   /* the car image: every stop takes the request back */
        CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
        tenv_run(&E, 4000);
        switch (c) {
        case 0: cn_mock_set_bus(&E.mock, 400, 11400); break;    /* undervoltage, just below V_CRANK */
        case 1: cn_mock_set_bus(&E.mock, 0, 14200); break;      /* bus quiet */
        case 2: cn_mock_set_bus(&E.mock, 100, 14200); break;    /* sleep drop */
        case 3: cn_mock_set_bus(&E.mock, 400, 11000); break;    /* cranking / defect */
        default: cn_fsm_set_ble(&E.fsm, false, false); break;   /* app gone */
        }
        CN_ASSERT(tenv_run_until_not_polling(&E, 8000));
        CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);   /* the permit is gone */
        cn_mock_set_bus(&E.mock, 400, 14700);                   /* everything is fine again ... */
        if (c == 4) {
            cn_fsm_set_ble(&E.fsm, true, true);                 /* ... the app is back and bonded, but asked for nothing */
        }
        uint32_t tx = E.mock.tx_count;
        tenv_run(&E, 120000);                                   /* two minutes */
        CN_ASSERT(!polling());
        CN_ASSERT_EQ(E.mock.tx_count, tx);
        CN_ASSERT_EQ(tenv_violations(&E), 0);
        CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));   /* asked again (screen entered / Start): polls again */
        CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 120000));
    }
}

static void inv07_locked_rest_voltage_is_no_start_criterion(void)
{
    static const uint16_t lvl[3] = { 13224, 12000, 14700 };
    for (int k = 0; k < 3; k++) {
        fresh();
        cn_mock_set_bus(&E.mock, 400, lvl[k]);                  /* busy bus, any 12 V level above V_CRANK */
        CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
        tenv_run(&E, 5000);
        CN_ASSERT(E.mock.tx_count > 0u);
        CN_ASSERT_EQ(tenv_violations(&E), 0);
    }
}

/* web Start: polling without any BLE app (profile DASHBOARD, gate app flag = web_poll); every stop clears it; a BLE disconnect does not */
static bool web_start_to_polling(void)
{
    cn_fsm_set_web_poll(&E.fsm, true);
    for (uint32_t t = 0; t < 90000u; t += 100u) {
        if (polling() && E.fsm.gate.open) {
            return true;
        }
        tenv_step(&E);
    }
    return false;
}

static void inv07_web_start_polls_without_ble(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    CN_ASSERT(!E.fsm.ble_connected);
    CN_ASSERT(web_start_to_polling());                          /* no BLE app at all */
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_DASHBOARD);
    CN_ASSERT(E.fsm.web_poll);
    tenv_run(&E, 5000);
    CN_ASSERT(polling());
    CN_ASSERT(E.mock.tx_count > 0u);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
    fresh();                                                    /* no web Start, no BLE: never */
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_run(&E, 90000);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
}

static void inv07_web_stop_ends_polling_and_clears_the_request(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    CN_ASSERT(web_start_to_polling());
    tenv_run(&E, 3000);
    cn_fsm_set_web_poll(&E.fsm, false);                         /* web Stop */
    CN_ASSERT(tenv_run_until_not_polling(&E, 3000));
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_APP);
    CN_ASSERT(!E.fsm.web_poll);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    uint32_t tx = E.mock.tx_count;
    tenv_run(&E, 120000);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT(web_start_to_polling());                          /* Start again: polls again */
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv07_any_stop_clears_a_web_poll(void)
{
    for (int c = 0; c < 3; c++) {
        fresh();
        cn_fsm_set_batch_mode(&E.fsm, true);
        cn_mock_set_bus(&E.mock, 400, 14200);
        CN_ASSERT(web_start_to_polling());
        tenv_run(&E, 3000);
        switch (c) {
        case 0: cn_mock_set_bus(&E.mock, 400, 11000); break;    /* undervoltage */
        case 1: cn_mock_set_bus(&E.mock, 0, 14200); break;      /* bus quiet */
        default: cn_mock_set_bus(&E.mock, 100, 14200); break;   /* sleep drop */
        }
        CN_ASSERT(tenv_run_until_not_polling(&E, 8000));
        CN_ASSERT(!E.fsm.web_poll);
        CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
        cn_mock_set_bus(&E.mock, 400, 14200);
        uint32_t tx = E.mock.tx_count;
        tenv_run(&E, 120000);
        CN_ASSERT(!polling());
        CN_ASSERT_EQ(E.mock.tx_count, tx);
        CN_ASSERT_EQ(tenv_violations(&E), 0);
    }
}

static void inv07_ble_disconnect_does_not_clear_a_web_poll(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    cn_fsm_set_ble(&E.fsm, true, true);                         /* a BLE app is there too */
    CN_ASSERT(web_start_to_polling());
    cn_fsm_set_ble(&E.fsm, false, false);                       /* ... and leaves */
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_DASHBOARD);
    tenv_run(&E, 10000);
    CN_ASSERT(polling());
    CN_ASSERT(E.fsm.web_poll);
    CN_ASSERT_EQ(E.fsm.stop_count, 0);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv07_post_web_poll_goes_through_the_mailbox(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    cn_fsm_post_web_poll(&E.fsm, true);                         /* from another task: applied by the next tick */
    CN_ASSERT(!E.fsm.web_poll);
    tenv_step(&E);
    CN_ASSERT(E.fsm.web_poll);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 90000));
    tenv_run(&E, 3000);
    cn_fsm_post_web_poll(&E.fsm, false);
    tenv_step(&E);
    CN_ASSERT(!E.fsm.web_poll);
    CN_ASSERT(tenv_run_until_not_polling(&E, 3000));
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv07_app_loss_finishes_transaction_within_1s(void)
{
    fresh();
    cn_mock_set_ecu_did_len(&E.mock, 6);                        /* multi-frame answers: FC must be allowed */
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 3000);
    cn_fsm_set_ble(&E.fsm, false, false);
    uint32_t t0 = E.now;
    CN_ASSERT(tenv_run_until_not_polling(&E, 3000));
    CN_ASSERT(E.now - t0 <= CN_DRAIN_MAX_MS + 200u);
    uint32_t tx = E.mock.tx_count;
    tenv_run(&E, 5000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT_EQ(E.fsm.gate.stats.denied_hard, 0);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* ---- 10p: the app is gone or silent -> the adapter stops requesting at once ------------------------------------------------------------------------------ */

static void p10_ble_batch_to_polling(void)
{
    fresh();
    cn_fsm_set_silent_bus(&E.fsm, true);                        /* the car image: the request itself opens the batch (no qualify time) */
    cn_fsm_set_batch_mode(&E.fsm, true);
    cn_mock_set_ecu_did_len(&E.mock, 6);                        /* multi-frame answers: a drain would send a flow control */
    cn_mock_set_bus(&E.mock, 0, 14200);
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    CN_ASSERT(E.fsm.ble_batch && !E.fsm.web_poll);
    for (uint32_t t = 0; t < 90000u && !(polling() && E.fsm.gate.open); t += 100u) {
        cn_fsm_post_app_seen(&E.fsm);
        tenv_step(&E);
        if (E.fsm.profile == (uint8_t)CN_PROFILE_OFF) {
            CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
        }
    }
    CN_ASSERT(polling());
}

static void p10_off_ends_a_ble_batch_at_the_next_tick_without_drain(void)
{
    p10_ble_batch_to_polling();
    run_with_app_writes(2000);
    CN_ASSERT(polling() && E.fsm.ble_batch);
    cn_fsm_post_profile(&E.fsm, 0u);                            /* [0x01, 0x00] as the glue posts it */
    tenv_step(&E);                                              /* ONE tick */
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT(!E.fsm.draining);
    uint32_t tx = E.mock.tx_count;
    tenv_run(&E, 8000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);                          /* not even a flow control after the OFF */
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void p10_off_with_a_request_in_flight_sends_nothing_more(void)
{
    /* OFF at 12 different phases of the request cycle: after the tick that applies the OFF no frame leaves, the permit is refused */
    for (int k = 0; k < 12; k++) {
        p10_ble_batch_to_polling();
        run_with_app_writes(1000u + (uint32_t)k * 100u);
        cn_fsm_post_profile(&E.fsm, 0u);
        cn_fsm_tick(&E.fsm);                                    /* the owner task's next tick: applies the OFF and stops */
        CN_ASSERT(!polling());
        CN_ASSERT(!cn_fsm_request_permit(&E.fsm));
        uint32_t tx = E.mock.tx_count;
        tenv_run(&E, 8000);
        CN_ASSERT_EQ(E.mock.tx_count, tx);
        CN_ASSERT_EQ(tenv_violations(&E), 0);
    }
}

static void p10_link_loss_ends_a_ble_batch_at_once(void)
{
    p10_ble_batch_to_polling();
    run_with_app_writes(1500);
    cn_fsm_post_ble(&E.fsm, false, false);                      /* disconnect / supervision timeout reaches the core through the mailbox */
    tenv_step(&E);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT(!E.fsm.draining);
    uint32_t tx = E.mock.tx_count;
    tenv_run(&E, 8000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void p10_ble_fault_code_batch_does_not_outlive_the_link(void)
{
    /* the defect of 10o: a 0x04 that asked for its own batch set web_poll, which survived a disconnect for 12 to 15 s */
    fresh();
    cn_fsm_set_silent_bus(&E.fsm, true);
    cn_fsm_set_batch_mode(&E.fsm, true);
    cn_mock_set_bus(&E.mock, 0, 14200);
    cn_fsm_set_ble(&E.fsm, true, true);
    cn_fsm_post_app_seen(&E.fsm);
    cn_fsm_post_ble_batch(&E.fsm);                              /* what cn_webjob_ble_batch(true) posts */
    for (uint32_t t = 0; t < 90000u && !(polling() && E.fsm.gate.open); t += 100u) {
        cn_fsm_post_app_seen(&E.fsm);
        tenv_step(&E);
        if (E.fsm.profile == (uint8_t)CN_PROFILE_OFF) {
            cn_fsm_post_ble_batch(&E.fsm);
        }
    }
    CN_ASSERT(polling());
    CN_ASSERT(E.fsm.ble_batch && !E.fsm.web_poll);              /* a BLE batch, NOT a web poll */
    run_with_app_writes(1000);
    cn_fsm_post_ble(&E.fsm, false, false);
    tenv_step(&E);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    uint32_t tx = E.mock.tx_count;
    tenv_run(&E, 20000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void p10_lease_ends_a_silent_ble_batch(void)
{
    p10_ble_batch_to_polling();
    cn_fsm_post_app_seen(&E.fsm);
    tenv_step(&E);
    uint32_t t0 = E.now;
    CN_ASSERT(tenv_run_until_not_polling(&E, 9000));
    CN_ASSERT(E.now - t0 <= CN_APP_LEASE_MS + 300u);            /* about 5 s after the last write */
    CN_ASSERT(E.now - t0 >= CN_APP_LEASE_MS - 300u);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT_EQ(E.fsm.lease_expiries, 1);
    uint32_t tx = E.mock.tx_count;
    tenv_run(&E, 20000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void p10_writes_renew_the_lease_until_the_batch_bound(void)
{
    p10_ble_batch_to_polling();
    run_with_app_writes(3000);                                  /* the writes keep the lease alive for longer than one lease ... */
    CN_ASSERT(polling());
    CN_ASSERT_EQ(E.fsm.lease_expiries, 0);
    run_with_app_writes(CN_BATCH_MAX_MS + 2000u);               /* ... the batch bound still applies */
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.fsm.lease_expiries, 0);
}

static void p10_web_batch_has_no_lease(void)
{
    fresh();
    cn_fsm_set_silent_bus(&E.fsm, true);
    cn_fsm_set_batch_mode(&E.fsm, true);
    cn_mock_set_bus(&E.mock, 0, 14200);
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(web_start_to_polling());
    CN_ASSERT(!E.fsm.ble_batch && E.fsm.web_poll);
    tenv_run(&E, 9000);                                         /* no Control write for 9 s: a web batch lives by the page's posts */
    CN_ASSERT(polling());                                       /* (the 15 s batch bound still applies later) */
    CN_ASSERT_EQ(E.fsm.lease_expiries, 0);
}

static void p10_web_start_takes_a_ble_batch_over(void)
{
    p10_ble_batch_to_polling();
    cn_fsm_post_web_poll(&E.fsm, true);
    tenv_step(&E);
    CN_ASSERT(E.fsm.web_poll && !E.fsm.ble_batch);
    tenv_run(&E, 8000);                                         /* no writes: still polling (the web page owns it) */
    CN_ASSERT(polling());
}

static void p10_unanswered_pending_request_is_withdrawn_by_the_lease(void)
{
    /* a BLE request that waits for its session (qualify) while the app goes silent never opens late */
    fresh();
    cn_fsm_set_batch_mode(&E.fsm, true);
    cn_mock_set_bus(&E.mock, 400, 14200);                       /* not silent: the 30 s qualify time keeps the request waiting */
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    tenv_run(&E, CN_APP_LEASE_MS + 600u);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    uint32_t tx = E.mock.tx_count;
    tenv_run(&E, 120000);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, tx);
}

static void inv08_polling_stops_within_200ms(void)
{
    /* SLEEP_DROP */
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 12000);
    cn_mock_set_bus(&E.mock, 100, 14200);
    uint32_t t_flag = 0, t_stop = 0;
    for (int i = 0; i < 80 && t_stop == 0u; i++) {
        tenv_step(&E);
        if (t_flag == 0u && cn_car_awake_sleep_drop(&E.fsm.aw)) {
            t_flag = E.now;
        }
        if (!polling()) {
            t_stop = E.now;
        }
    }
    CN_ASSERT(t_flag != 0u && t_stop != 0u);
    CN_ASSERT(t_stop <= t_flag + 200u);
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_SLEEP_DROP);

    /* V12 below V_CRANK: stop within one tick plus the transaction in flight (no debounce) */
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 5000);
    cn_mock_set_bus(&E.mock, 400, 11000);
    uint32_t t_change = E.now;
    CN_ASSERT(tenv_run_until_not_polling(&E, 5000));
    CN_ASSERT(E.now <= t_change + 300u);
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_V12_LOW);

    /* 12.5 V (the rest level of a locked / sleeping car) stops at once since 10r: the lock gate, reason V12_OFF */
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 5000);
    cn_mock_set_bus(&E.mock, 400, 12500);
    t_change = E.now;
    CN_ASSERT(tenv_run_until_not_polling(&E, 5000));
    CN_ASSERT(E.now <= t_change + 300u);
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_V12_OFF);
}

/* ---- INV-9 ---- */
static void inv09_no_retry_storm_with_silent_ecu(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    E.mock.uds = (uint8_t)CN_UDS_MODE_TIMEOUT;                  /* the ECU never answers */
    tenv_run(&E, 600000);                                       /* 10 min */
    CN_ASSERT(E.fsm.gate.stats.requests_authorised <= 30u);
    CN_ASSERT(E.max_req_per_s <= CN_MAX_REQ_PER_S);
    CN_ASSERT(E.reqs_timeout >= 3u);
    CN_ASSERT(E.reqs_ok <= 1u);                                 /* at most the request that was in flight */
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv09_global_backoff_doubles_to_cap_and_resets(void)
{
    fresh();
    uint32_t dur[] = { 60000, 120000, 240000, 480000, 900000, 900000 };
    for (size_t k = 0; k < sizeof dur / sizeof dur[0]; k++) {
        uint32_t now = E.now;
        for (int i = 0; i < 5; i++) {
            cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
        }
        CN_ASSERT(cn_fsm_backoff_active(&E.fsm, now + dur[k] - 1u));
        CN_ASSERT(!cn_fsm_backoff_active(&E.fsm, now + dur[k]));
        E.now += dur[k] + 1u;
    }
    for (unsigned i = 0; i < CN_OK_STREAK_RESET; i++) {              /* enough good answers: the ladder restarts */
        cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_OK, 0);
    }
    uint32_t now = E.now;
    for (int i = 0; i < 5; i++) {
        cn_fsm_report_uds(&E.fsm, 0, 0, CN_UDS_RES_TIMEOUT, 0);
    }
    CN_ASSERT(!cn_fsm_backoff_active(&E.fsm, now + 60000u));
}

/* ---- INV-10 ---- */
static void inv10_any_can_error_closes_gate_and_latches_fault(void)
{
    for (int kind = 0; kind < 6; kind++) {
        fresh();
        CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
        tenv_run(&E, 2000);
        switch (kind) {
        case 0: E.mock.inj_rx_error = true; break;
        case 1: E.mock.inj_error_passive = true; break;
        case 2: E.mock.inj_bus_off = true; break;
        case 3: E.mock.inj_tec = 1; break;
        case 4: E.mock.bus_err = 1; break;                      /* error frames on the bus */
        default: E.mock.inj_rx_error = true; E.mock.inj_tec = 4; break;
        }
        tenv_run(&E, 100);
        CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);
        CN_ASSERT(E.fsm.gate.locked);
        CN_ASSERT(!E.fsm.gate.open);
        CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
        CN_ASSERT_EQ(E.fsm.last_error, kind == 2 ? CN_ERR_BUS_OFF : CN_ERR_ERROR_PASSIVE);
        uint32_t tx = E.mock.tx_count;
        E.mock.bus_err = 0;
        tenv_run(&E, 30000);
        CN_ASSERT_EQ(E.mock.tx_count, tx);
        CN_ASSERT_EQ(E.fsm.state, CN_ST_FAULT);                 /* no auto recovery */
        CN_ASSERT_EQ(tenv_violations(&E), 0);
    }
    /* a CAN error outside polling does not fault, but it ends bitrate confirmation (no qualify) */
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    tenv_run(&E, 5000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    E.mock.inj_rx_error = true;
    tenv_run(&E, 100000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&E.fsm.aw), 0);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
}

/* ---- INV-11: nothing that BLE can reach produces a frame ---- */
static void inv11_ble_inputs_cannot_create_bus_frames(void)
{
    fresh();
    E.poll_on = false;                                           /* no poller: only the FSM and the BLE-facing API */
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));        /* reaches a polling state with the gate open */
    rng_state = 12345u;
    uint32_t polling_seen = 0;
    for (int i = 0; i < 60000; i++) {
        uint32_t r = rnd();
        switch (r % 6u) {
        case 0: cn_fsm_set_ble(&E.fsm, (r & 0x100u) != 0u, (r & 0x200u) != 0u); break;
        case 1: (void)cn_fsm_set_profile(&E.fsm, (uint8_t)(r >> 4)); break;
        case 2: (void)cn_fsm_request_sleep(&E.fsm); break;
        case 3: (void)cn_fsm_clear_fault(&E.fsm, (r & 0x100u) != 0u); break;
        case 4: cn_fsm_report_charge_state(&E.fsm, (uint8_t)(r >> 3)); break;
        default: cn_fsm_report_drive_state(&E.fsm, (uint8_t)(r >> 3)); break;
        }
        if (i % 4 == 0) {
            if (polling()) {
                polling_seen++;
            }
            tenv_step(&E);
        }
        if (i % 500 == 499) {
            tenv_connect(&E, CN_PROFILE_DASHBOARD);
        }
        if (E.mock.tx_count != 0u) {
            break;
        }
    }
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    CN_ASSERT_EQ(E.fsm.gate.stats.requests_authorised, 0);
    CN_ASSERT(polling_seen > 0u);
    CN_ASSERT_EQ(E.fsm.illegal_transitions, 0);
    /* build rule (no ble_* component may require CAN components): scripts/check_ble_deps.sh */
}

static void inv12_value_age_never_fresher(void)
{
    CN_SKIP("codec (F2) and app decoder are not part of the safety core; covered by T3/T4");
}

/* ---- INV-13 ---- */
static void inv13_undervoltage_guard_hysteresis(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 0, 12400);
    tenv_run(&E, 70000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);          /* 12.4 V: fine */
    cn_mock_set_bus(&E.mock, 0, 11900);
    tenv_run(&E, 30000);
    cn_mock_set_bus(&E.mock, 0, 12300);                           /* recovers: the 60 s timer restarts */
    tenv_run(&E, 10000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    cn_mock_set_bus(&E.mock, 0, 11900);
    tenv_run(&E, 59000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    tenv_run(&E, 3000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(!E.mock.last_sleep_timer_wake);                     /* timer wake disabled */
    CN_ASSERT(E.fsm.uv_guard);
    CN_ASSERT_EQ(E.fsm.last_error, CN_ERR_UNDERVOLTAGE);
    CN_ASSERT_EQ(E.mock.tx_count, 0);

    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_CAN;
    bi.uv_guard_latched = true;
    uint32_t sleeps = E.mock.sleep_calls;
    /* CAN wake at 12.3 V with traffic: below the 12.6 V clear level, guard stays */
    cn_mock_set_bus(&E.mock, 400, 12300);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 10000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_BOOT);
    CN_ASSERT(E.fsm.uv_guard);
    /* ... and when the bus goes quiet again: back to deep sleep, CAN wake only */
    cn_mock_set_bus(&E.mock, 0, 12300);
    tenv_run(&E, 500);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT_EQ(E.mock.sleep_calls, sleeps + 1u);
    CN_ASSERT(!E.mock.last_sleep_timer_wake);
    /* CAN wake at 12.7 V: guard clears */
    uint32_t clears = E.mock.ev_count[CN_EV_UV_CLEAR];
    cn_mock_set_bus(&E.mock, 400, 12700);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 300);
    CN_ASSERT(E.fsm.state == CN_ST_LISTEN_ONLY_ASLEEP || E.fsm.state == CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT(!E.fsm.uv_guard);
    CN_ASSERT_EQ(E.mock.ev_count[CN_EV_UV_CLEAR], clears + 1u);
    /* a guard can not be cleared by a timer wake, even at 12.7 V */
    bi.wake = CN_WAKE_TIMER;
    cn_mock_set_bus(&E.mock, 0, 12700);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 500);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(E.fsm.uv_guard);
    CN_ASSERT(!E.mock.last_sleep_timer_wake);
    /* timer wake without a guard: V12 check only, back to sleep, nothing sent */
    bi.uv_guard_latched = false;
    cn_mock_set_bus(&E.mock, 0, 12500);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 500);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(E.mock.last_sleep_timer_wake);
    CN_ASSERT_EQ(E.mock.tx_count, 0);
    /* timer wake while the bus is busy (car awake): normal start */
    cn_mock_set_bus(&E.mock, 400, 13500);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 300);
    CN_ASSERT(E.fsm.state == CN_ST_LISTEN_ONLY_ASLEEP || E.fsm.state == CN_ST_CAR_AWAKE_PASSIVE);
    /* timer wake finds a low battery and a quiet bus: guard latches, no more timer wakes */
    cn_mock_set_bus(&E.mock, 0, 11800);
    tenv_reboot(&E, &bi);
    tenv_run(&E, 500);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_ADAPTER_SLEEP);
    CN_ASSERT(E.fsm.uv_guard);
    CN_ASSERT(!E.mock.last_sleep_timer_wake);
}

/* ---- INV-14 ---- */
static void inv14_reset_closes_gate_and_zeroes_counter(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DASHBOARD));
    tenv_run(&E, 3000);
    uint32_t tx_before = E.mock.tx_count;
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    bi.wake = CN_WAKE_CAN;
    bi.rtc_gate_open_stale = 1;                                   /* RTC memory still says "gate open" */
    tenv_reboot(&E, &bi);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_BOOT);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT(!E.fsm.gate.locked);
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&E.fsm.aw), 0);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT_EQ(E.fsm.gate.adapter_state, CN_ST_BOOT);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);                       /* bus and app are still there */
    tenv_run(&E, 25000);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, tx_before);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 25000));   /* positive control */
    CN_ASSERT(cn_car_awake_qualified(&E.fsm.aw));
    /* every wake cause and reset reason: gate closed, counter zero */
    for (int w = 0; w < 3; w++) {
        for (int rr = 0; rr < 3; rr++) {
            tenv_boot_default(&bi);
            bi.wake = (cn_wake_cause_t)w;
            bi.reset = (cn_reset_reason_t)rr;
            bi.rtc_gate_open_stale = 0xFFFFFFFFu;
            tenv_reboot(&E, &bi);
            CN_ASSERT(!E.fsm.gate.open);
            CN_ASSERT_EQ(cn_car_awake_qualify_s(&E.fsm.aw), 0);
            CN_ASSERT(!E.fsm.gate.auth_active && !E.fsm.gate.outstanding);
        }
    }
}

/* ---- INV-15 ---- */
static void inv15_parked_polling_ends_after_t_park_cap(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    bool seen_stop = false;
    uint32_t t_stop = 0, polling_ms = 0, t_reopen = 0, tx_at_stop = 0, violations = 0, tx_viol = 0;
    for (int i = 0; i < 27000; i++) {                             /* 45 min */
        tenv_step(&E);
        tenv_connect(&E, CN_PROFILE_DASHBOARD);                   /* the app keeps asking all the time (a stop takes the permit back, it asks again) */
        if (!seen_stop) {
            if (polling()) {
                polling_ms += 100u;
            }
            if (E.fsm.last_stop == CN_STOP_PARK_CAP && !polling()) {
                seen_stop = true;
                t_stop = E.now;
                tx_at_stop = E.mock.tx_count;
            }
        } else {
            if (E.now - t_stop < 1790000u) {
                if (polling()) {
                    violations++;
                }
                if (E.mock.tx_count != tx_at_stop) {
                    tx_viol++;
                }
            }
            if (t_reopen == 0u && polling()) {
                t_reopen = E.now;
            }
        }
    }
    CN_ASSERT(seen_stop);
    CN_ASSERT(polling_ms >= 590000u && polling_ms <= 640000u);   /* ~10 min of polling, then passive */
    CN_ASSERT_EQ(violations, 0);
    CN_ASSERT_EQ(tx_viol, 0);
    CN_ASSERT(t_reopen >= t_stop + 1790000u);                      /* 30 min hold (although the app asked all the time), then it polls again */
    CN_ASSERT(t_reopen != 0u);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv15_driving_or_charging_is_not_capped(void)
{
    fresh();
    CN_ASSERT(tenv_to_polling(&E, CN_PROFILE_DRIVING));
    for (int i = 0; i < 9000; i++) {                               /* 15 min, DRIVE_STATE = ready */
        if (i % 10 == 0) {
            cn_fsm_report_drive_state(&E.fsm, 2);
        }
        tenv_step(&E);
    }
    CN_ASSERT(polling());
    CN_ASSERT(E.fsm.last_stop != CN_STOP_PARK_CAP);
}

static void inv16_quiescent_current(void)
{
    CN_SKIP("bench measurement with a uA meter (M6 task T6), not a host test");
}

/* ---- INV-17 (firmware part: the mock flag) ---- */
static void inv17_mock_flag_is_reported(void)
{
    fresh();
    cn_status_t st;
    tenv_run(&E, 100);
    cn_fsm_status(&E.fsm, &st);
    CN_ASSERT((st.flags & CN_FLAG_MOCK) != 0u);                    /* app excludes mock data via this flag */
    cn_fsm_t real;
    cn_boot_info_t bi;
    tenv_boot_default(&bi);
    cn_fsm_boot(&real, &E.hal, &cn_mock_tables, &bi, false);
    cn_fsm_status(&real, &st);
    CN_ASSERT((st.flags & CN_FLAG_MOCK) == 0u);
}

/* ---- scenario-driven runs (spec 5.2 / 5.3) ---- */
static const char k_wake_up[] =
    "# carnav-scenario proto=1.0\n"
    "t_s,mode,bus_fps,v12_mV,uds,SPEED,SOC_DISPLAY,expect_state\n"
    "0,step,0,12450,ok,0,64.0,LISTEN_ONLY_ASLEEP\n"
    "10,step,400,14200,ok,0,64.0,CAR_AWAKE_PASSIVE\n"
    "41,step,400,14200,ok,0,64.0,ACTIVE_POLLING\n"
    "60,ramp,400,14200,ok,50,63.9,ACTIVE_POLLING\n"
    "120,step,400,14200,ok,50,63.9,ACTIVE_POLLING\n";

/* Spec: expect_state checked +-2 s. Our T6 comes ~1-2 s later than the example's 41 s because the
 * DC/DC voltage needs its 2 s debounce first (spec 4.2); the check therefore uses +-3 s. */
#define SCN_TOL_MS 3000u

static void scenario_wake_up_matches_expect_state(void)
{
    CN_ASSERT_EQ(cn_scn_parse(k_wake_up, strlen(k_wake_up), &g_scn).err, CN_SCN_OK);
    fresh();
    cn_mock_play(&E.mock, &g_scn, 1);
    uint32_t t_start = E.now;
    uint8_t hit[CN_SCN_MAX_ROWS];
    memset(hit, 0, sizeof hit);
    for (int i = 0; i < 1250; i++) {
        if (i == 120) {
            tenv_connect(&E, CN_PROFILE_DASHBOARD);               /* 10r: the app asks once the car is awake (a request at 12.45 V is withdrawn by the lock gate) */
        }
        tenv_step(&E);
        uint32_t t = E.now - t_start;
        for (uint16_t r = 0; r < g_scn.n_rows; r++) {
            const cn_scn_row_t *row = &g_scn.rows[r];
            bool in_window = t + SCN_TOL_MS >= row->t_ms && t <= row->t_ms + SCN_TOL_MS;
            if (in_window && row->expect_state >= 0 && (int)E.fsm.state == row->expect_state) {
                hit[r] = 1;
            }
        }
    }
    for (uint16_t r = 0; r < g_scn.n_rows; r++) {
        CN_ASSERT_EQ(hit[r], 1);
    }
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void scenario_ble_link_loss_no_new_wait(void)
{
    static const char csv[] =
        "# carnav-scenario proto=1.0\n"
        "t_s,bus_fps,v12_mV,ble\n"
        "0,400,14200,up\n60,400,14200,drop\n90,400,14200,up\n150,400,14200,up\n";
    CN_ASSERT_EQ(cn_scn_parse(csv, strlen(csv), &g_scn).err, CN_SCN_OK);
    fresh();
    cn_mock_play(&E.mock, &g_scn, 1);
    uint32_t t_start = E.now;
    bool was_up = true;
    uint32_t tx_at_61 = 0, tx_at_89 = 0, t_back = 0;
    bool polled_before_drop = false;
    for (int i = 0; i < 1500; i++) {
        bool up = E.mock.ble_up;
        if (up && !was_up) {
            tenv_connect(&E, CN_PROFILE_DASHBOARD);
        } else if (!up && was_up) {
            cn_fsm_set_ble(&E.fsm, false, false);
        } else if (up && i == 0) {
            tenv_connect(&E, CN_PROFILE_DASHBOARD);
        }
        was_up = up;
        tenv_step(&E);
        uint32_t t = E.now - t_start;
        if (t < 60000u && polling()) {
            polled_before_drop = true;
        }
        if (t >= 61000u && tx_at_61 == 0u && !polling()) {
            tx_at_61 = E.mock.tx_count;
        }
        if (t >= 61000u && t < 90000u) {
            CN_ASSERT(!polling());
            tx_at_89 = E.mock.tx_count;
        }
        if (t >= 90000u && t_back == 0u && polling()) {
            t_back = t;
        }
    }
    CN_ASSERT(polled_before_drop);
    CN_ASSERT_EQ(tx_at_89, tx_at_61);                             /* no TX while disconnected */
    CN_ASSERT(t_back != 0u && t_back <= 91000u);                   /* reconnect: no new 30 s qualification */
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* ---- 2026-12-04: batch mode (the car image): ONE request = ONE batch of reads, then polling ends by itself ---- */

/* silent bus (the car's diagnostic bus carries nothing until asked), batch mode, the batch test poller reads every DID once */
static void batch_fresh(uint16_t v12_mv)
{
    fresh();
    cn_fsm_set_silent_bus(&E.fsm, true);
    cn_fsm_set_batch_mode(&E.fsm, true);
    E.batch_poll = true;
    cn_mock_set_bus(&E.mock, 0, v12_mv);
}

/* a poller that reads nothing and never reports "done": only a stop or the 15 s limit can end the batch */
static void batch_poller_never_done(void)
{
    E.batch_poll = false;
    E.poll_on = false;
}

/* the batch just finished by itself: passive, listen-only, gate shut, nothing requested, no fault, no backoff */
static void batch_assert_idle_after_done(void)
{
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT(!E.fsm.web_poll);
    CN_ASSERT_EQ(E.fsm.batch_until, 0u);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT(!E.fsm.fault_latched);
    CN_ASSERT(!cn_fsm_backoff_active(&E.fsm, E.now));
}

static void inv07_batch_one_request_runs_one_batch_and_polling_ends_by_itself(void)
{
    batch_fresh(14200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);                     /* the app asks ONCE */
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 10000));
    CN_ASSERT(tenv_run_until_not_polling(&E, 20000));           /* ... and polling ends without any further input */
    batch_assert_idle_after_done();
    CN_ASSERT_EQ(E.reqs_ok, (uint32_t)cn_mock_tables.n_dids);   /* every DID of the set exactly once */
    CN_ASSERT_EQ(E.batch_dones, 1u);
    CN_ASSERT_EQ(E.fsm.stop_count, 1);
    CN_ASSERT(E.fsm.ble_bonded);                                /* the link itself stays up */
    tenv_step(&E);
    CN_ASSERT(!E.fsm.aw.permit);                                /* the request is gone, so is the awake signal */
    uint32_t tx = E.mock.tx_count;
    for (uint32_t t = 0; t < 120000u; t += 100u) {              /* two minutes: not one frame, never polling again */
        tenv_step(&E);
        CN_ASSERT(!polling());
    }
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT_EQ(E.reqs_ok, (uint32_t)cn_mock_tables.n_dids);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* 2026-12-10h: the web page can ask for exactly two profiles, DASHBOARD (Car, Battery) and CHARGING (Charge); every other number is refused and changes nothing.
 * The mailbox value 3 (cn_fsm_post_web_poll_chg) starts a CHARGING batch; a stop ends it like any web batch. */
static void inv11_web_profile_is_dashboard_or_charging_and_nothing_else(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    CN_ASSERT(!cn_fsm_set_web_poll_profile(&E.fsm, true, (uint8_t)CN_PROFILE_DRIVING));        /* a profile the web cannot choose */
    CN_ASSERT(!cn_fsm_set_web_poll_profile(&E.fsm, true, (uint8_t)CN_PROFILE_OFF));
    CN_ASSERT(!cn_fsm_set_web_poll_profile(&E.fsm, true, 4));
    CN_ASSERT(!cn_fsm_set_web_poll_profile(&E.fsm, true, 255));
    CN_ASSERT(!E.fsm.web_poll);                                                                 /* nothing changed: no request, no profile */
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT(cn_fsm_set_web_poll_profile(&E.fsm, true, (uint8_t)CN_PROFILE_DASHBOARD));
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_DASHBOARD);
    CN_ASSERT(cn_fsm_set_web_poll_profile(&E.fsm, true, (uint8_t)CN_PROFILE_CHARGING));
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_CHARGING);
    CN_ASSERT(E.fsm.web_poll);
    CN_ASSERT(cn_fsm_set_web_poll_profile(&E.fsm, false, 77));                                  /* a stop ignores the number */
    CN_ASSERT(!E.fsm.web_poll);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    /* through the mailbox */
    cn_fsm_post_web_poll_chg(&E.fsm);
    CN_ASSERT(!E.fsm.web_poll);                                                                 /* applied by the next tick only */
    tenv_step(&E);
    CN_ASSERT(E.fsm.web_poll);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_CHARGING);
    cn_fsm_post_web_poll(&E.fsm, false);
    tenv_step(&E);
    CN_ASSERT(!E.fsm.web_poll);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    cn_fsm_post_web_poll(&E.fsm, true);
    tenv_step(&E);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_DASHBOARD);
    atomic_store(&E.fsm.mb_web, 9u);                                                            /* a garbage mailbox value does nothing */
    tenv_step(&E);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_DASHBOARD);
}

/* INV-11 for the web profile: whatever sequence of web starts (dashboard / charging) and stops runs, the frames are the reads of the table only, nothing
 * leaves with the car not polling, no profile other than 1 / 3 is ever active from the web */
static void inv11_web_profile_fuzz_only_table_reads_and_only_web_profiles(void)
{
    fresh();
    cn_mock_set_bus(&E.mock, 400, 14200);
    uint32_t x = 4242u;
    for (unsigned it = 0; it < 3000u; it++) {
        x = x * 1664525u + 1013904223u;
        switch ((x >> 16) % 5u) {
        case 0: cn_fsm_post_web_poll(&E.fsm, true); break;
        case 1: cn_fsm_post_web_poll_chg(&E.fsm); break;
        case 2: cn_fsm_post_web_poll(&E.fsm, false); break;
        case 3: (void)cn_fsm_set_web_poll_profile(&E.fsm, true, (uint8_t)((x >> 8) & 0xFFu)); break;
        default: break;
        }
        tenv_step(&E);
        if (E.fsm.web_poll) {
            CN_ASSERT(E.fsm.profile == (uint8_t)CN_PROFILE_DASHBOARD || E.fsm.profile == (uint8_t)CN_PROFILE_CHARGING);
        }
    }
    CN_ASSERT(E.mock.tx_count > 0u);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv07_batch_every_new_request_starts_a_new_batch(void)
{
    uint32_t n = (uint32_t)cn_mock_tables.n_dids;
    batch_fresh(14200);
    for (int round = 0; round < 4; round++) {
        uint32_t reads = E.reqs_ok;
        switch (round) {
        case 0: tenv_connect(&E, CN_PROFILE_DASHBOARD); break;            /* the app (BLE opcode 0x01) */
        case 1: CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_DRIVING)); break;
        case 2: cn_fsm_post_web_poll(&E.fsm, true); break;                /* the web page */
        default: CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_CHARGING)); break;
        }
        CN_ASSERT(tenv_run_until_not_polling(&E, 100));                   /* (nothing polls before the FSM has seen the request) */
        bool started = false;
        for (uint32_t t = 0; t < 30000u && !started; t += 100u) {
            tenv_step(&E);
            started = polling();
        }
        CN_ASSERT(started);
        CN_ASSERT(tenv_run_until_not_polling(&E, 20000));
        batch_assert_idle_after_done();
        CN_ASSERT_EQ(E.reqs_ok - reads, n);                               /* the mock table has no per-profile intervals: all DIDs */
        CN_ASSERT_EQ(E.fsm.stop_count, round + 1);
        tenv_run(&E, 5000);
        CN_ASSERT(!polling());                                            /* the request is used up */
    }
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv07_batch_limit_ends_a_batch_whose_poller_never_reports_done(void)
{
    batch_fresh(14200);
    batch_poller_never_done();
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    uint32_t t0 = E.now;
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 5000));
    CN_ASSERT(run_until_not_polling_with_app_writes(CN_BATCH_MAX_MS + 3000u));       /* 10p: the app is there (a silent one is ended by the lease after 5 s) */
    uint32_t dt = E.now - t0;
    CN_ASSERT(dt >= CN_BATCH_MAX_MS - 200u && dt <= CN_BATCH_MAX_MS + 500u);   /* 15 s after the request */
    batch_assert_idle_after_done();
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
    tenv_run(&E, 120000);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv07_batch_every_stop_reason_clears_the_request(void)
{
    for (int c = 0; c < 5; c++) {
        batch_fresh(14200);
        batch_poller_never_done();                              /* keeps the batch open until the stop under test */
        if (c == 4) {
            cn_fsm_set_ble(&E.fsm, true, true);
            cn_fsm_set_web_poll(&E.fsm, true);
        } else {
            tenv_connect(&E, CN_PROFILE_DASHBOARD);
        }
        CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 10000));
        tenv_run(&E, 2000);
        cn_stop_reason_t want = CN_STOP_APP;
        switch (c) {
        case 0: cn_mock_set_bus(&E.mock, 0, 11000); want = CN_STOP_V12_LOW; break;
        case 1: CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_OFF)); break;           /* the app leaves the screen */
        case 2: cn_fsm_set_ble(&E.fsm, false, false); break;                            /* link lost */
        case 3: cn_fsm_set_web_poll(&E.fsm, false); break;                              /* web Stop also takes the app's request */
        default: cn_fsm_set_web_poll(&E.fsm, false); break;                             /* web Stop of a web batch */
        }
        CN_ASSERT(tenv_run_until_not_polling(&E, 8000));
        CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)want);
        CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
        CN_ASSERT(!E.fsm.web_poll);
        CN_ASSERT_EQ(E.fsm.batch_until, 0u);
        cn_mock_set_bus(&E.mock, 0, 14200);                     /* everything is fine again, nobody asks */
        cn_fsm_set_ble(&E.fsm, true, true);
        uint32_t tx = E.mock.tx_count;
        for (uint32_t t = 0; t < 120000u; t += 100u) {
            tenv_step(&E);
            CN_ASSERT(!polling());
        }
        CN_ASSERT_EQ(E.mock.tx_count, tx);
        CN_ASSERT_EQ(tenv_violations(&E), 0);
    }
}

static void inv07_batch_ble_disconnect_ends_an_app_batch_but_not_a_web_batch(void)
{
    /* the app's batch dies with its link */
    batch_fresh(14200);
    batch_poller_never_done();
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 10000));
    tenv_run(&E, 1000);
    cn_fsm_set_ble(&E.fsm, false, false);
    CN_ASSERT(tenv_run_until_not_polling(&E, 3000));
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_APP);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    /* a web batch survives the app leaving, and ends by itself as usual */
    batch_fresh(14200);
    batch_poller_never_done();
    cn_fsm_set_ble(&E.fsm, true, true);
    cn_fsm_set_web_poll(&E.fsm, true);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 10000));
    cn_fsm_set_ble(&E.fsm, false, false);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_DASHBOARD);
    tenv_run(&E, 5000);
    CN_ASSERT(polling());
    CN_ASSERT(E.fsm.web_poll);
    CN_ASSERT_EQ(E.fsm.stop_count, 0);
    CN_ASSERT(tenv_run_until_not_polling(&E, 20000));
    batch_assert_idle_after_done();                             /* ended by the limit, not by the app loss */
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv07_batch_web_request_needs_no_ble_app(void)
{
    batch_fresh(14200);
    CN_ASSERT(!E.fsm.ble_connected && !E.fsm.ble_bonded);       /* no app at all, ever */
    cn_fsm_post_web_poll(&E.fsm, true);                         /* the web page's Start */
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 10000));
    CN_ASSERT(tenv_run_until_not_polling(&E, 20000));
    batch_assert_idle_after_done();
    CN_ASSERT_EQ(E.reqs_ok, (uint32_t)cn_mock_tables.n_dids);
    uint32_t tx = E.mock.tx_count;
    CN_ASSERT(tx > 0u);
    tenv_run(&E, 120000);
    CN_ASSERT_EQ(E.mock.tx_count, tx);                          /* and no second batch by itself */
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

/* no request (profile OFF, no web Start) = no TX at all: perfect bus, every voltage above the undervoltage stop, bonded app connected */
static void inv07_no_request_means_no_tx_at_any_voltage_silent_or_normal(void)
{
    static const uint16_t lvl[6] = { 11600, 12000, 13200, 13224, 14700, 15000 };
    for (int silent = 0; silent < 2; silent++) {
        for (int k = 0; k < 6; k++) {
            fresh();
            cn_fsm_set_batch_mode(&E.fsm, true);
            cn_fsm_set_silent_bus(&E.fsm, silent != 0);
            cn_mock_set_bus(&E.mock, silent != 0 ? 0u : 400u, lvl[k]);   /* a busy bus unless silent-bus mode */
            cn_fsm_set_ble(&E.fsm, true, true);                         /* the app is connected and bonded, asks for nothing */
            for (uint32_t t = 0; t < 120000u; t += 100u) {
                tenv_step(&E);
                CN_ASSERT(!polling());
            }
            CN_ASSERT_EQ(E.mock.tx_count, 0u);
            CN_ASSERT_EQ(E.fsm.stop_count, 0);
            CN_ASSERT_EQ(tenv_violations(&E), 0);
        }
    }
}

/* 13.2 V (a locked ID.3 at rest) neither starts nor stops anything */
static void inv07_batch_13v2_neither_starts_nor_stops_anything(void)
{
    /* 2026-12-14 (10r): 13.2 V (the locked plateau) is a BLOCK now: the request is withdrawn at the first tick, nothing is ever sent, and it does not open
     * late when the voltage comes back */
    batch_fresh(13200);
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    tenv_run(&E, 20000);
    CN_ASSERT(!polling());
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT(E.fsm.lock_refusals >= 1u);
    cn_mock_set_bus(&E.mock, 0, 14700);
    tenv_run(&E, 20000);
    CN_ASSERT(!polling());                                      /* never opens late */
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
    batch_fresh(14700);                                         /* a fall to 13.2 V in the middle of a batch stops it at once, no drain */
    batch_poller_never_done();
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 10000));
    run_with_app_writes(2000);
    cn_mock_set_bus(&E.mock, 0, 13200);
    CN_ASSERT(run_until_not_polling_with_app_writes(1000));
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_V12_OFF);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

static void inv07_batch_11v0_stops_a_running_batch(void)
{
    batch_fresh(14200);
    batch_poller_never_done();
    tenv_connect(&E, CN_PROFILE_DASHBOARD);
    CN_ASSERT(tenv_run_until_state(&E, CN_ST_ACTIVE_POLLING, 10000));
    tenv_run(&E, 2000);
    cn_mock_set_bus(&E.mock, 0, 11000);
    uint32_t t0 = E.now;
    CN_ASSERT(tenv_run_until_not_polling(&E, 5000));
    CN_ASSERT(E.now - t0 < CN_BATCH_MAX_MS / 2u);               /* by the undervoltage, not by the batch limit */
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_V12_LOW);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    CN_ASSERT_EQ(tenv_violations(&E), 0);
}

const cn_test_case_t cn_suite_inv[] = {
    { "inv01_no_tx_in_states_0_1_2_5_6", inv01_no_tx_in_states_0_1_2_5_6 },
    { "inv02_property_random_event_sequences", inv02_property_random_event_sequences },
    { "inv03_gate_not_before_t_qualify", inv03_gate_not_before_t_qualify },
    { "inv03_low_v12_blocks_gate_even_with_traffic", inv03_low_v12_blocks_gate_even_with_traffic },
    { "inv04_gate_is_the_only_transmitter", inv04_gate_is_the_only_transmitter },
    { "inv05_only_responses_never_qualify_and_polling_stops", inv05_only_responses_never_qualify_and_polling_stops },
    { "inv07_no_tx_after_stop_condition", inv07_no_tx_after_stop_condition },
    { "inv07_voltage_above_crank_never_stops_polling", inv07_voltage_above_crank_never_stops_polling },
    { "inv07_a_request_after_a_stop_is_refused_because_the_request_is_gone", inv07_a_request_after_a_stop_is_refused_because_the_request_is_gone },
    { "inv07_a_stop_clears_the_request_until_it_is_asked_again", inv07_a_stop_clears_the_request_until_it_is_asked_again },
    { "inv07_locked_rest_voltage_is_no_start_criterion", inv07_locked_rest_voltage_is_no_start_criterion },
    { "inv07_web_start_polls_without_ble", inv07_web_start_polls_without_ble },
    { "inv07_web_stop_ends_polling_and_clears_the_request", inv07_web_stop_ends_polling_and_clears_the_request },
    { "inv11_web_profile_is_dashboard_or_charging_and_nothing_else", inv11_web_profile_is_dashboard_or_charging_and_nothing_else },
    { "inv11_web_profile_fuzz_only_table_reads_and_only_web_profiles", inv11_web_profile_fuzz_only_table_reads_and_only_web_profiles },
    { "inv07_any_stop_clears_a_web_poll", inv07_any_stop_clears_a_web_poll },
    { "inv07_ble_disconnect_does_not_clear_a_web_poll", inv07_ble_disconnect_does_not_clear_a_web_poll },
    { "inv07_post_web_poll_goes_through_the_mailbox", inv07_post_web_poll_goes_through_the_mailbox },
    { "inv07_app_loss_finishes_transaction_within_1s", inv07_app_loss_finishes_transaction_within_1s },
    { "inv07_batch_one_request_runs_one_batch_and_polling_ends_by_itself", inv07_batch_one_request_runs_one_batch_and_polling_ends_by_itself },
    { "inv07_batch_every_new_request_starts_a_new_batch", inv07_batch_every_new_request_starts_a_new_batch },
    { "inv07_batch_limit_ends_a_batch_whose_poller_never_reports_done", inv07_batch_limit_ends_a_batch_whose_poller_never_reports_done },
    { "inv07_batch_every_stop_reason_clears_the_request", inv07_batch_every_stop_reason_clears_the_request },
    { "inv07_batch_ble_disconnect_ends_an_app_batch_but_not_a_web_batch", inv07_batch_ble_disconnect_ends_an_app_batch_but_not_a_web_batch },
    { "inv07_batch_web_request_needs_no_ble_app", inv07_batch_web_request_needs_no_ble_app },
    { "inv07_no_request_means_no_tx_at_any_voltage_silent_or_normal", inv07_no_request_means_no_tx_at_any_voltage_silent_or_normal },
    { "inv07_batch_13v2_neither_starts_nor_stops_anything", inv07_batch_13v2_neither_starts_nor_stops_anything },
    { "inv07_batch_11v0_stops_a_running_batch", inv07_batch_11v0_stops_a_running_batch },
    { "p10_off_ends_a_ble_batch_at_the_next_tick_without_drain", p10_off_ends_a_ble_batch_at_the_next_tick_without_drain },
    { "p10_off_with_a_request_in_flight_sends_nothing_more", p10_off_with_a_request_in_flight_sends_nothing_more },
    { "p10_link_loss_ends_a_ble_batch_at_once", p10_link_loss_ends_a_ble_batch_at_once },
    { "p10_ble_fault_code_batch_does_not_outlive_the_link", p10_ble_fault_code_batch_does_not_outlive_the_link },
    { "p10_lease_ends_a_silent_ble_batch", p10_lease_ends_a_silent_ble_batch },
    { "p10_writes_renew_the_lease_until_the_batch_bound", p10_writes_renew_the_lease_until_the_batch_bound },
    { "p10_web_batch_has_no_lease", p10_web_batch_has_no_lease },
    { "p10_web_start_takes_a_ble_batch_over", p10_web_start_takes_a_ble_batch_over },
    { "p10_unanswered_pending_request_is_withdrawn_by_the_lease", p10_unanswered_pending_request_is_withdrawn_by_the_lease },
    { "inv08_polling_stops_within_200ms", inv08_polling_stops_within_200ms },
    { "inv09_no_retry_storm_with_silent_ecu", inv09_no_retry_storm_with_silent_ecu },
    { "inv09_global_backoff_doubles_to_cap_and_resets", inv09_global_backoff_doubles_to_cap_and_resets },
    { "inv10_any_can_error_closes_gate_and_latches_fault", inv10_any_can_error_closes_gate_and_latches_fault },
    { "inv11_ble_inputs_cannot_create_bus_frames", inv11_ble_inputs_cannot_create_bus_frames },
    { "inv12_value_age_never_fresher", inv12_value_age_never_fresher },
    { "inv13_undervoltage_guard_hysteresis", inv13_undervoltage_guard_hysteresis },
    { "inv14_reset_closes_gate_and_zeroes_counter", inv14_reset_closes_gate_and_zeroes_counter },
    { "inv15_parked_polling_ends_after_t_park_cap", inv15_parked_polling_ends_after_t_park_cap },
    { "inv15_driving_or_charging_is_not_capped", inv15_driving_or_charging_is_not_capped },
    { "inv16_quiescent_current", inv16_quiescent_current },
    { "inv17_mock_flag_is_reported", inv17_mock_flag_is_reported },
    { "scenario_wake_up_matches_expect_state", scenario_wake_up_matches_expect_state },
    { "scenario_ble_link_loss_no_new_wait", scenario_ble_link_loss_no_new_wait },
};
const size_t cn_suite_inv_n = sizeof cn_suite_inv / sizeof cn_suite_inv[0];
