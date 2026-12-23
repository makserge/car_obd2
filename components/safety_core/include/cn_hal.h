/* SPDX-License-Identifier: Apache-2.0
 * Injected interfaces of the safety core: clock, CAN tx/rx/status/mode, 12 V ADC,
 * deep sleep (wake sources are configured by the implementation), event sink.
 * The safety core includes NO hardware or ESP-IDF header. */
#ifndef CN_HAL_H
#define CN_HAL_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

typedef struct {
    uint32_t id;
    bool ext;           /* 29-bit id */
    uint8_t len;
    uint8_t data[8];
} cn_can_frame_t;

typedef enum { CN_CAN_STOPPED = 0, CN_CAN_LISTEN_ONLY = 1, CN_CAN_NORMAL = 2 } cn_can_mode_t;

/* Event flags are "since last read" (the HAL clears them on read). */
typedef struct {
    bool rx_error;
    bool error_frame;
    bool error_passive;
    bool bus_off;
    uint8_t tec;
    uint8_t rec;
} cn_can_status_t;

typedef enum {
    CN_EV_STATE = 0,        /* arg = (from << 8) | to */
    CN_EV_BLE,              /* arg = 1 on, 0 off */
    CN_EV_STOP,             /* arg = cn_stop_reason_t */
    CN_EV_FAULT,            /* arg = error code */
    CN_EV_GATE_REJECT,      /* arg = cn_gate_result_t */
    CN_EV_ERROR,            /* arg = error code (last_error changed) */
    CN_EV_NVS_FAULT_LATCH,  /* persist "fault latched" (>= 3 faults in 24 h) */
    CN_EV_NVS_FAULT_CLEAR,
    CN_EV_UV_LATCH,         /* persist undervoltage guard */
    CN_EV_UV_CLEAR,
    CN_EV_SLEEP,            /* arg = timer wake enabled */
    CN_EV_SLEEP_FAIL,       /* enter_deep_sleep returned; arg = consecutive failures (H2) */
    CN_EV_ADC_FAULT,        /* 12 V ADC implausible / stuck; arg = 1 start, 0 end (M2) */
    CN_EV_MODE_FAULT,       /* controller mode switch failed; arg = requested cn_can_mode_t (M3) */
    CN_EV_COUNT
} cn_event_t;

/* MED-C: what the core learned during one awake period, handed to the HAL once, right before deep sleep (optional hook
 * wake_summary). The HAL feeds it to the wake back-off state machine (cn_wake_backoff.h). */
typedef struct {
    bool timer_wake_boot;       /* this boot was a timer wake */
    bool hv_confirmed;          /* ... whose fast path confirmed the voltage (voltage-poll mode) */
    uint32_t foreign_frames;    /* every frame seen while awake (the core never transmits in a passive wake); saturating */
    bool phone_bonded;          /* a bonded, encrypted phone link existed at any time during this awake period */
    uint32_t awake_ms;
} cn_wake_summary_t;

typedef struct cn_hal {
    void *ctx;
    uint32_t (*clock_ms)(void *ctx);                                  /* wraps after 49 days; all users use differences */
    int (*can_tx)(void *ctx, const cn_can_frame_t *f, bool single_shot); /* 0 = queued. ONLY the TX gate calls this */
    int (*can_rx)(void *ctx, cn_can_frame_t *f);                      /* 1 = frame returned, 0 = none */
    void (*can_status)(void *ctx, cn_can_status_t *st);
    int (*can_set_mode)(void *ctx, cn_can_mode_t m);                  /* 0 = ok */
    uint16_t (*adc_v12_mv)(void *ctx);
    void (*enter_deep_sleep)(void *ctx, bool timer_wake);             /* transceiver standby + wake config. On target it must
                                                                       * NEVER return; if it does the core retries and then
                                                                       * calls reset_request (H2). The host mock may return. */
    void (*event)(void *ctx, cn_event_t ev, uint32_t arg);            /* may be NULL */

    /* ---- optional hooks, ALL may be NULL (host default = no-op). Added at the end: older
     * initialisers that stop at `event` stay valid and get NULL here. ---- */
    /* Concurrency contract (H1): the core is SINGLE-OWNER. Every cn_fsm_*, cn_gate_*, cn_isotp_* call
     * (except the cn_fsm_post_* mailbox and cn_fsm_status snapshot reads) must come from the one owner
     * task. assert_owner is called at the top of every state-mutating entry point; the target
     * implementation checks xTaskGetCurrentTaskHandle() against the owner and panics/records. */
    void (*assert_owner)(void *ctx);
    /* Critical section (spinlock / interrupt lock). The gate holds it only across "final re-check of
     * the open flag + can_tx" so a close from another context cannot interleave; it must be short
     * and non-blocking (can_tx is called with a zero timeout). cn_gate_close uses an empty
     * enter/exit pair as a barrier that waits for an in-flight submit. */
    void (*critical_enter)(void *ctx);
    void (*critical_exit)(void *ctx);
    /* Hard fallback (H2/M3): restart the chip (esp_restart). Must not return on target. */
    void (*reset_request)(void *ctx);
    /* Read back the real controller mode (cn_can_mode_t), -1 = unknown (M3). */
    int (*can_get_mode)(void *ctx);
    /* Last resort when neither listen-only nor stopped can be set: uninstall the driver and put the
     * transceiver in standby so nothing can be driven onto the bus. 0 = done (M3). */
    int (*can_hard_reset)(void *ctx);
    /* MED-C (optional, appended): called once by the core right before every deep-sleep entry with the summary of this
     * awake period. NULL = no-op (host default, older initialisers). */
    void (*wake_summary)(void *ctx, const cn_wake_summary_t *s);
    /* 2026-11-18 (optional, appended): true = this build CANNOT transmit (the real transmit call is commented out in the
     * hardware layer). The core then never asks for NORMAL mode (a controller in normal mode would ACK frames): it stays
     * passive in listen-only, reports CN_ERR_TX_DISABLED once per boot (not a bus fault, no FAULT state, no retries).
     * NULL = transmit available (host default, mock HAL, older initialisers). */
    bool (*tx_disabled)(void *ctx);
} cn_hal_t;

static inline void cn_hal_assert_owner(const cn_hal_t *h)
{
    if (h != NULL && h->assert_owner != NULL) {
        h->assert_owner(h->ctx);
    }
}

static inline void cn_hal_critical_enter(const cn_hal_t *h)
{
    if (h != NULL && h->critical_enter != NULL) {
        h->critical_enter(h->ctx);
    }
}

static inline void cn_hal_critical_exit(const cn_hal_t *h)
{
    if (h != NULL && h->critical_exit != NULL) {
        h->critical_exit(h->ctx);
    }
}

static inline bool cn_hal_tx_disabled(const cn_hal_t *h)
{
    return h != NULL && h->tx_disabled != NULL && h->tx_disabled(h->ctx);
}

static inline void cn_hal_event(const cn_hal_t *h, cn_event_t ev, uint32_t arg)
{
    if (h != NULL && h->event != NULL) {
        h->event(h->ctx, ev, arg);
    }
}

#endif
