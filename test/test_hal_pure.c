/* SPDX-License-Identifier: Apache-2.0
 * Host tests of the pure building blocks of the ESP32-S3 hardware layer (cn_hal_pure.h): the same header is compiled
 * into hal_esp32s3.c, so these tests cover the production logic. BLK-2, HIGH-2, MED-2, MED-3, HIGH-1. */
#include <string.h>

#include "cn_hal_pure.h"
#include "cn_test.h"

/* ---- BLK-2: a driver that behaves like IDF 5.5.5: on_rx_done once per frame, receive only PARSES the latched frame
 * and returns OK every time (it consumes nothing). The old callback looped "while (receive() == OK)" and never ended. */
typedef struct {
    cn_rx_parsed_t latched;
    uint32_t receive_calls;
} fake_drv_t;

static bool fake_parse(void *ctx, cn_rx_parsed_t *p)
{
    fake_drv_t *d = (fake_drv_t *)ctx;
    d->receive_calls++;
    *p = d->latched;
    return true;                         /* OK every time, like the real driver */
}

static bool failing_parse(void *ctx, cn_rx_parsed_t *p)
{
    (void)p;
    (*(uint32_t *)ctx)++;
    return false;
}

#define RN 1024u
static cn_can_frame_t ring_mem[RN];
static cn_rxring_t ring;

static void drv_deliver(fake_drv_t *d, uint32_t id, uint8_t b0)
{
    memset(&d->latched, 0, sizeof d->latched);
    d->latched.id = id;
    d->latched.dlc = 8;
    d->latched.data[0] = b0;
    uint32_t before = d->receive_calls;
    int calls = cn_rx_callback_step(&ring, fake_parse, d);
    CN_ASSERT_EQ(calls, 1);
    CN_ASSERT_EQ(d->receive_calls - before, 1);        /* exactly one receive per callback, never a loop */
}

static void blk2_receive_is_called_exactly_once_per_callback(void)
{
    fake_drv_t d;
    memset(&d, 0, sizeof d);
    cn_rxring_init(&ring, ring_mem, RN);
    drv_deliver(&d, 0x123, 7);
    CN_ASSERT_EQ(d.receive_calls, 1);
    cn_can_frame_t f = { 0 };
    CN_ASSERT(cn_rxring_pop(&ring, &f));
    CN_ASSERT_EQ(f.id, 0x123);
    CN_ASSERT_EQ(f.data[0], 7);
    CN_ASSERT(!cn_rxring_pop(&ring, &f));              /* ONE frame in the ring, not a ring full of copies */
}

static void blk2_thousand_frames_ring_count_matches(void)
{
    fake_drv_t d;
    memset(&d, 0, sizeof d);
    cn_rxring_init(&ring, ring_mem, RN);
    for (uint32_t i = 0; i < 1000u; i++) {
        drv_deliver(&d, 0x100u + (i & 0x3FFu), (uint8_t)i);
    }
    CN_ASSERT_EQ(d.receive_calls, 1000);
    uint32_t n = 0;
    cn_can_frame_t f = { 0 };
    while (cn_rxring_pop(&ring, &f)) {
        CN_ASSERT_EQ(f.id, 0x100u + (n & 0x3FFu));
        CN_ASSERT_EQ(f.data[0], (uint8_t)n);
        n++;
    }
    CN_ASSERT_EQ(n, 1000);
    CN_ASSERT_EQ(cn_rxring_dropped(&ring), 0);
}

static void blk2_failed_parse_pushes_nothing_and_still_returns(void)
{
    cn_rxring_init(&ring, ring_mem, RN);
    uint32_t calls = 0;
    CN_ASSERT_EQ(cn_rx_callback_step(&ring, failing_parse, &calls), 1);
    CN_ASSERT_EQ(calls, 1);
    cn_can_frame_t f = { 0 };
    CN_ASSERT(!cn_rxring_pop(&ring, &f));
}

/* ---- MED-2: overflow never overwrites, is counted, and is reported as an RX error (rate unknown = stop) */
static void med2_overflow_is_counted_and_oldest_frames_survive(void)
{
    cn_rxring_init(&ring, ring_mem, RN);
    uint8_t one[1];
    for (uint32_t i = 0; i < RN + 50u; i++) {
        one[0] = (uint8_t)i;
        (void)cn_rxring_push(&ring, i, false, 1, one);
    }
    CN_ASSERT_EQ(cn_rxring_dropped(&ring), 51);        /* capacity is n-1 */
    cn_can_frame_t f = { 0 };
    CN_ASSERT(cn_rxring_pop(&ring, &f));
    CN_ASSERT_EQ(f.id, 0);                             /* the oldest frame was NOT overwritten */
    uint32_t n = 1;
    while (cn_rxring_pop(&ring, &f)) {
        n++;
    }
    CN_ASSERT_EQ(n, RN - 1u);
    /* space again: pushes work, the drop counter keeps its value */
    CN_ASSERT(cn_rxring_push(&ring, 9, false, 0, NULL));
    CN_ASSERT_EQ(cn_rxring_dropped(&ring), 51);
}

static void med2_one_tick_budget_fits_a_busy_bus(void)
{
    /* 500 kbit/s, 8-byte standard frames, ~111 bits each: about 4500 frames/s = 450 per 100 ms; the owner drains up
     * to CN_RX_BUDGET_PER_TICK per tick and the ring holds 1023: a full-rate bus does not overflow it. */
    CN_ASSERT(CN_RX_BUDGET_PER_TICK >= 450u);
    CN_ASSERT(RN - 1u >= 2u * 450u);
}

static void med2_overflow_flag_maps_to_rx_error(void)
{
    cn_can_status_t st;
    memset(&st, 0, sizeof st);
    cn_errf_to_status(CN_ERRF_RX_OVERFLOW, &st);
    CN_ASSERT(st.rx_error);
    CN_ASSERT(!st.error_frame && !st.bus_off && !st.error_passive);
}

/* ---- MED-3: the flag word is taken with one exchange, a flag set after the take survives to the next one */
static void med3_flags_set_after_take_are_not_lost(void)
{
    cn_errflags_t e;
    atomic_init(&e, 0u);
    cn_errf_set(&e, CN_ERRF_RX_ERROR);
    cn_errf_set(&e, CN_ERRF_PASSIVE);
    unsigned a = cn_errf_take(&e);
    CN_ASSERT_EQ(a, CN_ERRF_RX_ERROR | CN_ERRF_PASSIVE);
    cn_errf_set(&e, CN_ERRF_BUS_OFF);                  /* "ISR on the other core" right after the take */
    unsigned b = cn_errf_take(&e);
    CN_ASSERT_EQ(b, CN_ERRF_BUS_OFF);
    CN_ASSERT_EQ(cn_errf_take(&e), 0);
}

static void med3_flags_map_to_status_fields(void)
{
    cn_can_status_t st;
    memset(&st, 0, sizeof st);
    cn_errf_to_status(CN_ERRF_ERROR_FRAME | CN_ERRF_BUS_OFF, &st);
    CN_ASSERT(st.error_frame && st.bus_off && !st.rx_error && !st.error_passive);
    cn_errf_to_status(CN_ERRF_PASSIVE, &st);
    CN_ASSERT(st.error_passive && !st.bus_off);
}

/* ---- HIGH-2: one static slot, a second transmit is REFUSED while the first is outstanding (never queued) */
static void high2_second_transmit_is_refused_while_busy(void)
{
    cn_txslot_t s;
    cn_txslot_init(&s);
    CN_ASSERT(cn_txslot_try_acquire(&s));
    CN_ASSERT(cn_txslot_busy(&s));
    CN_ASSERT(!cn_txslot_try_acquire(&s));
    CN_ASSERT(!cn_txslot_try_acquire(&s));
    CN_ASSERT_EQ(s.refused, 2);
    cn_txslot_release(&s);                             /* tx-done callback */
    CN_ASSERT(!cn_txslot_busy(&s));
    CN_ASSERT(cn_txslot_try_acquire(&s));
}

/* ---- HIGH-1: the wake fast path decision */
static cn_wake_cfg_t cfg_normal(void)
{
    return cn_wake_cfg_make(0u, 13000u, 300u, 200u, 500u);
}

/* feed samples every 50 ms; returns the first non-AGAIN result and the time it happened */
static cn_wake_fp_result_t run_fp(const cn_wake_cfg_t *c, const uint16_t *mv, unsigned n, uint32_t *t_out)
{
    cn_wake_fp_t s;
    cn_wake_fp_init(&s);
    uint32_t t = 0;
    for (unsigned i = 0; i < n; i++, t += 50u) {
        cn_wake_fp_result_t r = cn_wake_fp_step(c, &s, true, mv[i], t);
        if (r != CN_WAKE_FP_AGAIN) {
            *t_out = t;
            return r;
        }
    }
    *t_out = t;
    return CN_WAKE_FP_AGAIN;
}

static void high1_unknown_adc_stays_asleep(void)
{
    cn_wake_cfg_t c = cfg_normal();
    cn_wake_fp_t s;
    cn_wake_fp_init(&s);
    CN_ASSERT_EQ(cn_wake_fp_step(&c, &s, false, 14000, 0), CN_WAKE_FP_SLEEP);
    CN_ASSERT_EQ(cn_wake_fp_step(&c, &s, false, 0, 10), CN_WAKE_FP_SLEEP);
    /* a failure in the middle of a confirmation ends it */
    cn_wake_fp_init(&s);
    CN_ASSERT_EQ(cn_wake_fp_step(&c, &s, true, 13500, 0), CN_WAKE_FP_AGAIN);
    CN_ASSERT_EQ(cn_wake_fp_step(&c, &s, false, 13500, 50), CN_WAKE_FP_SLEEP);
}

static void high1_low_voltage_sleeps_at_the_first_sample(void)
{
    cn_wake_cfg_t c = cfg_normal();
    uint16_t mv[] = { 12400 };
    uint32_t t;
    CN_ASSERT_EQ(run_fp(&c, mv, 1, &t), CN_WAKE_FP_SLEEP);
    CN_ASSERT_EQ(t, 0);                                /* decided in the first sample: well inside ~100 ms */
    uint16_t just_below[] = { 12999 };
    CN_ASSERT_EQ(run_fp(&c, just_below, 1, &t), CN_WAKE_FP_SLEEP);
}

static void high1_confirm_takes_200_ms_then_wakes(void)
{
    cn_wake_cfg_t c = cfg_normal();
    uint16_t mv[] = { 13400, 13400, 13400, 13400, 13400, 13400 };
    uint32_t t;
    CN_ASSERT_EQ(run_fp(&c, mv, 4, &t), CN_WAKE_FP_AGAIN);   /* 0,50,100,150 ms: not yet */
    CN_ASSERT_EQ(run_fp(&c, mv, 6, &t), CN_WAKE_FP_WAKE);
    CN_ASSERT_EQ(t, 200);
}

static void high1_hysteresis_allows_a_small_dip_but_not_a_big_one(void)
{
    cn_wake_cfg_t c = cfg_normal();
    uint16_t dip_small[] = { 13400, 13000, 12750, 13300, 13300 };      /* 12.75 V >= 13.0 - 0.3 */
    uint32_t t;
    CN_ASSERT_EQ(run_fp(&c, dip_small, 5, &t), CN_WAKE_FP_WAKE);
    uint16_t dip_big[] = { 13400, 13300, 12600, 13300, 13300 };        /* 12.6 V < 12.7 V */
    CN_ASSERT_EQ(run_fp(&c, dip_big, 5, &t), CN_WAKE_FP_SLEEP);
}

static void high1_implausible_and_jumping_values_sleep(void)
{
    cn_wake_cfg_t c = cfg_normal();
    uint32_t t;
    uint16_t rail[] = { 18500, 18500, 18500, 18500, 18500 };
    CN_ASSERT_EQ(run_fp(&c, rail, 5, &t), CN_WAKE_FP_SLEEP);
    uint16_t low_rail[] = { 5000 };
    CN_ASSERT_EQ(run_fp(&c, low_rail, 1, &t), CN_WAKE_FP_SLEEP);
    uint16_t jump[] = { 13400, 15900, 15900, 15900, 15900 };            /* 2.5 V in 50 ms: not a battery */
    CN_ASSERT_EQ(run_fp(&c, jump, 5, &t), CN_WAKE_FP_SLEEP);
}

static void high1_latched_guard_needs_clear_level_and_500_ms(void)
{
    cn_wake_cfg_t c = cn_wake_cfg_make(1u, 13000u, 300u, 200u, 500u);
    CN_ASSERT_EQ(c.thr_on_mv, CN_V_UV_CLEAR_MV);
    CN_ASSERT_EQ(c.confirm_ms, 500);
    uint16_t low[] = { 12500, 12500 };
    uint32_t t;
    CN_ASSERT_EQ(run_fp(&c, low, 2, &t), CN_WAKE_FP_SLEEP);
    uint16_t ok[12];
    for (unsigned i = 0; i < 12; i++) {
        ok[i] = 12800;
    }
    CN_ASSERT_EQ(run_fp(&c, ok, 10, &t), CN_WAKE_FP_AGAIN);             /* 0..450 ms */
    CN_ASSERT_EQ(run_fp(&c, ok, 12, &t), CN_WAKE_FP_WAKE);
    CN_ASSERT_EQ(t, 500);
}

static void high1_unknown_guard_state_uses_the_strictest_of_both(void)
{
    cn_wake_cfg_t c = cn_wake_cfg_make(2u, 13000u, 300u, 200u, 500u);
    CN_ASSERT_EQ(c.thr_on_mv, 13000);
    CN_ASSERT_EQ(c.confirm_ms, 500);
    cn_wake_cfg_t d = cn_wake_cfg_make(2u, 12000u, 300u, 200u, 500u);
    CN_ASSERT_EQ(d.thr_on_mv, CN_V_UV_CLEAR_MV);
}

static void high1_average_current_formula(void)
{
    /* 10 s period, 250 ms at 30 mA over a 10 uA sleep floor: 10 + 0.025 * 29990 = 759.75 uA */
    double i = cn_wake_avg_current_ua(10.0, 30000.0, 250.0, 10.0);
    CN_ASSERT(i > 759.0 && i < 760.5);
    /* the old 2 s full boot (300 ms boot + 300 ms confirm at 40 mA) is far above 1 mA */
    CN_ASSERT(cn_wake_avg_current_ua(10.0, 40000.0, 600.0, 2.0) > 3000.0);
    /* period 60 s: the same fast path costs about 1/6 */
    CN_ASSERT(cn_wake_avg_current_ua(10.0, 30000.0, 250.0, 60.0) < 140.0);
}

/* 2026-12-03: the listen-only errata artifact (CONFIG_TWAI_ERRATA_FIX_LISTEN_ONLY_DOM starts a listen-only node with
 * REC = 128, so the driver says ERROR_PASSIVE on a healthy bus). Listen-only + errata fix: ignored. NORMAL: a real
 * error passive, still reported (INV-10). Bus-off is always reported. */
static cn_can_frame_t cap_frame(uint32_t id, bool ext, uint8_t b2)
{
    cn_can_frame_t f;
    memset(&f, 0, sizeof f);
    f.id = id; f.ext = ext; f.len = 8; f.data[2] = b2;
    return f;
}

static void capture_new_id_then_changes_are_rate_limited_watched_ids_are_not(void)
{
    static cn_cap_t c;
    memset(&c, 0, sizeof c);
    const cn_cap_ent_t *e = NULL;
    cn_can_frame_t a = cap_frame(0x123u, false, 0u);
    CN_ASSERT_EQ(cn_cap_feed(&c, &a, 1000u, &e), CN_CAP_NEW);
    CN_ASSERT(e != NULL && e->count == 1u);
    CN_ASSERT_EQ(cn_cap_feed(&c, &a, 1010u, &e), CN_CAP_NONE);          /* same data: silent */
    a.data[2] = 1u;
    CN_ASSERT_EQ(cn_cap_feed(&c, &a, 1100u, &e), CN_CAP_NONE);          /* changed, but within 1 s of the last line */
    a.data[2] = 2u;
    CN_ASSERT_EQ(cn_cap_feed(&c, &a, 2100u, &e), CN_CAP_CHANGED);       /* a second later: shown */
    CN_ASSERT_EQ(e->data[2], 2u);
    /* the same number as 29-bit id is another entry */
    cn_can_frame_t x = cap_frame(0x123u, true, 0u);
    CN_ASSERT_EQ(cn_cap_feed(&c, &x, 2200u, &e), CN_CAP_NEW);
    CN_ASSERT_EQ(c.ids, 2u);
    /* watched ids (0x583 locking, 0x3C0 ignition, 0x3D0 door) show every change at once */
    cn_can_frame_t z = cap_frame(0x583u, false, 0u);
    CN_ASSERT_EQ(cn_cap_feed(&c, &z, 3000u, &e), CN_CAP_NEW);
    z.data[2] = 0x03u;
    CN_ASSERT_EQ(cn_cap_feed(&c, &z, 3001u, &e), CN_CAP_CHANGED);
    CN_ASSERT_EQ(cn_cap_bit(e->data, 16), 1u);                          /* ZV_verriegelt_intern_ist */
    CN_ASSERT_EQ(cn_cap_bit(e->data, 17), 1u);                          /* ZV_verriegelt_extern_ist */
    z.data[2] = 0x00u;
    CN_ASSERT_EQ(cn_cap_feed(&c, &z, 3002u, &e), CN_CAP_CHANGED);
    CN_ASSERT_EQ(cn_cap_bit(e->data, 17), 0u);
    CN_ASSERT(!cn_cap_watched(0x583u, true));                           /* only the 11-bit id is watched */
}

static void capture_table_is_bounded_and_the_summary_counts_frames(void)
{
    static cn_cap_t c;
    memset(&c, 0, sizeof c);
    const cn_cap_ent_t *e = NULL;
    for (uint32_t i = 0; i < CN_CAP_MAX + 10u; i++) {
        cn_can_frame_t f = cap_frame(0x200u + i, false, 0u);
        (void)cn_cap_feed(&c, &f, 100u, &e);
    }
    CN_ASSERT_EQ(c.ids, CN_CAP_MAX);
    CN_ASSERT_EQ(c.lost_ids, 10u);                                      /* counted, never silent, never an overwrite */
    uint32_t frames = 0;
    CN_ASSERT(!cn_cap_summary_due(&c, 5000u, 10000u, &frames));
    CN_ASSERT(cn_cap_summary_due(&c, 10000u, 10000u, &frames));
    CN_ASSERT_EQ(frames, CN_CAP_MAX + 10u);
    CN_ASSERT(!cn_cap_summary_due(&c, 10100u, 10000u, &frames));        /* the window restarted */
}

static void errata_listen_only_passive_is_ignored_normal_is_not(void)
{
    CN_ASSERT(cn_twai_lo_artifact(true, true));
    CN_ASSERT(!cn_twai_lo_artifact(true, false));
    CN_ASSERT(!cn_twai_lo_artifact(false, true));          /* without the fix the passive state would be real */
    CN_ASSERT(!cn_twai_lo_artifact(false, false));

    cn_can_status_t st;
    memset(&st, 0, sizeof st);
    cn_twai_state_to_status(CN_TWAI_ST_PASSIVE, 0, 128, true, &st);
    CN_ASSERT(!st.error_passive);
    CN_ASSERT(!st.bus_off);
    CN_ASSERT_EQ(st.rec, 0);
    memset(&st, 0, sizeof st);
    cn_twai_state_to_status(CN_TWAI_ST_PASSIVE, 0, 128, false, &st);
    CN_ASSERT(st.error_passive);
    CN_ASSERT_EQ(st.rec, 128);
    memset(&st, 0, sizeof st);
    cn_twai_state_to_status(CN_TWAI_ST_PASSIVE, 3, 300, true, &st);
    CN_ASSERT(!st.error_passive);
    CN_ASSERT_EQ(st.rec, 255);                             /* only the exact artifact is hidden; clamped as before */
    CN_ASSERT_EQ(st.tec, 3);
    memset(&st, 0, sizeof st);
    cn_twai_state_to_status(CN_TWAI_ST_BUS_OFF, 256, 0, true, &st);
    CN_ASSERT(st.bus_off);
    CN_ASSERT_EQ(st.tec, 255);
    memset(&st, 0, sizeof st);
    st.error_passive = true;                               /* an event flag already set is never cleared */
    cn_twai_state_to_status(CN_TWAI_ST_OK, 0, 0, true, &st);
    CN_ASSERT(st.error_passive);

    CN_ASSERT_EQ(cn_twai_state_errf(CN_TWAI_ST_PASSIVE, true), 0u);
    CN_ASSERT_EQ(cn_twai_state_errf(CN_TWAI_ST_PASSIVE, false), CN_ERRF_PASSIVE);
    CN_ASSERT_EQ(cn_twai_state_errf(CN_TWAI_ST_BUS_OFF, true), CN_ERRF_BUS_OFF);
    CN_ASSERT_EQ(cn_twai_state_errf(CN_TWAI_ST_BUS_OFF, false), CN_ERRF_BUS_OFF);
    CN_ASSERT_EQ(cn_twai_state_errf(CN_TWAI_ST_OK, false), 0u);
}

/* 2026-12-10h: the RX wake. The receive interrupt asks cn_rxwake_on_frame after every push; the owner task arms it only while a request is
 * outstanding. Not armed: no wake. Armed: wake. The ring content is the same either way. */
static void rxwake_decision_is_false_when_not_armed_true_when_armed(void)
{
    cn_can_frame_t q[8];
    cn_rxring_t ring_a, ring_b;
    cn_rxring_init(&ring_a, q, 8);
    cn_can_frame_t q2[8];
    cn_rxring_init(&ring_b, q2, 8);
    cn_rxwake_t w;
    cn_rxwake_init(&w);
    const uint8_t one[8] = { 0x10, 0x08, 0x62, 0x1E, 0x3D, 0x00, 0x02, 0x4C };
    CN_ASSERT(!cn_rxwake_on_frame(&w));                               /* not armed: passive listening never wakes the task */
    (void)cn_rxring_push(&ring_a, 0x17FE007Bu, true, 8, one);
    CN_ASSERT(cn_rxring_pending(&ring_a));
    (void)cn_rxwake_arm(&w, true);
    CN_ASSERT(cn_rxwake_on_frame(&w));                                /* armed: the owner task is woken */
    (void)cn_rxring_push(&ring_b, 0x17FE007Bu, true, 8, one);
    cn_can_frame_t fa, fb;
    CN_ASSERT(cn_rxring_pop(&ring_a, &fa) && cn_rxring_pop(&ring_b, &fb));
    CN_ASSERT(fa.id == fb.id && fa.ext == fb.ext && fa.len == fb.len && memcmp(fa.data, fb.data, 8) == 0);   /* same ring content */
    CN_ASSERT(!cn_rxring_pending(&ring_a));
    CN_ASSERT(cn_rxwake_arm(&w, false));                              /* returns the previous value ... */
    CN_ASSERT(!cn_rxwake_on_frame(&w));                               /* ... and disarming really disarms (a request is no longer outstanding) */
    CN_ASSERT(!cn_rxwake_arm(&w, false));
}

const cn_test_case_t cn_suite_hal_pure[] = {
    { "blk2_receive_is_called_exactly_once_per_callback", blk2_receive_is_called_exactly_once_per_callback },
    { "blk2_thousand_frames_ring_count_matches", blk2_thousand_frames_ring_count_matches },
    { "blk2_failed_parse_pushes_nothing_and_still_returns", blk2_failed_parse_pushes_nothing_and_still_returns },
    { "med2_overflow_is_counted_and_oldest_frames_survive", med2_overflow_is_counted_and_oldest_frames_survive },
    { "med2_one_tick_budget_fits_a_busy_bus", med2_one_tick_budget_fits_a_busy_bus },
    { "med2_overflow_flag_maps_to_rx_error", med2_overflow_flag_maps_to_rx_error },
    { "med3_flags_set_after_take_are_not_lost", med3_flags_set_after_take_are_not_lost },
    { "med3_flags_map_to_status_fields", med3_flags_map_to_status_fields },
    { "high2_second_transmit_is_refused_while_busy", high2_second_transmit_is_refused_while_busy },
    { "rxwake_decision_is_false_when_not_armed_true_when_armed", rxwake_decision_is_false_when_not_armed_true_when_armed },
    { "high1_unknown_adc_stays_asleep", high1_unknown_adc_stays_asleep },
    { "high1_low_voltage_sleeps_at_the_first_sample", high1_low_voltage_sleeps_at_the_first_sample },
    { "high1_confirm_takes_200_ms_then_wakes", high1_confirm_takes_200_ms_then_wakes },
    { "high1_hysteresis_allows_a_small_dip_but_not_a_big_one", high1_hysteresis_allows_a_small_dip_but_not_a_big_one },
    { "high1_implausible_and_jumping_values_sleep", high1_implausible_and_jumping_values_sleep },
    { "high1_latched_guard_needs_clear_level_and_500_ms", high1_latched_guard_needs_clear_level_and_500_ms },
    { "high1_unknown_guard_state_uses_the_strictest_of_both", high1_unknown_guard_state_uses_the_strictest_of_both },
    { "high1_average_current_formula", high1_average_current_formula },
    { "errata_listen_only_passive_is_ignored_normal_is_not", errata_listen_only_passive_is_ignored_normal_is_not },
    { "capture_new_id_then_changes_are_rate_limited_watched_ids_are_not", capture_new_id_then_changes_are_rate_limited_watched_ids_are_not },
    { "capture_table_is_bounded_and_the_summary_counts_frames", capture_table_is_bounded_and_the_summary_counts_frames },
};
const size_t cn_suite_hal_pure_n = sizeof cn_suite_hal_pure / sizeof cn_suite_hal_pure[0];
