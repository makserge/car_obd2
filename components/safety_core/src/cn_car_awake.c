/* SPDX-License-Identifier: Apache-2.0 */
#include "cn_car_awake.h"

#include <string.h>

static uint16_t sat_add(uint16_t a, uint16_t b)
{
    uint32_t s = (uint32_t)a + (uint32_t)b;
    return s > 0xFFFFu ? 0xFFFFu : (uint16_t)s;
}

uint16_t cn_car_awake_rate_1s(const cn_car_awake_t *a)
{
    uint16_t s = 0;
    for (uint8_t i = 0; i < CN_AW_NBUCKETS; i++) {
        s = sat_add(s, a->closed[i]);
    }
    return s;
}

static void close_bucket(cn_car_awake_t *a)
{
    a->closed[a->closed_idx] = a->cur;
    a->closed_idx = (uint8_t)((a->closed_idx + 1u) % CN_AW_NBUCKETS);
    a->cur = 0;
    uint16_t r = cn_car_awake_rate_1s(a);
    a->hist[a->hist_idx] = r;
    a->hist_idx = (uint8_t)((a->hist_idx + 1u) % CN_AW_HIST);
    if (a->hist_n < CN_AW_HIST) {
        a->hist_n++;
    }
    if (r < a->sec_min_rate) {
        a->sec_min_rate = r;
    }
}

static void advance(cn_car_awake_t *a, uint32_t now)
{
    uint32_t el = now - a->bucket_start;
    if (el < 100u) {
        return;
    }
    uint32_t n = el / 100u;
    uint32_t loops = n > CN_AW_HIST ? CN_AW_HIST : n;
    for (uint32_t i = 0; i < loops; i++) {
        close_bucket(a);
    }
    a->bucket_start = now - (el % 100u);
}

void cn_car_awake_init(cn_car_awake_t *a, const cn_tables_t *t, uint32_t now)
{
    memset(a, 0, sizeof *a);
    a->tbl = t;
    a->bucket_start = now;
    a->sec_start = now;
    a->last_foreign_ms = now;       /* quiet since start */
    a->sec_min_rate = 0xFFFFu;
}

void cn_car_awake_on_frame(cn_car_awake_t *a, const cn_can_frame_t *f, uint32_t now)
{
    advance(a, now);
    if (a->total_frames != 0xFFFFFFFFu) {
        a->total_frames++;
    }
    if (cn_tables_is_own_id(a->tbl, f->id, f->ext)) {
        return;                     /* own request echo or ECU response: never counts (INV-5) */
    }
    a->cur = sat_add(a->cur, 1u);
    a->last_foreign_ms = now;
}

void cn_car_awake_on_rx_error(cn_car_awake_t *a, uint32_t now)
{
    (void)now;
    a->rx_error_sticky = true;
    a->qualify_s = 0;
}

bool cn_car_awake_bitrate_confirmed(const cn_car_awake_t *a)
{
    return !a->rx_error_sticky && a->total_frames >= CN_BITRATE_CONFIRM_FRAMES;
}

static uint16_t median(const cn_car_awake_t *a)
{
    uint16_t tmp[CN_AW_HIST];
    uint8_t n = a->hist_n;
    for (uint8_t i = 0; i < n; i++) {
        uint16_t v = a->hist[i];
        uint8_t j = i;
        while (j > 0u && tmp[j - 1u] > v) {
            tmp[j] = tmp[j - 1u];
            j--;
        }
        tmp[j] = v;
    }
    return n == 0u ? 0u : tmp[n / 2u];
}

void cn_car_awake_tick(cn_car_awake_t *a, uint32_t now, uint16_t v12_mv)
{
    advance(a, now);

    /* DC/DC debounce (2 s) */
    if (!a->dcdc_on) {
        a->off_cand = false;
        if (v12_mv >= CN_V_DCDC_ON_MV) {
            if (!a->on_cand) {
                a->on_cand = true;
                a->on_since = now;
            } else if ((uint32_t)(now - a->on_since) >= CN_DCDC_DEBOUNCE_MS) {
                a->dcdc_on = true;
                a->on_cand = false;
            }
        } else {
            a->on_cand = false;
        }
    } else {
        a->on_cand = false;
        /* 2026-12-04: OFF is immediate (no debounce): a locked car lets the 12 V fall through this level, and every CAN request
         * must stop with the first sample below it. The ON side keeps its debounce. */
        if (v12_mv < CN_V_DCDC_OFF_MV) {
            a->dcdc_on = false;
        }
        a->off_cand = false;
    }

    /* V12 below DCDC_OFF for 2 s (stop condition input; independent of dcdc_on) */
    if (v12_mv < CN_V_DCDC_OFF_MV) {
        if (!a->low_cand) {
            a->low_cand = true;
            a->low_since = now;
        }
        a->v12_off = true;          /* 2026-12-04: immediate, see above */
    } else {
        a->low_cand = false;
        a->v12_off = false;
    }

    /* one-second qualification (spec 4.2): every second must pass ALL tests, else counter = 0 */
    uint32_t el = now - a->sec_start;
    if (el >= 2000u) {
        a->qualify_s = 0;           /* we were not called for a whole second: do not credit it */
        a->sec_start = now;
        a->sec_min_rate = 0xFFFFu;
    } else if (el >= 1000u) {
        uint16_t minr = a->sec_min_rate;
        uint16_t cur = cn_car_awake_rate_1s(a);
        if (cur < minr) {
            minr = cur;
        }
        bool traffic_ok = (minr >= CN_R_AWAKE && cn_car_awake_bitrate_confirmed(a)) ||
                          (a->silent_bus && a->permit && !a->rx_error_sticky);   /* silent bus: the user's permit alone, but never after an RX error */
        bool ok = traffic_ok;                                                  /* 2026-12-04: no 12 V criterion (unreliable on the ID.3) */
        if (ok) {
            if (a->qualify_s < 0xFFFFFFFFu) {
                a->qualify_s++;
            }
        } else {
            a->qualify_s = 0;
        }
        a->sec_start += 1000u;
        a->sec_min_rate = 0xFFFFu;
    }

    /* SLEEP_DROP: rate < 50 % of the rolling 10 s median for 1 s */
    bool cond = false;
    if (a->hist_n >= CN_SLEEP_DROP_MIN_HIST) {
        uint16_t med = median(a);
        uint32_t rate = cn_car_awake_rate_1s(a);
        cond = med >= CN_R_AWAKE && (rate * 2u) < (uint32_t)med;
    }
    if (cond) {
        if (!a->drop_cand) {
            a->drop_cand = true;
            a->drop_since = now;
        }
        if ((uint32_t)(now - a->drop_since) >= CN_SLEEP_DROP_HOLD_MS) {
            a->sleep_drop = true;
        }
    } else {
        a->drop_cand = false;
        a->sleep_drop = false;
    }
}

uint32_t cn_car_awake_qualify_s(const cn_car_awake_t *a) { return a->qualify_s; }
bool cn_car_awake_qualified(const cn_car_awake_t *a)
{
    /* silent bus (the car): the user's permit alone qualifies (no 30 s wait: a batch lasts 15 s at most), never after an RX error */
    return a->qualify_s >= CN_T_QUALIFY_S || (a->silent_bus && a->permit && !a->rx_error_sticky);
}

bool cn_car_awake_wake_detected(const cn_car_awake_t *a)
{
    uint32_t s = a->cur;
    for (uint8_t k = 1; k <= CN_WAKE_WINDOW_MS / 100u; k++) {
        uint8_t idx = (uint8_t)((a->closed_idx + CN_AW_NBUCKETS - k) % CN_AW_NBUCKETS);
        s += a->closed[idx];
    }
    return s >= CN_R_WAKE || (a->silent_bus && a->permit);
}

uint32_t cn_car_awake_quiet_ms(const cn_car_awake_t *a, uint32_t now)
{
    if (a->silent_bus && a->permit) {
        return 0u;                  /* silent-bus mode: while polling is permitted a quiet bus is the car's normal state */
    }
    return now - a->last_foreign_ms;
}
bool cn_car_awake_dcdc_on(const cn_car_awake_t *a) { return a->dcdc_on; }
void cn_car_awake_set_permit(cn_car_awake_t *a, bool on) { a->permit = on; }
bool cn_car_awake_v12_off(const cn_car_awake_t *a) { return a->v12_off; }
bool cn_car_awake_sleep_drop(const cn_car_awake_t *a) { return a->sleep_drop; }

void cn_car_awake_set_silent_bus(cn_car_awake_t *a, bool on)
{
    a->silent_bus = on;
}

void cn_car_awake_reset_qualify(cn_car_awake_t *a, uint32_t now)
{
    a->qualify_s = 0;
    a->sec_start = now;
    a->sec_min_rate = 0xFFFFu;
}
