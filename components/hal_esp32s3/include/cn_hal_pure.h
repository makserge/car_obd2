/* SPDX-License-Identifier: Apache-2.0
 * Pure (no ESP-IDF, no hardware) building blocks of the ESP32-S3 hardware layer, so that the logic that matters
 * can be unit-tested on the host (test/test_hal_pure.c):
 *   - the RX ring between the TWAI interrupt and the owner task, with counted drops          (BLK-2, MED-2)
 *   - the single TX slot: one static frame, one outstanding transmit, never queued             (HIGH-2)
 *   - the receive-callback contract: exactly ONE twai_node_receive_from_isr per callback      (BLK-2)
 *   - the deep-sleep wake FAST PATH decision (voltage thresholds, hysteresis, confirm time)    (HIGH-1)
 *   - the CAN error flag latch shared by the interrupt and the owner task                     (MED-3)
 * Header-only, C11, no allocation. */
#ifndef CN_HAL_PURE_H
#define CN_HAL_PURE_H

#include <stdatomic.h>
#include <stdbool.h>
#include <stdint.h>
#include <string.h>

#include "cn_config.h"
#include "cn_hal.h"

/* ------------------------------------------------------------------------------------ RX ring (BLK-2, MED-2)
 * Single producer (the TWAI interrupt), single consumer (the owner task). The producer is the only writer of
 * head, the consumer the only writer of tail; the frame is published by a release store of head. A full ring
 * never overwrites: the frame is dropped and COUNTED. The owner task drains up to CN_RX_BUDGET_PER_TICK (512)
 * frames per 100 ms tick, which is more than a 500 kbit/s bus can carry (about 450 frames per 100 ms), so with a
 * ring of 1024 a drop means the task stalled. */
typedef struct {
    cn_can_frame_t *buf;
    uint32_t n;                     /* capacity of buf; one slot stays empty */
    atomic_uint head, tail;
    atomic_uint dropped;            /* frames lost to a full ring since init (never cleared except by init) */
    atomic_uint pushed;
} cn_rxring_t;

static inline void cn_rxring_init(cn_rxring_t *r, cn_can_frame_t *storage, uint32_t n)
{
    r->buf = storage;
    r->n = n;
    atomic_init(&r->head, 0u);
    atomic_init(&r->tail, 0u);
    atomic_init(&r->dropped, 0u);
    atomic_init(&r->pushed, 0u);
}

/* consumer side, only while the producer is stopped (node destroyed) */
static inline void cn_rxring_flush(cn_rxring_t *r)
{
    atomic_store_explicit(&r->tail, atomic_load_explicit(&r->head, memory_order_acquire), memory_order_release);
}

/* producer (interrupt). false = dropped (counted). */
static inline bool cn_rxring_push(cn_rxring_t *r, uint32_t id, bool ext, uint32_t dlc, const uint8_t *data)
{
    uint32_t h = atomic_load_explicit(&r->head, memory_order_relaxed);
    uint32_t next = (h + 1u) % r->n;
    if (next == atomic_load_explicit(&r->tail, memory_order_acquire)) {
        (void)atomic_fetch_add_explicit(&r->dropped, 1u, memory_order_relaxed);
        return false;
    }
    cn_can_frame_t *o = &r->buf[h];
    o->id = id;
    o->ext = ext;
    uint8_t len = (uint8_t)(dlc > 8u ? 8u : dlc);
    o->len = len;
    memset(o->data, 0, sizeof o->data);
    if (len > 0u && data != NULL) {
        memcpy(o->data, data, len);
    }
    atomic_store_explicit(&r->head, next, memory_order_release);
    (void)atomic_fetch_add_explicit(&r->pushed, 1u, memory_order_relaxed);
    return true;
}

/* consumer (owner task). true = a frame was returned */
static inline bool cn_rxring_pop(cn_rxring_t *r, cn_can_frame_t *out)
{
    uint32_t t = atomic_load_explicit(&r->tail, memory_order_relaxed);
    if (t == atomic_load_explicit(&r->head, memory_order_acquire)) {
        return false;
    }
    *out = r->buf[t];
    atomic_store_explicit(&r->tail, (t + 1u) % r->n, memory_order_release);
    return true;
}

static inline uint32_t cn_rxring_dropped(const cn_rxring_t *r)
{
    return atomic_load_explicit(&((cn_rxring_t *)r)->dropped, memory_order_relaxed);
}

/* ------------------------------------------------------------------------------------ RX wake (2026-12-10h)
 * While a diagnostic request is outstanding the owner task must see a received frame at once, not at its next 100 ms
 * round: an ISO-TP first frame is answered with a flow control, and the BMS (ECU 0, 29-bit) stops waiting for it well
 * before 100 ms (ISO 15765-2: the sender may give up after N_Bs = 75 ms). The receive interrupt calls cn_rxwake_on_frame
 * after every push: true = wake the owner task (task notification). The owner task arms it only while the gate says a
 * request is outstanding (cn_gate_outstanding), so passive listening on a busy bus never wakes it. The ring content is
 * the same whether armed or not. */
typedef struct {
    atomic_bool armed;
} cn_rxwake_t;

static inline void cn_rxwake_init(cn_rxwake_t *w)
{
    atomic_init(&w->armed, false);
}

/* owner task. Returns the previous value. */
static inline bool cn_rxwake_arm(cn_rxwake_t *w, bool on)
{
    return atomic_exchange_explicit(&w->armed, on, memory_order_acq_rel);
}

/* interrupt, after the frame was pushed: true = the owner task must be woken */
static inline bool cn_rxwake_on_frame(const cn_rxwake_t *w)
{
    return atomic_load_explicit(&((cn_rxwake_t *)w)->armed, memory_order_acquire);
}

/* consumer: at least one frame is waiting in the ring */
static inline bool cn_rxring_pending(const cn_rxring_t *r)
{
    return atomic_load_explicit(&((cn_rxring_t *)r)->tail, memory_order_relaxed) !=
           atomic_load_explicit(&((cn_rxring_t *)r)->head, memory_order_acquire);
}

/* ------------------------------------------------------------------------------------ RX callback contract (BLK-2)
 * IDF 5.5.5 esp_driver_twai calls on_rx_done ONCE PER FRAME (esp_twai_onchip.c: a loop over the hardware FIFO that
 * calls the callback for every message) and twai_node_receive_from_isr only PARSES the frame that is currently
 * latched in the driver's rcv_buff; it consumes nothing, so it returns ESP_OK on every call. The callback must
 * therefore call it exactly once. cn_rx_callback_step is the whole body of that callback, with the driver call
 * injected, so the "exactly once" rule is testable. Returns the number of receive calls made (always 1). */
typedef struct {
    uint32_t id;
    bool ext;
    uint32_t dlc;
    uint8_t data[8];
} cn_rx_parsed_t;

/* receive: fills *p and returns true when the driver call succeeded */
typedef bool (*cn_rx_parse_fn)(void *ctx, cn_rx_parsed_t *p);

static inline int cn_rx_callback_step(cn_rxring_t *ring, cn_rx_parse_fn parse, void *ctx)
{
    cn_rx_parsed_t p;
    memset(&p, 0, sizeof p);
    if (parse(ctx, &p)) {                  /* ONE call per callback. Never a loop. */
        (void)cn_rxring_push(ring, p.id, p.ext, p.dlc, p.data);
    }
    return 1;
}

/* ------------------------------------------------------------------------------------ TX slot (HIGH-2)
 * twai_node_transmit() queues a POINTER to the frame when the controller is busy, and the interrupt dereferences it
 * later. So the frame lives in a static buffer owned by the HAL and at most one transmit is outstanding: the slot is
 * taken before the frame is written and released only by the tx-done callback (or a node reset). While taken,
 * transmit is REFUSED, never queued. */
typedef struct {
    atomic_bool busy;
    uint32_t refused;               /* informational, written by the (single) transmit caller only */
} cn_txslot_t;

static inline void cn_txslot_init(cn_txslot_t *s)
{
    atomic_init(&s->busy, false);
    s->refused = 0;
}

static inline bool cn_txslot_try_acquire(cn_txslot_t *s)
{
    bool expected = false;
    if (atomic_compare_exchange_strong_explicit(&s->busy, &expected, true, memory_order_acq_rel, memory_order_acquire)) {
        return true;
    }
    s->refused++;
    return false;
}

static inline void cn_txslot_release(cn_txslot_t *s)
{
    atomic_store_explicit(&s->busy, false, memory_order_release);
}

static inline bool cn_txslot_busy(const cn_txslot_t *s)
{
    return atomic_load_explicit(&((cn_txslot_t *)s)->busy, memory_order_acquire);
}

/* ------------------------------------------------------------------------------------ error flag latch (MED-3)
 * Flags are set by the interrupt (any core) and consumed by the owner task. Each flag is one bit of one atomic word
 * and the consumer takes the whole word with ONE exchange, so a flag set between "copy" and "clear" can never be
 * lost (the old code copied four booleans and cleared them afterwards). */
#define CN_ERRF_RX_ERROR   0x01u
#define CN_ERRF_ERROR_FRAME 0x02u
#define CN_ERRF_PASSIVE    0x04u
#define CN_ERRF_BUS_OFF    0x08u
#define CN_ERRF_RX_OVERFLOW 0x10u      /* ring overflow: reported as an RX error to the core (rate unknown = stop) */

typedef atomic_uint cn_errflags_t;

static inline void cn_errf_set(cn_errflags_t *e, unsigned bits)
{
    (void)atomic_fetch_or_explicit(e, bits, memory_order_acq_rel);
}

static inline unsigned cn_errf_take(cn_errflags_t *e)
{
    return atomic_exchange_explicit(e, 0u, memory_order_acq_rel);
}

static inline void cn_errf_to_status(unsigned bits, cn_can_status_t *st)
{
    st->rx_error = (bits & (CN_ERRF_RX_ERROR | CN_ERRF_RX_OVERFLOW)) != 0u;
    st->error_frame = (bits & CN_ERRF_ERROR_FRAME) != 0u;
    st->error_passive = (bits & CN_ERRF_PASSIVE) != 0u;
    st->bus_off = (bits & CN_ERRF_BUS_OFF) != 0u;
}

/* ------------------------------------------------------------------------------------ listen-only errata artifact
 * With CONFIG_TWAI_ERRATA_FIX_LISTEN_ONLY_DOM (default on the S3, must stay on) IDF 5.5.5 starts a listen-only node
 * with REC forced to 128 (twai_hal_v1.c), so the driver reports ERROR_PASSIVE from the first moment on, on a silent
 * and perfectly healthy bus. That passive state says nothing about the bus: the core would treat it as a real error
 * and never open the gate (car awake (passive), can_link "error passive"). So while the live node is listen-only AND
 * the errata fix is compiled in, the driver's passive state is ignored and the artificial REC of 128 is shown as 0.
 * Real RX errors / error frames (on_error) and bus-off are reported unchanged. In NORMAL mode nothing changes: a real
 * error passive there must still fault (INV-10). The driver state is passed in as one of these: */
typedef enum {
    CN_TWAI_ST_OK = 0,                 /* error active or warning: nothing to report */
    CN_TWAI_ST_PASSIVE,
    CN_TWAI_ST_BUS_OFF,
} cn_twai_st_t;

#define CN_TWAI_LO_ARTIFACT_REC 128u   /* the REC value the errata fix writes when a listen-only node starts */

/* true = a driver ERROR_PASSIVE is the errata artifact and must be ignored */
static inline bool cn_twai_lo_artifact(bool errata_fix_on, bool node_listen_only)
{
    return errata_fix_on && node_listen_only;
}

/* error flag bits for a state change event (on_state) */
static inline unsigned cn_twai_state_errf(cn_twai_st_t s, bool lo_artifact)
{
    if (s == CN_TWAI_ST_PASSIVE) {
        return lo_artifact ? 0u : CN_ERRF_PASSIVE;
    }
    if (s == CN_TWAI_ST_BUS_OFF) {
        return CN_ERRF_BUS_OFF;
    }
    return 0u;
}

/* the live driver status (h_can_status) on top of what cn_errf_to_status already set: only ever sets flags, never
 * clears one an event reported */
static inline void cn_twai_state_to_status(cn_twai_st_t s, uint32_t tec, uint32_t rec, bool lo_artifact,
                                           cn_can_status_t *st)
{
    if (lo_artifact && rec == CN_TWAI_LO_ARTIFACT_REC) {
        rec = 0u;
    }
    st->tec = (uint8_t)(tec > 255u ? 255u : tec);
    st->rec = (uint8_t)(rec > 255u ? 255u : rec);
    if (s == CN_TWAI_ST_PASSIVE) {
        if (!lo_artifact) {
            st->error_passive = true;
        }
    } else if (s == CN_TWAI_ST_BUS_OFF) {
        st->bus_off = true;
    }
}

/* ------------------------------------------------------------------------------------ wake fast path (HIGH-1)
 * On a timer wake the chip decides within about 100 ms, with nothing but the clock and the ADC initialised, whether
 * the 12 V condition justifies a full boot. States:
 *   not running : first sample. Unknown, implausible or below the ON threshold: SLEEP. Otherwise start confirming.
 *   running     : every following sample must stay at or above (ON - hysteresis); below: SLEEP. After the confirm
 *                 time (200 ms normally, 500 ms while the undervoltage guard is latched) with every sample good:
 *                 WAKE (full boot).
 * An unknown / failed ADC reading means STAY ASLEEP, always. Plausibility (range, jump) is the same as the core's. */
typedef struct {
    uint32_t thr_on_mv;             /* start threshold: wake level, or the UV clear level while the guard is latched */
    uint32_t hyst_mv;
    uint32_t confirm_ms;
} cn_wake_cfg_t;

typedef struct {
    bool running;
    bool have_prev;
    uint16_t prev_mv;
    uint32_t t0_ms;
} cn_wake_fp_t;

typedef enum { CN_WAKE_FP_SLEEP = 0, CN_WAKE_FP_AGAIN = 1, CN_WAKE_FP_WAKE = 2 } cn_wake_fp_result_t;

static inline void cn_wake_fp_init(cn_wake_fp_t *s)
{
    memset(s, 0, sizeof *s);
}

/* Build the config. uv_latched: 0 = no, 1 = yes, 2 = unknown (strictest of both) */
static inline cn_wake_cfg_t cn_wake_cfg_make(unsigned uv_latched, uint32_t wake_mv, uint32_t hyst_mv,
                                              uint32_t confirm_ms, uint32_t confirm_uv_ms)
{
    cn_wake_cfg_t c;
    c.hyst_mv = hyst_mv;
    if (uv_latched == 1u) {
        c.thr_on_mv = CN_V_UV_CLEAR_MV;
        c.confirm_ms = confirm_uv_ms;
    } else if (uv_latched == 0u) {
        c.thr_on_mv = wake_mv;
        c.confirm_ms = confirm_ms;
    } else {
        c.thr_on_mv = wake_mv > CN_V_UV_CLEAR_MV ? wake_mv : CN_V_UV_CLEAR_MV;
        c.confirm_ms = confirm_ms > confirm_uv_ms ? confirm_ms : confirm_uv_ms;
    }
    return c;
}

static inline cn_wake_fp_result_t cn_wake_fp_step(const cn_wake_cfg_t *c, cn_wake_fp_t *s, bool valid, uint16_t mv,
                                                  uint32_t now_ms)
{
    if (!valid) {
        return CN_WAKE_FP_SLEEP;                        /* unknown ADC: stay asleep */
    }
    if (mv < CN_ADC_MIN_MV || mv > CN_ADC_MAX_MV) {
        return CN_WAKE_FP_SLEEP;                        /* implausible */
    }
    if (s->have_prev) {
        uint16_t d = mv > s->prev_mv ? (uint16_t)(mv - s->prev_mv) : (uint16_t)(s->prev_mv - mv);
        if (d > CN_ADC_MAX_JUMP_MV) {
            return CN_WAKE_FP_SLEEP;                    /* jump: not a battery */
        }
    }
    s->have_prev = true;
    s->prev_mv = mv;
    if (!s->running) {
        if (mv < c->thr_on_mv) {
            return CN_WAKE_FP_SLEEP;
        }
        s->running = true;
        s->t0_ms = now_ms;
        return CN_WAKE_FP_AGAIN;
    }
    uint32_t floor_mv = c->thr_on_mv > c->hyst_mv ? c->thr_on_mv - c->hyst_mv : 0u;
    if (mv < floor_mv) {
        return CN_WAKE_FP_SLEEP;
    }
    if ((uint32_t)(now_ms - s->t0_ms) >= c->confirm_ms) {
        return CN_WAKE_FP_WAKE;
    }
    return CN_WAKE_FP_AGAIN;
}


/* ------------------------------------------------------------------------------------ hardware RX overruns (LOW-4)
 * The TWAI v1 controller of the S3 has a 64 byte receive FIFO. When it overflows the IDF driver clears the overrun in
 * its ISR WITHOUT any callback ("data overrun interrupt not supported in SW", twai_ll.h), so neither the ring's drop
 * counter nor the error callback sees it. on_rx_done runs for every frame that was received BEFORE the lost one, and
 * the DOS (data overrun) / MS (miss) status bit is already set then: the callback samples it and this counter counts
 * every RISING edge (the bit stays set for several callbacks of the same burst). The owner task reports an increase
 * as an RX error, exactly like a ring overflow. */
typedef struct {
    atomic_uint count;
    atomic_bool last;
} cn_hwovr_t;

static inline void cn_hwovr_init(cn_hwovr_t *o)
{
    atomic_init(&o->count, 0u);
    atomic_init(&o->last, false);
}

/* interrupt side: overrun_bit = the hardware status bit as seen now. true = a new overrun episode was counted */
static inline bool cn_hwovr_observe(cn_hwovr_t *o, bool overrun_bit)
{
    bool was = atomic_exchange_explicit(&o->last, overrun_bit, memory_order_relaxed);
    if (overrun_bit && !was) {
        (void)atomic_fetch_add_explicit(&o->count, 1u, memory_order_relaxed);
        return true;
    }
    return false;
}

static inline uint32_t cn_hwovr_count(const cn_hwovr_t *o)
{
    return atomic_load_explicit(&((cn_hwovr_t *)o)->count, memory_order_relaxed);
}

/* ------------------------------------------------------------------------------------ log once (LOW-8)
 * flag lives in the sealed RTC block (survives deep sleep, cleared by a power-on reset). true = log now. */
static inline bool cn_once(uint8_t *flag)
{
    if (*flag != 0u) {
        return false;
    }
    *flag = 1u;
    return true;
}

/* Average sleep current model (README): I_avg = I_sleep + (t_fast / T) * (I_fast - I_sleep) */
static inline double cn_wake_avg_current_ua(double i_sleep_ua, double i_fast_ua, double t_fast_ms, double period_s)
{
    return i_sleep_ua + (t_fast_ms / 1000.0 / period_s) * (i_fast_ua - i_sleep_ua);
}

/* ------------------------------------------------------------------------------------ passive CAN capture (2026-12-04)
 * Which CAN ids does the OBD port of the car show, and does one of them say "locked"? The table is fed with every frame the
 * owner task pops from the RX ring (receive side only: nothing is ever transmitted from here). A line is wanted when an id is seen
 * for the first time, or its data changed (at most once per CN_CAP_REPEAT_MS per id; the watched ids at once). The caller
 * rate-limits the lines it really prints. Header-only, no allocation. */
#define CN_CAP_MAX 64u
#define CN_CAP_REPEAT_MS 1000u
typedef struct {
    bool used, ext;
    uint8_t len;
    uint8_t data[8];
    uint32_t id, count, last_log_ms;
} cn_cap_ent_t;
typedef struct {
    cn_cap_ent_t e[CN_CAP_MAX];
    uint32_t ids;                   /* distinct ids in the table */
    uint32_t lost_ids;              /* ids that did not fit */
    uint32_t window_frames;         /* frames since the last summary */
    uint32_t window_start_ms;
} cn_cap_t;
typedef enum { CN_CAP_NONE = 0, CN_CAP_NEW, CN_CAP_CHANGED } cn_cap_ev_t;

/* Ids whose changes are always wanted at once (11-bit, MEB frame layouts of the open-source DBC): ZV_02 0x583 (central locking),
 * Klemmen_Status_01 0x3C0 (ignition), TSG_FT_01 0x3D0 (driver door). */
static inline bool cn_cap_watched(uint32_t id, bool ext)
{
    return !ext && (id == 0x583u || id == 0x3C0u || id == 0x3D0u);
}

static inline cn_cap_ev_t cn_cap_feed(cn_cap_t *c, const cn_can_frame_t *f, uint32_t now_ms, const cn_cap_ent_t **ent)
{
    c->window_frames++;
    cn_cap_ent_t *hit = NULL;
    for (uint32_t i = 0; i < CN_CAP_MAX; i++) {
        if (c->e[i].used && c->e[i].id == f->id && c->e[i].ext == f->ext) {
            hit = &c->e[i];
            break;
        }
    }
    if (hit == NULL) {
        for (uint32_t i = 0; i < CN_CAP_MAX; i++) {
            if (!c->e[i].used) {
                hit = &c->e[i];
                break;
            }
        }
        if (hit == NULL) {
            c->lost_ids++;
            return CN_CAP_NONE;
        }
        memset(hit, 0, sizeof *hit);
        hit->used = true;
        hit->id = f->id;
        hit->ext = f->ext;
        hit->len = f->len;
        memcpy(hit->data, f->data, 8);
        hit->count = 1u;
        hit->last_log_ms = now_ms;
        c->ids++;
        if (ent != NULL) {
            *ent = hit;
        }
        return CN_CAP_NEW;
    }
    hit->count++;
    bool changed = hit->len != f->len || memcmp(hit->data, f->data, 8) != 0;
    hit->len = f->len;
    memcpy(hit->data, f->data, 8);
    if (!changed) {
        return CN_CAP_NONE;
    }
    if (!cn_cap_watched(f->id, f->ext) && (uint32_t)(now_ms - hit->last_log_ms) < CN_CAP_REPEAT_MS) {
        return CN_CAP_NONE;
    }
    hit->last_log_ms = now_ms;
    if (ent != NULL) {
        *ent = hit;
    }
    return CN_CAP_CHANGED;
}

/* true once per [period_ms]: the summary line (frames and ids in the window). */
static inline bool cn_cap_summary_due(cn_cap_t *c, uint32_t now_ms, uint32_t period_ms, uint32_t *frames)
{
    if ((uint32_t)(now_ms - c->window_start_ms) < period_ms) {
        return false;
    }
    *frames = c->window_frames;
    c->window_frames = 0u;
    c->window_start_ms = now_ms;
    return true;
}

/* DBC little-endian bit [n] (start bit counted from bit 0 of byte 0) of an 8 byte frame */
static inline unsigned cn_cap_bit(const uint8_t d[8], unsigned n)
{
    return n < 64u ? (unsigned)((d[n / 8u] >> (n % 8u)) & 1u) : 0u;
}

#endif
