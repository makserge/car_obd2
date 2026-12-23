/* SPDX-License-Identifier: Apache-2.0 - passive car-awake detection */
#include <string.h>

#include "cn_car_awake.h"
#include "cn_mock_can.h"
#include "cn_test.h"

typedef struct {
    cn_car_awake_t a;
    uint32_t now;
} aw_t;

static void aw_init(aw_t *w)
{
    w->now = 5000;
    cn_car_awake_init(&w->a, &cn_mock_tables, w->now);
}

static void put(aw_t *w, uint32_t id, uint32_t n)
{
    for (uint32_t i = 0; i < n; i++) {
        cn_can_frame_t f;
        memset(&f, 0, sizeof f);
        f.id = id;
        f.len = 8;
        cn_car_awake_on_frame(&w->a, &f, w->now);
    }
}

/* one 100 ms step: tick first, then the frames of this step (same order as the FSM) */
static void step(aw_t *w, uint32_t foreign, uint16_t v12)
{
    w->now += 100u;
    cn_car_awake_tick(&w->a, w->now, v12);
    put(w, 0x200, foreign);
}

static void awake_wake_detect_threshold(void)
{
    aw_t w;
    aw_init(&w);
    put(&w, 0x200, 9);
    CN_ASSERT(!cn_car_awake_wake_detected(&w.a));
    put(&w, 0x201, 1);
    CN_ASSERT(cn_car_awake_wake_detected(&w.a));          /* R_WAKE = 10 in 500 ms */
    for (int i = 0; i < 6; i++) {
        step(&w, 0, 12500);
    }
    CN_ASSERT(!cn_car_awake_wake_detected(&w.a));         /* window moved on */
}

static void awake_own_frames_are_ignored(void)
{
    aw_t w;
    aw_init(&w);
    for (int i = 0; i < 100; i++) {
        w.now += 100u;
        cn_car_awake_tick(&w.a, w.now, 14200);
        put(&w, CN_MOCK_ECU0_RESP, 30);                   /* ECU responses */
        put(&w, CN_MOCK_ECU0_REQ, 10);                    /* echo of our requests */
        CN_ASSERT(!cn_car_awake_wake_detected(&w.a));
    }
    CN_ASSERT_EQ(cn_car_awake_rate_1s(&w.a), 0);
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&w.a), 0);
    CN_ASSERT(cn_car_awake_quiet_ms(&w.a, w.now) >= 9000u);
    CN_ASSERT(w.a.total_frames >= 4000u);                 /* they do count for bitrate confirmation */
}

static void awake_qualifies_after_30_seconds_not_before(void)
{
    aw_t w;
    aw_init(&w);
    uint32_t start = w.now;
    uint32_t t_q = 0;
    for (int i = 0; i < 600 && t_q == 0u; i++) {
        step(&w, 40, 14200);
        if (cn_car_awake_qualified(&w.a)) {
            t_q = w.now - start;
        }
    }
    CN_ASSERT(t_q >= 30000u);          /* can never beat 30 one-second windows */
    CN_ASSERT(t_q <= 36000u);          /* debounce 2 s + start-up second + alignment */
}

static uint32_t max_qualify(uint32_t fps_pattern_a, uint32_t fps_pattern_b, uint32_t b_every10)
{
    aw_t w;
    aw_init(&w);
    uint32_t mx = 0;
    for (int i = 0; i < 700; i++) {
        uint32_t n = (uint32_t)(i % 10) == 9u ? fps_pattern_b : fps_pattern_a;
        (void)b_every10;
        step(&w, n, 14200);
        if (cn_car_awake_qualify_s(&w.a) > mx) {
            mx = cn_car_awake_qualify_s(&w.a);
        }
    }
    return mx;
}

static void awake_rate_threshold_49_vs_50(void)
{
    CN_ASSERT_EQ(max_qualify(5, 4, 1), 0);                /* 49 frames per second: never awake */
    CN_ASSERT(max_qualify(5, 5, 1) >= 30u);               /* 50 per second: awake */
}

static void awake_dcdc_debounce_2s(void)
{
    aw_t w;
    aw_init(&w);
    for (int i = 0; i < 25; i++) {                        /* ticks at t0, t0+100 ... : ON keeps its 2 s debounce */
        cn_car_awake_tick(&w.a, w.now, 14100);
        CN_ASSERT_EQ(cn_car_awake_dcdc_on(&w.a), i >= 20);
        w.now += 100u;
    }
    /* between the thresholds (13.7..14.0 V): hold */
    for (int i = 0; i < 100; i++) {
        cn_car_awake_tick(&w.a, w.now, 13800);
        w.now += 100u;
        CN_ASSERT(cn_car_awake_dcdc_on(&w.a));
    }
    /* below 13.7 V: OFF at the very first sample (2026-12-04: no debounce, a locked car must stop every request at once) */
    cn_car_awake_tick(&w.a, w.now, 13600);
    CN_ASSERT(!cn_car_awake_dcdc_on(&w.a));
}

static void awake_dcdc_flapping_never_turns_on(void)
{
    aw_t w;
    aw_init(&w);
    for (int round = 0; round < 10; round++) {
        for (int i = 0; i < 15; i++) {                    /* 1.5 s high */
            cn_car_awake_tick(&w.a, w.now, 13500);
            w.now += 100u;
        }
        cn_car_awake_tick(&w.a, w.now, 12000);            /* one low sample resets the debounce */
        w.now += 100u;
        CN_ASSERT(!cn_car_awake_dcdc_on(&w.a));
    }
}

static void awake_v12_off_after_2s(void)
{
    aw_t w;
    aw_init(&w);
    for (int i = 0; i < 25; i++) {                        /* immediate since 2026-12-04 (name kept for the test list) */
        cn_car_awake_tick(&w.a, w.now, 13600);
        CN_ASSERT(cn_car_awake_v12_off(&w.a));
        w.now += 100u;
    }
    cn_car_awake_tick(&w.a, w.now, 13700);                /* exactly V_DCDC_OFF is not below */
    CN_ASSERT(!cn_car_awake_v12_off(&w.a));
}

/* 2026-12-04: the Li-ion 12 V battery of the ID.3 rests at 13.19..13.24 V with the car LOCKED (alarm after UDS reads on a locked car):
 * that level must never count as "DC/DC on", however long it stays and however busy the bus is */
static void awake_locked_rest_voltage_never_turns_dcdc_on(void)
{
    aw_t w;
    aw_init(&w);
    for (int i = 0; i < 1200; i++) {                      /* 2 minutes */
        cn_car_awake_tick(&w.a, w.now, (uint16_t)(13190u + (unsigned)(i % 5) * 12u));
        CN_ASSERT(!cn_car_awake_dcdc_on(&w.a));
        CN_ASSERT_EQ(cn_car_awake_qualify_s(&w.a), 0);
        w.now += 100u;
    }
    for (int i = 0; i < 30; i++) {                        /* awake voltage (14.7 V) still turns it on */
        cn_car_awake_tick(&w.a, w.now, 14700);
        w.now += 100u;
    }
    CN_ASSERT(cn_car_awake_dcdc_on(&w.a));
}

static void awake_rx_error_blocks_qualification_until_reset(void)
{
    aw_t w;
    aw_init(&w);
    for (int i = 0; i < 150; i++) {
        step(&w, 40, 14200);
    }
    CN_ASSERT(cn_car_awake_qualify_s(&w.a) >= 5u);
    cn_car_awake_on_rx_error(&w.a, w.now);
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&w.a), 0);
    CN_ASSERT(!cn_car_awake_bitrate_confirmed(&w.a));
    for (int i = 0; i < 600; i++) {
        step(&w, 40, 14200);
        CN_ASSERT_EQ(cn_car_awake_qualify_s(&w.a), 0);
    }
    cn_car_awake_init(&w.a, &cn_mock_tables, w.now);      /* reset (boot / CLEAR_FAULT) */
    for (int i = 0; i < 100; i++) {
        step(&w, 40, 14200);
    }
    CN_ASSERT(cn_car_awake_bitrate_confirmed(&w.a));
}

static void awake_bitrate_needs_100_frames(void)
{
    aw_t w;
    aw_init(&w);
    put(&w, 0x200, 99);
    CN_ASSERT(!cn_car_awake_bitrate_confirmed(&w.a));
    put(&w, 0x200, 1);
    CN_ASSERT(cn_car_awake_bitrate_confirmed(&w.a));
}

static void awake_one_second_gap_resets_counter(void)
{
    aw_t w;
    aw_init(&w);
    for (int i = 0; i < 200; i++) {
        step(&w, 40, 14200);
    }
    CN_ASSERT(cn_car_awake_qualify_s(&w.a) >= 10u);
    bool saw_zero = false;
    for (int i = 0; i < 10; i++) {                        /* exactly 1 s without a frame */
        step(&w, 0, 14200);
    }
    for (int i = 0; i < 30; i++) {
        step(&w, 40, 14200);
        if (cn_car_awake_qualify_s(&w.a) == 0u) {
            saw_zero = true;
        }
    }
    CN_ASSERT(saw_zero);
    CN_ASSERT(cn_car_awake_qualify_s(&w.a) <= 3u);
}

static void awake_low_voltage_second_does_not_reset_counter(void)
{
    aw_t w;
    aw_init(&w);
    for (int i = 0; i < 200; i++) {
        step(&w, 40, 14200);
    }
    uint32_t before = cn_car_awake_qualify_s(&w.a);
    CN_ASSERT(before >= 10u);
    /* 2026-12-04: the 12 V level is no qualification criterion any more (unreliable on the ID.3): 13.0 V, 12.0 V and even a
     * dead ADC (0 mV) with a healthy bus keep the counter running */
    uint16_t lvl[3] = { 13000, 12000, 0 };
    for (int k = 0; k < 3; k++) {
        uint32_t b = cn_car_awake_qualify_s(&w.a);
        for (int i = 0; i < 15; i++) {
            step(&w, 40, lvl[k]);
        }
        CN_ASSERT(cn_car_awake_qualify_s(&w.a) > b);
    }
}

static void awake_sleep_drop_detection(void)
{
    aw_t w;
    aw_init(&w);
    for (int i = 0; i < 200; i++) {
        step(&w, 40, 14200);
        CN_ASSERT(!cn_car_awake_sleep_drop(&w.a));        /* steady traffic: never */
    }
    int t_flag = -1;
    for (int i = 0; i < 40; i++) {
        step(&w, 10, 14200);                              /* 100 fps = 25 % of the median */
        if (t_flag < 0 && cn_car_awake_sleep_drop(&w.a)) {
            t_flag = i;
        }
    }
    CN_ASSERT(t_flag >= 10 && t_flag <= 30);              /* needs 1 s below 50 %, window fills over 1 s */
    for (int i = 0; i < 30; i++) {
        step(&w, 40, 14200);
    }
    CN_ASSERT(!cn_car_awake_sleep_drop(&w.a));            /* traffic back: indicator clears */
}

static void awake_sleep_drop_needs_a_real_baseline(void)
{
    aw_t w;
    aw_init(&w);
    for (int i = 0; i < 200; i++) {
        step(&w, 3, 14200);                               /* 30 fps: median below R_AWAKE */
    }
    for (int i = 0; i < 50; i++) {
        step(&w, 0, 14200);
        CN_ASSERT(!cn_car_awake_sleep_drop(&w.a));
    }
    aw_t v;
    aw_init(&v);
    for (int i = 0; i < 10; i++) {                        /* short history */
        step(&v, 40, 14200);
    }
    for (int i = 0; i < 30; i++) {
        step(&v, 0, 14200);
        CN_ASSERT(!cn_car_awake_sleep_drop(&v.a));
    }
}

static void awake_quiet_time_and_clock_gap(void)
{
    aw_t w;
    aw_init(&w);
    put(&w, 0x200, 1);
    CN_ASSERT_EQ(cn_car_awake_quiet_ms(&w.a, w.now + 1500u), 1500);
    for (int i = 0; i < 200; i++) {
        step(&w, 40, 14200);
    }
    CN_ASSERT(cn_car_awake_qualify_s(&w.a) > 0u);
    w.now += 5000u;                                       /* the caller stalled for 5 s */
    cn_car_awake_tick(&w.a, w.now, 14200);
    CN_ASSERT_EQ(cn_car_awake_qualify_s(&w.a), 0);        /* a stalled second is never credited */
}

/* ---- WP2: silent-bus mode (a car whose diagnostic bus carries no foreign frame until it is asked) ---- */

static void awake_silent_bus_default_is_off_and_changes_nothing(void)
{
    aw_t w;
    aw_init(&w);
    CN_ASSERT(!w.a.silent_bus);
    for (int i = 0; i < 400; i++) {                       /* 40 s at 14.2 V, not one foreign frame */
        step(&w, 0, 14200);
    }
    CN_ASSERT(cn_car_awake_dcdc_on(&w.a));
    CN_ASSERT(!cn_car_awake_qualified(&w.a));             /* the original rule: V12 alone never qualifies */
    CN_ASSERT(!cn_car_awake_wake_detected(&w.a));
    CN_ASSERT(cn_car_awake_quiet_ms(&w.a, w.now) > 30000u);
}

static void awake_silent_bus_qualifies_on_the_permit_alone(void)
{
    /* 2026-12-04: in silent-bus mode the awake signal is the user's permit; the 12 V level makes no difference at all */
    static const uint16_t lvl[4] = { 14700, 13200, 12000, 14200 };
    for (int k = 0; k < 4; k++) {
        aw_t w;
        aw_init(&w);
        cn_car_awake_set_silent_bus(&w.a, true);
        cn_car_awake_set_permit(&w.a, true);
        for (int i = 0; i < 100; i++) {                   /* 10 s: the 30 s counter is still counting ... */
            step(&w, 0, lvl[k]);
        }
        CN_ASSERT(cn_car_awake_wake_detected(&w.a));      /* the car counts as awake ... */
        CN_ASSERT_EQ(cn_car_awake_quiet_ms(&w.a, w.now), 0u); /* ... and a quiet bus is its normal state */
        CN_ASSERT(cn_car_awake_qualified(&w.a));          /* ... but the permit qualifies at once (a batch lasts 15 s at most) */
        CN_ASSERT(cn_car_awake_qualify_s(&w.a) < CN_T_QUALIFY_S);
        for (int i = 0; i < 260; i++) {
            step(&w, 0, lvl[k]);
        }
        CN_ASSERT(cn_car_awake_qualified(&w.a));
        CN_ASSERT(cn_car_awake_qualify_s(&w.a) >= CN_T_QUALIFY_S);
    }
}

static void awake_silent_bus_without_a_permit_stays_asleep(void)
{
    /* no permit: a perfect 14.2 V (DC/DC running) is worth nothing on a silent bus */
    aw_t w;
    aw_init(&w);
    cn_car_awake_set_silent_bus(&w.a, true);
    for (int i = 0; i < 600; i++) {
        step(&w, 0, 14200);
    }
    CN_ASSERT(!cn_car_awake_qualified(&w.a));
    CN_ASSERT(!cn_car_awake_wake_detected(&w.a));
    CN_ASSERT(cn_car_awake_quiet_ms(&w.a, w.now) > 30000u);
}

static void awake_silent_bus_loses_the_car_when_the_permit_is_taken_back(void)
{
    aw_t w;
    aw_init(&w);
    cn_car_awake_set_silent_bus(&w.a, true);
    cn_car_awake_set_permit(&w.a, true);
    for (int i = 0; i < 400; i++) {
        step(&w, 0, 14200);
    }
    CN_ASSERT(cn_car_awake_qualified(&w.a));
    for (int i = 0; i < 40; i++) {                        /* V12 sags to 12.0 V: nothing changes */
        step(&w, 0, 12000);
    }
    CN_ASSERT(cn_car_awake_qualified(&w.a));
    CN_ASSERT(cn_car_awake_wake_detected(&w.a));
    cn_car_awake_set_permit(&w.a, false);                 /* the permit goes (a stop took it back): within 1.1 s everything flips back */
    for (int i = 0; i < 12; i++) {
        step(&w, 0, 14200);
    }
    CN_ASSERT(!cn_car_awake_qualified(&w.a));
    CN_ASSERT(!cn_car_awake_wake_detected(&w.a));
    CN_ASSERT(cn_car_awake_quiet_ms(&w.a, w.now) > 0u);   /* the quiet clock is real again */
}

static void awake_silent_bus_rx_error_blocks_until_reset(void)
{
    aw_t w;
    aw_init(&w);
    cn_car_awake_set_silent_bus(&w.a, true);
    cn_car_awake_set_permit(&w.a, true);
    for (int i = 0; i < 400; i++) {
        step(&w, 0, 14200);
    }
    CN_ASSERT(cn_car_awake_qualified(&w.a));
    cn_car_awake_on_rx_error(&w.a, w.now);
    CN_ASSERT(!cn_car_awake_qualified(&w.a));
    for (int i = 0; i < 600; i++) {                       /* 60 s of perfect V12: an RX error since reset still blocks it */
        step(&w, 0, 14200);
    }
    CN_ASSERT(!cn_car_awake_qualified(&w.a));
    cn_car_awake_init(&w.a, &cn_mock_tables, w.now);      /* a reset clears the sticky error (and the mode: it must be set again) */
    CN_ASSERT(!w.a.silent_bus);
}

const cn_test_case_t cn_suite_awake[] = {
    { "awake_wake_detect_threshold", awake_wake_detect_threshold },
    { "inv05_awake_own_frames_are_ignored", awake_own_frames_are_ignored },
    { "awake_qualifies_after_30_seconds_not_before", awake_qualifies_after_30_seconds_not_before },
    { "awake_rate_threshold_49_vs_50", awake_rate_threshold_49_vs_50 },
    { "awake_dcdc_debounce_2s", awake_dcdc_debounce_2s },
    { "awake_locked_rest_voltage_never_turns_dcdc_on", awake_locked_rest_voltage_never_turns_dcdc_on },
    { "awake_dcdc_flapping_never_turns_on", awake_dcdc_flapping_never_turns_on },
    { "awake_v12_off_after_2s", awake_v12_off_after_2s },
    { "awake_rx_error_blocks_qualification_until_reset", awake_rx_error_blocks_qualification_until_reset },
    { "awake_bitrate_needs_100_frames", awake_bitrate_needs_100_frames },
    { "awake_one_second_gap_resets_counter", awake_one_second_gap_resets_counter },
    { "awake_low_voltage_second_does_not_reset_counter", awake_low_voltage_second_does_not_reset_counter },
    { "awake_sleep_drop_detection", awake_sleep_drop_detection },
    { "awake_sleep_drop_needs_a_real_baseline", awake_sleep_drop_needs_a_real_baseline },
    { "awake_quiet_time_and_clock_gap", awake_quiet_time_and_clock_gap },
    { "awake_silent_bus_default_is_off_and_changes_nothing", awake_silent_bus_default_is_off_and_changes_nothing },
    { "awake_silent_bus_qualifies_on_the_permit_alone", awake_silent_bus_qualifies_on_the_permit_alone },
    { "awake_silent_bus_without_a_permit_stays_asleep", awake_silent_bus_without_a_permit_stays_asleep },
    { "awake_silent_bus_loses_the_car_when_the_permit_is_taken_back", awake_silent_bus_loses_the_car_when_the_permit_is_taken_back },
    { "awake_silent_bus_rx_error_blocks_until_reset", awake_silent_bus_rx_error_blocks_until_reset },
};
const size_t cn_suite_awake_n = sizeof cn_suite_awake / sizeof cn_suite_awake[0];
