/* SPDX-License-Identifier: Apache-2.0
 * 2026-12-14 (10r): the car_locked_or_sleeping gate. Pure logic, no hardware, never transmits.
 *
 * The lock of the car is not visible on the OBD CAN bus; the only passive signal is the adapter's own 12 V level
 * (about 14.6..15.0 V awake, about 13.2 V within 5..10 s after a lock, 12.2..12.7 V after minutes). The gate uses it as a BLOCK
 * only, never as a permission: a request needs the owner's permit AND an open gate, and the gate never opens a request by itself.
 *
 * Blocked (all requests refused, a running batch stopped at once) while ANY of:
 *   - no valid 12 V reading (no sample yet, ADC fault): fail closed;
 *   - the reading is below CN_LOCK_V_BLOCK_MV;
 *   - the reading fell by more than CN_LOCK_FALL_MV within CN_LOCK_FALL_WINDOW_MS from the last reading at or above CN_LOCK_V_CLEAR_MV;
 *   - the latch set by one of the above is not cleared yet: it clears only after CN_LOCK_CLEAR_HOLD_MS of readings at or
 *     above CN_LOCK_V_CLEAR_MV (the band between the two levels keeps the last decision).
 * Charging exception: the 12 V block (low / fall / latch) is bypassed while fresh evidence of AC charging exists: the derived
 * CHARGE_POWER read by the poller is at least CN_LOCK_CHG_MIN_W and was received within CN_LOCK_CHG_FRESH_MS. A later read
 * below the minimum withdraws the evidence at once. The bypass never covers a missing 12 V reading. */
#ifndef CN_LOCKGATE_H
#define CN_LOCKGATE_H

#include <stdbool.h>
#include <stdint.h>

#include "cn_config.h"

#define CN_LG_OPEN        0u    /* not blocked */
#define CN_LG_LOW         1u    /* 12 V below CN_LOCK_V_BLOCK_MV */
#define CN_LG_FALL        2u    /* fell by more than CN_LOCK_FALL_MV, or latched and not yet recovered */
#define CN_LG_NO_READING  3u    /* no valid 12 V reading: fail closed */

typedef struct {
    bool no_reading;            /* the last update had no valid reading (also true before the first update) */
    bool low;                   /* the last valid reading was below the block level */
    bool latched;               /* set by low / fall / no reading, cleared by the recovery hold */
    bool have_hi;               /* a reading >= CN_LOCK_V_CLEAR_MV was seen */
    uint16_t hi_mv;
    uint32_t hi_ms;
    bool ok_cand;               /* recovery hold running */
    uint32_t ok_since;
    bool chg_have;              /* charging evidence input (cn_lockgate_set_charge_power) */
    uint32_t chg_power_w;
    uint32_t chg_rx_ms;
} cn_lockgate_t;

void cn_lockgate_init(cn_lockgate_t *g);
/* every evaluation (100 ms): v12_mv 0 or valid == false means "no reading" */
void cn_lockgate_update(cn_lockgate_t *g, uint32_t now, uint16_t v12_mv, bool valid);
/* the newest derived charge power read by the poller (valid = a good value exists), power_w >= 0, rx_ms = bus receive time of it */
void cn_lockgate_set_charge_power(cn_lockgate_t *g, bool valid, uint32_t power_w, uint32_t rx_ms);
bool cn_lockgate_charge_evidence(const cn_lockgate_t *g, uint32_t now);
/* CN_LG_OPEN or the reason; the bypass is applied here */
uint8_t cn_lockgate_state(const cn_lockgate_t *g, uint32_t now);

#endif
