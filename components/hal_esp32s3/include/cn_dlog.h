/* SPDX-License-Identifier: Apache-2.0
 * Debug log (roadmap M6 "debug log"): a bounded, read-only ring of core events that SURVIVES deep sleep and software,
 * watchdog and panic resets (the hardware layer keeps it in RTC no-init memory), printed on the UART console a few
 * lines at a time by the owner task. It answers "what did the adapter do before it reset / slept" on the bench.
 *
 *   - Content: event code (cn_event_t), a 32-bit numeric argument (state numbers, stop reasons, error codes), the
 *     uptime in ms and the boot number. NO personal data: no addresses, no identities, no vehicle values, no strings.
 *   - Bounded: CN_DLOG_N entries; the oldest entry is overwritten; entries overwritten before they were printed are
 *     counted, never silently lost.
 *   - Read-only: there is NO input path. Nothing on BLE (the protocol has no such characteristic, INV-11), no console
 *     command; the console only ever receives text.
 *   - Corrupt or never initialised memory (power-on: RTC no-init RAM is random) is detected by a magic value and a check
 *     of the header; the ring then starts empty. An entry's content can never cause an out-of-range access: indexes come
 *     only from the checked header, and the event code is range-checked when it is printed.
 * Pure C11, header-only, no allocation; host-tested in test/test_dlog.c. */
#ifndef CN_DLOG_H
#define CN_DLOG_H

#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "cn_hal.h"

#define CN_DLOG_N     64u
#define CN_DLOG_MAGIC 0xD1A60C0Du

/* hardware-layer events (above the core's cn_event_t range) */
#define CN_DLOG_EV_BOOT        0x80u   /* arg = (wake cause << 8) | reset reason (numbers of the IDF enums) */
#define CN_DLOG_EV_TX_REFUSED  0x81u   /* arg = frames / NORMAL-mode requests refused so far (real TX commented out) */
#define CN_DLOG_EV_OWNER       0x82u   /* arg = owner-task violations so far (round-2 LOW-2) */

typedef struct {
    uint32_t ms;            /* hal clock (uptime) when the event was recorded */
    uint16_t boot;          /* full boot number (wraps) */
    uint8_t ev;             /* cn_event_t */
    uint8_t rsv;
    uint32_t arg;
} cn_dlog_entry_t;

typedef struct {
    uint32_t magic;
    uint32_t written;       /* entries ever written since the block was initialised */
    uint32_t printed;       /* entries [0, printed) were handed to the printer (or lost, see cn_dlog_next) */
    uint16_t boot;          /* full boots since the block was initialised */
    uint16_t rsv;
    uint32_t hcheck;        /* check value of the header fields above */
    cn_dlog_entry_t e[CN_DLOG_N];
} cn_dlog_t;

static inline uint32_t cn_dlog_hcheck(const cn_dlog_t *d)
{
    uint32_t h = 2166136261u;
    uint32_t v[4] = { d->magic, d->written, d->printed, (uint32_t)d->boot | ((uint32_t)d->rsv << 16) };
    for (unsigned i = 0; i < 4u; i++) {
        for (unsigned b = 0; b < 4u; b++) {
            h = (h ^ ((v[i] >> (8u * b)) & 0xFFu)) * 16777619u;
        }
    }
    return h;
}

static inline void cn_dlog_seal(cn_dlog_t *d)
{
    d->hcheck = cn_dlog_hcheck(d);
}

static inline bool cn_dlog_valid(const cn_dlog_t *d)
{
    return d->magic == CN_DLOG_MAGIC && d->hcheck == cn_dlog_hcheck(d) && d->printed <= d->written;
}

static inline void cn_dlog_reset(cn_dlog_t *d)
{
    memset(d, 0, sizeof *d);
    d->magic = CN_DLOG_MAGIC;
    cn_dlog_seal(d);
}

/* Once per FULL boot (not on a fast-path wake). Keeps a valid ring (that is the point: events of the previous boot
 * survive), resets a corrupt one. Returns true if the old content was kept. */
static inline bool cn_dlog_open(cn_dlog_t *d)
{
    bool kept = cn_dlog_valid(d);
    if (!kept) {
        cn_dlog_reset(d);
    }
    d->boot = (uint16_t)(d->boot + 1u);
    cn_dlog_seal(d);
    return kept;
}

static inline void cn_dlog_push(cn_dlog_t *d, uint32_t ms, uint8_t ev, uint32_t arg)
{
    if (!cn_dlog_valid(d)) {
        cn_dlog_reset(d);
    }
    cn_dlog_entry_t *x = &d->e[d->written % CN_DLOG_N];
    x->ms = ms;
    x->boot = d->boot;
    x->ev = ev;
    x->rsv = 0;
    x->arg = arg;
    d->written++;
    if (d->written == 0u) {          /* 2^32 events: start over rather than wrap the counters */
        cn_dlog_reset(d);
        return;
    }
    cn_dlog_seal(d);
}

static inline uint32_t cn_dlog_count(const cn_dlog_t *d)
{
    if (!cn_dlog_valid(d)) {
        return 0;
    }
    return d->written < CN_DLOG_N ? d->written : CN_DLOG_N;
}

/* idx 0 = oldest retained entry */
static inline bool cn_dlog_get(const cn_dlog_t *d, uint32_t idx, cn_dlog_entry_t *out)
{
    uint32_t n = cn_dlog_count(d);
    if (idx >= n || out == NULL) {
        return false;
    }
    *out = d->e[(d->written - n + idx) % CN_DLOG_N];
    return true;
}

/* The next entry not printed yet. *lost (may be NULL) gets the number of entries that were overwritten before they
 * could be printed (reported once). false = nothing pending. */
static inline bool cn_dlog_next(cn_dlog_t *d, cn_dlog_entry_t *out, uint32_t *lost)
{
    if (lost != NULL) {
        *lost = 0;
    }
    if (!cn_dlog_valid(d) || out == NULL) {
        return false;
    }
    if (d->written - d->printed > CN_DLOG_N) {
        if (lost != NULL) {
            *lost = d->written - d->printed - CN_DLOG_N;
        }
        d->printed = d->written - CN_DLOG_N;
    }
    if (d->printed == d->written) {
        cn_dlog_seal(d);
        return false;
    }
    *out = d->e[d->printed % CN_DLOG_N];
    d->printed++;
    cn_dlog_seal(d);
    return true;
}

static inline const char *cn_dlog_ev_name(uint8_t ev)
{
    static const char *const k[CN_EV_COUNT] = {
        "state", "ble", "stop", "fault", "gate_reject", "error", "nvs_fault_latch", "nvs_fault_clear", "uv_latch",
        "uv_clear", "sleep", "sleep_fail", "adc_fault", "mode_fault",
    };
    switch (ev) {
    case CN_DLOG_EV_BOOT: return "boot";
    case CN_DLOG_EV_TX_REFUSED: return "tx_disabled";
    case CN_DLOG_EV_OWNER: return "owner_violation";
    default: break;
    }
    return ev < (uint8_t)CN_EV_COUNT && k[ev] != NULL ? k[ev] : "?";
}

#endif
