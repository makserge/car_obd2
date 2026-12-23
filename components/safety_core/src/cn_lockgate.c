/* SPDX-License-Identifier: Apache-2.0 */
#include "cn_lockgate.h"

#include <string.h>

void cn_lockgate_init(cn_lockgate_t *g)
{
    memset(g, 0, sizeof *g);
    g->no_reading = true;       /* closed until the first valid reading (no boot latch: a first reading at or above the block level opens at once) */
}

void cn_lockgate_update(cn_lockgate_t *g, uint32_t now, uint16_t v12_mv, bool valid)
{
    if (!valid || v12_mv == 0u) {
        g->no_reading = true;
        g->low = false;
        g->latched = true;      /* a returning reading must first prove the recovery hold */
        g->ok_cand = false;
        return;
    }
    g->no_reading = false;
    if (v12_mv >= CN_LOCK_V_CLEAR_MV) {
        g->have_hi = true;
        g->hi_mv = v12_mv;
        g->hi_ms = now;
    } else if (g->have_hi && (uint32_t)(now - g->hi_ms) <= CN_LOCK_FALL_WINDOW_MS && (uint32_t)g->hi_mv - v12_mv > CN_LOCK_FALL_MV) {
        g->latched = true;      /* fell by more than 1 V within 30 s */
    }
    g->low = v12_mv < CN_LOCK_V_BLOCK_MV;
    if (g->low) {
        g->latched = true;
    }
    if (g->latched) {
        if (v12_mv >= CN_LOCK_V_CLEAR_MV) {
            if (!g->ok_cand) {
                g->ok_cand = true;
                g->ok_since = now;
            } else if ((uint32_t)(now - g->ok_since) >= CN_LOCK_CLEAR_HOLD_MS) {
                g->latched = false;
                g->ok_cand = false;
            }
        } else {
            g->ok_cand = false;
        }
    }
}

void cn_lockgate_set_charge_power(cn_lockgate_t *g, bool valid, uint32_t power_w, uint32_t rx_ms)
{
    g->chg_have = valid;
    g->chg_power_w = power_w;
    g->chg_rx_ms = rx_ms;
}

bool cn_lockgate_charge_evidence(const cn_lockgate_t *g, uint32_t now)
{
    if (!g->chg_have || g->chg_power_w < CN_LOCK_CHG_MIN_W) {
        return false;
    }
    int32_t age = (int32_t)(now - g->chg_rx_ms);
    return age >= -(int32_t)CN_LOCK_CHG_SKEW_MS && age <= (int32_t)CN_LOCK_CHG_FRESH_MS;
}

uint8_t cn_lockgate_state(const cn_lockgate_t *g, uint32_t now)
{
    if (g->no_reading) {
        return CN_LG_NO_READING;                       /* no bypass: nothing is known about the battery */
    }
    if (!g->latched && !g->low) {
        return CN_LG_OPEN;
    }
    if (cn_lockgate_charge_evidence(g, now)) {
        return CN_LG_OPEN;                             /* AC charging, read within the last 10 s */
    }
    return g->low ? CN_LG_LOW : CN_LG_FALL;
}
