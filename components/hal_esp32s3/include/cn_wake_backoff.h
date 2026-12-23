/* SPDX-License-Identifier: Apache-2.0
 * MED-C: poll back-off of the voltage-poll wake (pure, header-only, host-tested in test/test_backoff.c).
 *
 * Problem: with V12 >= 13.0 V on a silent OBD bus (surface charge after a drive, a 12 V maintainer, a charger) every
 * 10 s fast path confirms the voltage and a full wake follows, so the adapter is awake almost all the time.
 *
 * Rule: a "quiet full wake" is a confirmed voltage wake that saw NO frame at all and never had a bonded phone.
 *   - After N (default 3) consecutive quiet full wakes the poll period doubles with every further quiet full wake,
 *     up to max_s (Kconfig, default 600 s):  base, base, base, 2*base, 4*base, ... max.
 *   - The back-off is reset to the base period when a wake shows bus activity or a phone connects (wake end), and when
 *     the 12 V voltage steps by more than step_mv between two fast-path samples (the DC/DC switching on, a charger
 *     appearing or disconnecting), also by an UNCONFIRMED fast-path sample, so the next sleep is short again.
 *   - Any other wake (not a confirmed timer wake: power-on, CAN wake) resets it too.
 * The state is 4 bytes and lives in the sealed RTC block (the fast path has no NVS). The fast path itself stays
 * ADC-only: it only calls cn_wbo_on_voltage() and cn_wbo_period_s(). */
#ifndef CN_WAKE_BACKOFF_H
#define CN_WAKE_BACKOFF_H

#include <stdbool.h>
#include <stdint.h>

typedef struct {
    uint32_t base_s;            /* poll period without back-off */
    uint32_t max_s;             /* upper bound of the backed-off period (>= base_s, else base_s) */
    uint8_t n_quiet;            /* consecutive quiet full wakes before the first doubling (>= 1) */
    uint16_t step_mv;           /* voltage step that resets the back-off */
} cn_wbo_cfg_t;

typedef struct {
    uint8_t quiet_wakes;        /* consecutive quiet full wakes, saturating at 255 */
    bool have_ref;
    uint16_t ref_mv;            /* last plausible fast-path voltage sample */
} cn_wbo_t;

static inline cn_wbo_cfg_t cn_wbo_cfg_make(uint32_t base_s, uint32_t max_s, uint8_t n_quiet, uint16_t step_mv)
{
    cn_wbo_cfg_t c;
    c.base_s = base_s;
    c.max_s = max_s < base_s ? base_s : max_s;
    c.n_quiet = n_quiet == 0u ? 1u : n_quiet;
    c.step_mv = step_mv;
    return c;
}

static inline void cn_wbo_init(cn_wbo_t *s)
{
    s->quiet_wakes = 0;
    s->have_ref = false;
    s->ref_mv = 0;
}

/* back-off level: 0 = base period; every quiet full wake from the n_quiet-th on adds one doubling */
static inline uint8_t cn_wbo_level(const cn_wbo_cfg_t *c, const cn_wbo_t *s)
{
    return s->quiet_wakes >= c->n_quiet ? (uint8_t)(s->quiet_wakes - c->n_quiet + 1u) : 0u;
}

/* the poll period to use for the next sleep */
static inline uint32_t cn_wbo_period_s(const cn_wbo_cfg_t *c, const cn_wbo_t *s)
{
    uint32_t p = c->base_s;
    uint8_t lvl = cn_wbo_level(c, s);
    for (uint8_t i = 0; i < lvl && p < c->max_s; i++) {
        p = p > c->max_s / 2u ? c->max_s : p * 2u;
    }
    return p > c->max_s ? c->max_s : p;
}

/* fast-path sample (plausible values only). Returns true when the step reset the back-off. */
static inline bool cn_wbo_on_voltage(const cn_wbo_cfg_t *c, cn_wbo_t *s, uint16_t mv)
{
    bool reset = false;
    if (s->have_ref) {
        uint16_t d = mv > s->ref_mv ? (uint16_t)(mv - s->ref_mv) : (uint16_t)(s->ref_mv - mv);
        if (d > c->step_mv) {
            s->quiet_wakes = 0;
            reset = true;
        }
    }
    s->have_ref = true;
    s->ref_mv = mv;
    return reset;
}

/* end of an awake period (right before deep sleep) */
static inline void cn_wbo_on_wake_end(cn_wbo_t *s, bool confirmed_timer_wake, uint32_t foreign_frames, bool phone_bonded)
{
    bool quiet = confirmed_timer_wake && foreign_frames == 0u && !phone_bonded;
    if (!quiet) {
        s->quiet_wakes = 0;
    } else if (s->quiet_wakes < 255u) {
        s->quiet_wakes++;
    }
}

#endif
