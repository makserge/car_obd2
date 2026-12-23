/* SPDX-License-Identifier: Apache-2.0
 * 2026-12-09f: the physical-wake rule for the BLE replace window (pure, no ESP-IDF). Lives in the HAL component because the wake fast path
 * (hal_esp32s3.c) and main.c both use it; the BLE component only receives the decision (ble_gatt_cfg_t.replace_wake_opens /
 * ble_gatt_open_replace_window) and stays free of the CAN side. */
#ifndef CN_VRISE_H
#define CN_VRISE_H

#include <stdbool.h>
#include <stdint.h>

/* ---- physical car wake for the replace window (2026-12-09f, review 09e B1') ----
 * The ID.3's 12 V battery RESTS at 13.2 V with the car locked (cn_config.h), so "V12 >= 13.0 V on a timer wake" is not a wake, and a Wi-Fi client
 * can cause timer wakes (POST /api/close -> deep sleep). What is physical is a RISE of V12 to the DC/DC level (about 15 V with the car on or
 * charging). Rule: the voltage must have been seen LOW (below CN_REPL_V_LOW_MV) since the last window opened (a latch, kept in RTC memory over
 * deep sleep), and then be at least CN_REPL_V_HIGH_MV (the core's DC/DC level CN_V_DCDC_ON_MV, 14.0 V; main.c checks the equality at compile
 * time). A web client has no way to move V12, so it cannot open the window by any chain. The levels have a gap (13.5 .. 14.0 V) so that noise
 * around one level never counts as a new rise. */
#define CN_REPL_V_LOW_MV   13500u
#define CN_REPL_V_HIGH_MV  14000u
#define CN_REPL_V_HOLD_MS  5000u      /* run-time edge: V12 must stay >= HIGH this long (a few seconds) */

/* wake-boot rule: a CAN wake (not in the car image), or a timer wake whose voltage was confirmed AND that is a physical rise (the fast path) */
static inline bool cn_replace_wake_rule(bool can_wake, bool timer_wake, bool hv_confirmed, bool rise_confirmed)
{
    return can_wake || (timer_wake && hv_confirmed && rise_confirmed);
}

/* fast-path step (one timer wake): *low_latch is the RTC-retained "V12 was low since the last window"; first_mv / last_mv are the first and the
 * confirming valid sample; returns true = this wake is a physical rise (the latch is consumed). A low sample sets the latch (for the next wake). */
static inline bool cn_vrise_wake_step(bool *low_latch, bool have_first, uint16_t first_mv, uint16_t last_mv, bool confirmed)
{
    if (confirmed && have_first && *low_latch && first_mv >= CN_REPL_V_HIGH_MV && last_mv >= CN_REPL_V_HIGH_MV) {
        *low_latch = false;
        return true;
    }
    /* 2026-12-09g (review 09f S-b): debounce, the first AND the last sample must be low (one low-biased reading while V12 is steadily high arms nothing) */
    if (have_first && first_mv < CN_REPL_V_LOW_MV && last_mv < CN_REPL_V_LOW_MV) {
        *low_latch = true;
    }
    return false;
}

/* run-time edge (adapter awake, e.g. held by the Wi-Fi AP): fed with V12 samples, fires once when V12 rises from low to >= HIGH and stays there
 * for CN_REPL_V_HOLD_MS. An invalid sample interrupts the hold, never sets the latch. */
typedef struct {
    bool low_seen;
    bool high;
    uint32_t high_since_ms;
    uint8_t low_run;                  /* 2026-12-09g (S-b): consecutive valid low samples; the latch is armed from CN_REPL_LOW_SAMPLES of them */
} cn_vrise_t;
#define CN_REPL_LOW_SAMPLES 3u

static inline void cn_vrise_init(cn_vrise_t *v, bool low_seen)
{
    v->low_seen = low_seen;
    v->high = false;
    v->high_since_ms = 0;
    v->low_run = 0;
}

static inline bool cn_vrise_step(cn_vrise_t *v, uint32_t now_ms, bool valid, uint16_t mv)
{
    if (!valid) {
        v->high = false;
        v->low_run = 0;
        return false;
    }
    if (mv < CN_REPL_V_LOW_MV) {
        if (v->low_run < 255u) {
            v->low_run++;
        }
        if (v->low_run >= CN_REPL_LOW_SAMPLES) {
            v->low_seen = true;                  /* 3 consecutive low samples (about 3 s): not a single glitch */
        }
        v->high = false;
        return false;
    }
    v->low_run = 0;
    if (mv < CN_REPL_V_HIGH_MV) {
        v->high = false;                        /* between the levels: no new low, and the hold starts over */
        return false;
    }
    if (!v->high) {
        v->high = true;
        v->high_since_ms = now_ms;
    }
    if (v->low_seen && (uint32_t)(now_ms - v->high_since_ms) >= CN_REPL_V_HOLD_MS) {
        v->low_seen = false;
        return true;
    }
    return false;
}

#endif
