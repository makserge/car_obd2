/* SPDX-License-Identifier: Apache-2.0
 * THE single TX gate (spec 4.4). cn_can_tx_gate_submit() is the ONLY place in the safety core that
 * calls hal->can_tx (INV-4, checked by scripts/check_tx_callers.sh and test inv04_*).
 *
 * Two layers, because ISO-TP requests can span several CAN frames:
 *   1. cn_gate_request(): the whole UDS payload is checked against the whitelist, awake-time
 *      precondition and rate limits BEFORE any byte reaches the wire; the payload is then
 *      remembered as the "authorisation".
 *   2. cn_can_tx_gate_submit(): every CAN frame is re-checked (state, qualify counter, id, ISO-TP
 *      form) and must match the authorised payload byte for byte. Flow-control frames need a
 *      credit that is only granted when an ECU first-frame arrives for the outstanding request. */
#ifndef CN_UDS_GATE_H
#define CN_UDS_GATE_H

#include <stdatomic.h>

#include "cn_car_awake.h"
#include "cn_hal.h"
#include "cn_tables.h"

/* 2026-12-10j: the ONE status mask of the fault-code read (service 0x19 sub-function 0x02, reportDTCByStatusMask). 0xAE is what Car Scanner requests
 * (bits 1 testFailedThisOperationCycle, 2 pending, 3 confirmed, 5 testFailedSinceLastClear, 7 warningIndicator), so the gateway returns its history codes too.
 * The whitelist (cn_uds_gate.c) and the poller's request both use this constant; no other 0x19 byte pattern passes. */
#define CN_UDS_DTC_STATUS_MASK 0xAEu

typedef enum {
    CN_GATE_OK = 0,
    /* soft rejects: precondition not met right now (logged and counted, not a bug by themselves) */
    CN_GATE_DENY_LOCKED,
    CN_GATE_DENY_CLOSED,
    CN_GATE_DENY_STATE,
    CN_GATE_DENY_NOT_QUALIFIED,
    CN_GATE_DENY_DRAINING,
    CN_GATE_DENY_NO_APP,
    CN_GATE_DENY_BUSY,           /* one request outstanding already */
    CN_GATE_DENY_RATE_GAP,       /* < 50 ms since the previous request */
    CN_GATE_DENY_RATE_WINDOW,    /* > 10 requests in 1 s */
    CN_GATE_DENY_CYCLE_CAP,      /* 2000 requests per wake cycle */
    CN_GATE_DENY_TP_RATE,        /* TesterPresent more often than every 2 s */
    CN_GATE_TX_FAIL,             /* HAL refused the frame */
    /* hard rejects: something tried to send what must never be sent (any occurrence is a bug) */
    CN_GATE_DENY_ARG,
    CN_GATE_DENY_ID,             /* not a physical request id of the table, or functional addressing */
    CN_GATE_DENY_ISOTP_FORMAT,
    CN_GATE_DENY_FORBIDDEN_SID,  /* explicit hard deny list */
    CN_GATE_DENY_SID,            /* any other SID */
    CN_GATE_DENY_SUBFUNC,
    CN_GATE_DENY_DID,
    CN_GATE_DENY_LEN,
    CN_GATE_DENY_SESSION,        /* TesterPresent without a non-default session */
    CN_GATE_DENY_MISMATCH,       /* frame does not match the authorised payload */
    CN_GATE_DENY_NO_FC_CREDIT,
    CN_GATE_DENY_STOP,           /* SOFT, appended at the end to keep numeric values: a stop condition is active (M5) */
    CN_GATE_REASON_COUNT
} cn_gate_result_t;

bool cn_gate_deny_is_hard(cn_gate_result_t r);
const char *cn_gate_reason_name(cn_gate_result_t r);

/* Pure whitelist (spec 4.4 table). ecu_idx selects the table row the DIDs must belong to. */
cn_gate_result_t cn_uds_whitelist_check(const cn_tables_t *t, uint8_t ecu_idx, const uint8_t *p, size_t len);
/* read_only = only service 0x22: every other service (also 0x10 0x01 and 0x3E 0x80) is denied */
cn_gate_result_t cn_uds_whitelist_check_ro(const cn_tables_t *t, uint8_t ecu_idx, const uint8_t *p, size_t len,
                                           bool read_only);
bool cn_uds_sid_is_forbidden(uint8_t sid);
const char *cn_uds_forbidden_name(uint8_t sid);   /* NULL if not on the hard-deny list */

typedef struct {
    uint32_t frames_sent;
    uint32_t requests_authorised;
    uint32_t denied_hard;
    uint32_t denied_soft;
    uint32_t by_reason[CN_GATE_REASON_COUNT];
} cn_gate_stats_t;

typedef struct cn_gate {
    const cn_hal_t *hal;
    const cn_tables_t *tbl;
    const cn_car_awake_t *aw;
    void (*hard_cb)(void *ctx, cn_gate_result_t r);   /* called on every hard reject */
    void *hard_ctx;
    bool (*stop_check)(void *ctx, uint32_t now);      /* M5: true = a stop condition holds, deny the request */
    void *stop_ctx;

    /* `open` is the owner-task view; `open_flag` is THE atomic gate-open flag read by the TX path (H1):
     * cn_gate_close() clears it first, so a close takes effect even if another context is mid-submit. */
    bool open, locked, draining, app_connected;
    bool read_only;                   /* only 0x22 (L-2); set by cn_gate_set_read_only, cleared only by cn_gate_init */
    atomic_bool open_flag;
    uint8_t adapter_state;            /* mirrors the FSM state; only 3 and 4 pass */

    /* authorisation of the request currently being transmitted */
    bool auth_active;
    uint8_t auth_ecu;
    uint8_t auth[CN_GATE_MAX_REQ_LEN];
    uint8_t auth_len, auth_pos, auth_sn;

    bool outstanding;                 /* a request was authorised and not yet completed */
    uint8_t out_ecu;
    uint8_t fc_credit;
    uint8_t fc_budget;                /* flow-control credits still grantable for this request (M1) */
    bool pend78;                      /* a 0x78 responsePending was seen for this request */
    uint32_t fc_ring[CN_MAX_FC_PER_S];
    uint8_t fc_ring_n, fc_ring_idx;   /* FC frames sent, per-second budget */

    bool have_last;
    uint32_t last_req_ms;
    uint32_t ring[CN_MAX_REQ_PER_S];
    uint8_t ring_n, ring_idx;
    uint32_t cycle_count;
    bool session_nondefault;          /* any ECU in a non-default session (mirror of session_mask != 0) */
    uint32_t session_mask;            /* per ECU (L3); cleared on every close */
    bool have_tp;
    uint32_t last_tp_ms;
    uint32_t last_rate_deny_ms;
    bool rate_deny_seen;

    cn_gate_stats_t stats;
} cn_gate_t;

void cn_gate_init(cn_gate_t *g, const cn_hal_t *hal, const cn_tables_t *tbl, const cn_car_awake_t *aw);
void cn_gate_set_read_only(cn_gate_t *g, bool read_only);   /* one-way until the next cn_gate_init */
void cn_gate_set_hard_cb(cn_gate_t *g, void (*cb)(void *, cn_gate_result_t), void *ctx);
void cn_gate_set_stop_check(cn_gate_t *g, bool (*cb)(void *, uint32_t), void *ctx);
bool cn_gate_is_open(const cn_gate_t *g);         /* the atomic open flag: safe to call from any task */
void cn_gate_set_state(cn_gate_t *g, uint8_t adapter_state);
void cn_gate_set_app(cn_gate_t *g, bool connected);
bool cn_gate_open(cn_gate_t *g);                  /* false when locked */
void cn_gate_close(cn_gate_t *g);                 /* also drops authorisation, credit, outstanding */
void cn_gate_lock(cn_gate_t *g);                  /* FAULT: closed and cannot be opened */
void cn_gate_unlock(cn_gate_t *g);
void cn_gate_set_draining(cn_gate_t *g, bool on); /* finish the current transaction, accept no new request */
void cn_gate_new_cycle(cn_gate_t *g);             /* car went to sleep: per-wake-cycle counters restart */

/* Layer 1 */
cn_gate_result_t cn_gate_request(cn_gate_t *g, uint8_t ecu_idx, const uint8_t *payload, size_t len, uint32_t now);
void cn_gate_request_done(cn_gate_t *g);          /* response complete, timeout or abort */
bool cn_gate_outstanding(const cn_gate_t *g);
/* feed every received frame; grants the flow-control credit when an ECU first frame arrives */
void cn_gate_on_rx(cn_gate_t *g, const cn_can_frame_t *f);

/* Layer 2: THE gate */
cn_gate_result_t cn_can_tx_gate_submit(cn_gate_t *g, const cn_can_frame_t *f);
/* adapter for cn_isotp_out_fn: returns 0 only when the frame was queued */
int cn_gate_isotp_out(void *gate, const cn_can_frame_t *f);

#endif
