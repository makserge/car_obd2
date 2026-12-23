/* SPDX-License-Identifier: Apache-2.0
 * UDS poller and client framework (spec 4.4-4.7, 8: F5/poller). Pure C11, no ESP-IDF, no heap.
 *
 * What it does: reads the DIDs of a cn_dtab_t table with service 0x22, one request outstanding at a
 * time, on the schedule of the active poll profile, decodes the answers into the cn_codec value store
 * (quality/age from the REQUEST time, never fresher than reality) and tells the FSM about every
 * result (cn_fsm_report_uds, drive/charge state values).
 *
 * What it never does: transmit on its own. Every frame leaves through the safety core:
 * cn_gate_request() authorises the whole payload, cn_isotp_* builds the frames and hands each one to
 * cn_can_tx_gate_submit(). The HAL transmit member is not referenced anywhere in this component
 * (checked by test/poller/check_poller_tx.sh).
 *
 * Threading: single owner. Call cn_poller_step() from the SAME task as cn_fsm_tick(), right after it.
 * The RX sink runs inside cn_fsm_tick() (same task). */
#ifndef CN_POLLER_H
#define CN_POLLER_H

#include "cn_adapter_fsm.h"
#include "cn_codec.h"
#include "cn_dtab.h"
#include "cn_isotp.h"

#define CN_POLLER_QUEUE_N 8u
#define CN_POLLER_MAX_BATCH 4u

typedef struct {
    uint32_t min_gap_ms;        /* between request starts (gate floor 50 ms, 10/s); default 100 */
    uint32_t settle_ms;         /* quiet time after a failed request (late frames); default 200 */
    uint32_t p2_ms;             /* first response byte; default CN_P2_MS (1 s) */
    uint32_t p2star_ms;         /* absolute cap after the first 0x78; default CN_P2STAR_MS (5 s) */
    uint8_t max_pending78;      /* number of 0x78 frames tolerated per request; default 8 */
    uint8_t unsupported_after;  /* hard NRCs in a row before the poller drops a DID (the FSM already marks it on the first); default 1 */
    uint8_t malformed_after;    /* malformed answers (wrong length / echo) in a row before a DID is dropped; default 3 */
    uint8_t max_batch;          /* DIDs per request, 1..CN_POLLER_MAX_BATCH (state DIDs are never batched); default 1 */
    uint32_t cell_gap_ms;       /* between cell page requests; default 200 */
    uint32_t cell_max_ms;       /* whole cell block job (CELLPAGE) / ONE chunk of the cell range job: a hard bound; default 12000 */
    bool allow_mock;            /* accept CN_PROV_MOCK rows (mock firmware / host tests only); default FALSE */
    /* ---- added by the round 4 review fixes (0 = default) ---- */
    uint32_t unknown_reduce_ms; /* H-1: unknown drive state this long -> state DIDs only; default CN_T_UNKNOWN_REDUCE_MS (30 s) */
    uint32_t unknown_gap_ms;    /* H-1: between requests in that reduced mode; default CN_UNKNOWN_STATE_GAP_MS (5 s), floor 1 s */
    bool gate_22_only;          /* L-2: tighten the gate to service 0x22 only (poller init); default TRUE */
    bool gate_22_only_set;      /* internal: cn_poller_cfg_default sets it, so that a zeroed cfg keeps the safe default */
} cn_poller_cfg_t;

void cn_poller_cfg_default(cn_poller_cfg_t *c);

typedef struct {
    uint32_t requests;          /* authorised and started */
    uint32_t ok, nrc, timeouts, isotp_errors, malformed;
    uint32_t pending78;
    uint32_t aborted_by_stop;   /* transaction dropped because the FSM stopped polling (not blamed on the ECU) */
    uint32_t gate_soft, gate_hard;
    uint32_t rx_fed;            /* ECU frames given to ISO-TP (only while a request was outstanding) */
    uint32_t rx_dropped_idle;   /* ECU-id frames ignored because no request was outstanding */
    uint32_t signals_valid, signals_invalid, signals_na;
    uint32_t cell_jobs_done, cell_jobs_failed;
    uint32_t sessions;
    uint32_t max_outstanding;   /* high-water mark, must stay 1 */
    uint32_t unsol_frames;      /* M-2: unsolicited ECU-id frames counted (no request outstanding, gate open) */
    uint32_t foreign_halts;     /* M-2: times the poller halted for CN_UNSOL_HOLD_MS because of them */
    uint32_t reduced_requests;  /* H-1: requests started in the reduced (state DIDs only) mode */
    uint32_t rx_after_error;    /* M-1: ECU frames dropped because the ISO-TP receive of this request had failed already */
    cn_gate_result_t last_gate; /* last verdict that was not CN_GATE_OK */
} cn_poller_stats_t;

typedef enum { CN_PL_IDLE = 0, CN_PL_WAIT = 1, CN_PL_HALTED = 2 } cn_pl_state_t;
typedef enum { CN_CELLS_IDLE = 0, CN_CELLS_RUNNING, CN_CELLS_DONE, CN_CELLS_FAILED } cn_cells_state_t;
/* On-demand DTC read (ISO 14229 0x19 02, status mask 0x0C: pending+confirmed). One shot, app-triggered,
 * served through the poller's single outstanding-request slot -- never a second CAN transaction. */
typedef enum { CN_DTC_IDLE = 0, CN_DTC_RUNNING, CN_DTC_DONE, CN_DTC_FAILED } cn_dtc_state_t;

typedef struct {
    uint32_t next_due;
    uint8_t fail_streak;        /* consecutive failed requests: drives the per-DID backoff */
    uint8_t hard_streak;        /* consecutive hard NRC / malformed answers */
    bool local_unsup;           /* dropped by the poller until the car sleeps (mirrors the FSM's mark) */
    bool single_only;           /* a batch containing it failed: read alone from now on */
    bool in_queue;
    bool tried;                 /* batch mode: read (or refused / silent) in this session: not due again in this batch */
    bool have_ok;               /* 2026-12-08 interval honouring: a good answer is known ... */
    uint32_t last_ok_ms;        /* ... and arrived at this time (the value's receive stamp). Survive batch ends, profile changes and OFF;
                                 * cleared only when the car sleeps / the bus goes quiet (new_cycle) and at boot. */
} cn_pl_did_t;

typedef struct {
    uint8_t ecu;
    uint8_t n;
    uint8_t did_idx[CN_POLLER_MAX_BATCH];
    uint8_t req[1u + 2u * CN_POLLER_MAX_BATCH];
    uint8_t req_len;
    uint16_t resp_len;          /* exact length of a positive answer */
    uint32_t t_sent;            /* the value's receive time stamp: never later than the real read */
    bool resp_seen;
    bool pend78;
    uint32_t t_pend78;
    uint8_t n_pend78;
    bool is_cell;
    bool is_rcell;                  /* one cell of the cell range job (2026-12-08): did_idx[]/n are unused (n == 0), cell_idx is the cell */
    uint8_t cell_idx;
    bool is_dtc;                    /* 0x19 02 0C request, not a DID read: did_idx[]/n are unused (n == 0) */
} cn_pl_req_t;

typedef struct {
    cn_cells_state_t state;
    cn_cellpager_t *pager;
    uint16_t cells[CN_CELL_MAX];
    uint8_t pages[CN_MAX_DIDS];     /* table DID indexes of the cell pages, in table order */
    uint8_t n_pages, next_page, ok_pages;
    uint32_t started, next_at, t_first;
    bool have_t_first, page_pending;
    /* 2026-12-08, cell range job (tab->cellrange): one pass of the 108 cells in chunks, one chunk per requested batch */
    uint8_t cursor;                 /* next cell of the pass = cells attempted so far in the pass */
    bool pass_active;
    uint32_t pass_t0, chunk_t0;
    uint32_t pass_last;             /* 2026-12-10m: time of the last progress of the pass (a cell read, a chunk end, a stop): the pass ages by this idle time, not by its start */
    uint8_t fail_run;               /* failed reads in a row */
    bool stopped;                   /* 10n: the last job ended by a stop (cancel / session end), not by a failure */
} cn_pl_cells_t;

typedef struct {
    cn_dtc_state_t state;
    uint8_t ecu;
    uint8_t result[CN_ISOTP_MAX_PAYLOAD];  /* valid once DONE: raw 0x59 02 0C answer, SID echo included */
    uint16_t result_len;
    cn_uds_result_t fail_res;              /* valid once FAILED */
    uint8_t fail_nrc;                      /* valid once FAILED and fail_res == CN_UDS_RES_NRC */
    bool more;                             /* 2026-12-10i: valid once DONE: the ECU's list was longer than the ISO-TP buffer and was cut (whole records only) */
    uint16_t total_len;                    /* valid once DONE: the length of the ECU's whole answer (59 02 mask + records), as announced */
} cn_pl_dtc_t;

typedef struct cn_poller {
    cn_fsm_t *fsm;
    const cn_hal_t *hal;
    const cn_dtab_t *tab;
    cn_sigstore_t *store;
    cn_poller_cfg_t cfg;
    cn_dtab_err_t init_err;

    cn_pl_state_t st;
    cn_isotp_t it;
    cn_pl_req_t req;
    cn_isotp_err_t rx_err;          /* first ISO-TP error seen by the sink for the current request */
    cn_gate_result_t gate_verdict;  /* last verdict seen by the transmit wrapper */
    bool gate_hard_seen;
    uint8_t rbuf[CN_ISOTP_MAX_PAYLOAD];   /* the final answer, taken from ISO-TP inside the sink */
    size_t rlen;
    bool have_resp, pend_flood;
    bool rx_trunc;                  /* 2026-12-10i: the answer in rbuf was cut (a DTC list longer than the buffer); rx_total = the announced length */
    uint16_t rx_total;

    bool session;                   /* currently in a polling session */
    uint32_t gap_until;             /* no new request before this time */
    uint8_t eff_prof, last_eff;
    uint8_t rr;
    uint8_t queue[CN_POLLER_QUEUE_N];
    uint8_t q_head, q_n;
    cn_pl_did_t did[CN_MAX_DIDS];
    int8_t drive_did, charge_did;   /* bound DID rows (-1 = none) */
    bool derive_power, derive_delta;
    cn_pl_cells_t cells;
    cn_pl_dtc_t dtc;
    cn_poller_stats_t stats;
    /* round 4 */
    uint32_t state_next_at;         /* H-1: reduced mode: next state request not before */
    bool state_rr;                  /* H-1: which state DID is next in the reduced mode */
    bool reduced;                   /* H-1: reduced mode was active at the last step */
    uint32_t last_end_ms;           /* M-2: when the last transaction ended */
    uint32_t unsol_t0;              /* M-2: window start */
    uint8_t unsol_n;
    bool hold_active;               /* M-2: halted because of a foreign tester */
    uint32_t hold_until;
} cn_poller_t;

typedef enum {
    CN_POLLER_OK = 0,
    CN_POLLER_ERR_ARG,
    CN_POLLER_ERR_TABLE,            /* validation failed: see p->init_err */
    CN_POLLER_ERR_CORE_MISMATCH     /* fsm->tbl is not the table derived from `tab` */
} cn_poller_err_t;

/* Call after EVERY cn_fsm_boot() (a boot clears the FSM, including its RX sink and state bindings).
 * Validates the table, checks that the FSM was booted with cn_dtab_make_core(tab), binds the drive and
 * charge state DIDs (cn_fsm_bind_state_dids + cn_fsm_set_state_intervals) and installs the RX sink. */
cn_poller_err_t cn_poller_init(cn_poller_t *p, cn_fsm_t *fsm, const cn_dtab_t *tab, cn_sigstore_t *store,
                               const cn_poller_cfg_t *cfg);
void cn_poller_rx(void *ctx, const cn_can_frame_t *f);      /* cn_rx_sink_fn, installed by init */
void cn_poller_step(cn_poller_t *p);                        /* after every cn_fsm_tick(), every 10..100 ms */

bool cn_poller_busy(const cn_poller_t *p);                  /* a request is outstanding */
bool cn_poller_halted(const cn_poller_t *p);                /* a hard gate reject stopped it for this session */
bool cn_poller_reduced(const cn_poller_t *p);               /* H-1: only the state DIDs are polled (drive state unknown) */
bool cn_poller_foreign_hold(const cn_poller_t *p);          /* M-2: polling suspended because of unsolicited ECU-id frames */
const cn_poller_stats_t *cn_poller_stats(const cn_poller_t *p);
uint8_t cn_poller_eff_profile(const cn_poller_t *p);        /* cn_pl_profile_t in use */
bool cn_poller_did_usable(const cn_poller_t *p, uint8_t did_idx, uint32_t now);

/* Generic one-shot read request (bounded queue, deduplicated). Served before periodic reads, after the
 * drive / charge state DIDs. Returns false when the queue is full, the index is bad or already queued. */
bool cn_poller_enqueue(cn_poller_t *p, uint8_t did_idx);

/* Cell block (spec 1.7): reads every cell page DID once, in table order, at cell_gap_ms spacing, then
 * hands the cells to `pager` (cn_cellpager_begin). Bounded by n_pages requests and cell_max_ms. Only
 * starts while polling is permitted. Aborts at once, without a UDS report, when the FSM stops polling.
 *
 * 2026-12-08, tables with a cell RANGE (cn_dtab_t.cellrange; the car): the job reads ONE CELL PER REQUEST (22 hi lo, answer length exactly
 * rsp_len + 3) at min_gap_ms spacing, in chunks. It never opens a batch: it runs inside a batch the app requested, picks no periodic row
 * while it runs, and ends the chunk after cursor == count, after 10 s, or when less than 3 s remain to the batch cap; the pager then gets ALL
 * cells of the pass (unread = 0xFFFF) with the chunk trailer (cells attempted, pass complete), the state is DONE and the batch ends. The next
 * call continues the pass at the cursor (a new pass when none is active, the cursor is at the end or the pass is older than 180 s). A
 * failed read leaves the cell unread; three failed reads in a row fail the job and reset the pass. Any stop while it runs (the 15 s cap,
 * OFF, BLE loss, 12 V low, fault, ...) drops the request without a frame, fails the job and resets the pass: nothing continues by itself. */
bool cn_poller_cells_start(cn_poller_t *p, cn_cellpager_t *pager);
void cn_poller_cells_abort(cn_poller_t *p);
void cn_poller_cells_cancel(cn_poller_t *p);     /* 2026-12-10l: user stop: back to IDLE, the pass stays, no further request, sends nothing */
cn_cells_state_t cn_poller_cells_state(const cn_poller_t *p);
/* 2026-12-10h: read-only copy of the cell range job for the web page (cn_webjob / main.c web_post). Only for tables with a cell range (count 0
 * otherwise). have_pass: a pass exists (its cells are valid); unread cells are CN_CELL_NOT_READ; t_ms = when the first cell of the pass was read. */
typedef struct {
    cn_cells_state_t state;
    uint8_t count, attempted;
    bool complete, have_pass;
    bool stopped;                   /* 10n: IDLE because the job was stopped (user / STOP_JOB / session ended under it); the pass is kept (partial) */
    uint32_t t_ms;
    uint16_t mv[CN_CELL_MAX];
} cn_cells_view_t;
bool cn_poller_cells_view(const cn_poller_t *p, cn_cells_view_t *v);

/* On-demand DTC read (DTC_CORE_SCOPE.md): one shot, served like the cell block job -- only through the
 * poller's single outstanding-request slot, never a second CAN transaction. Mask 0x0C (pending+confirmed)
 * is fixed by the safety gate (cn_uds_gate.c); ecu_idx may be any ECU in `tab`. Refused while another DTC
 * read is already running, while not in a polling session, or while the poller is halted. */
bool cn_poller_dtc_start(cn_poller_t *p, uint8_t ecu_idx);
void cn_poller_dtc_abort(cn_poller_t *p);
void cn_poller_dtc_cancel(cn_poller_t *p);       /* 2026-12-10l: user stop / ECU switch: back to IDLE, a late answer is ignored, sends nothing */
cn_dtc_state_t cn_poller_dtc_state(const cn_poller_t *p);
/* Valid once state == CN_DTC_DONE: the raw ISO 14229 positive response (0x59 0x02 0x0C followed by zero or
 * more 4-byte records, DTC[3] + status byte). Valid once state == CN_DTC_FAILED: cn_poller_dtc_fail_nrc()
 * gives the NRC byte (meaningful only when the failure was an NRC; 0 otherwise -- timeout/ISO-TP error). */
const uint8_t *cn_poller_dtc_result(const cn_poller_t *p, uint16_t *len);
uint8_t cn_poller_dtc_fail_nrc(const cn_poller_t *p);
/* 2026-12-10i: valid once DONE. true = the ECU's list was longer than the buffer (125 bytes = 31 records) and only the first whole records are in the result;
 * *total_records (optional) = the number of records the ECU announced (its answer length minus 3, divided by 4). The status availability mask in the answer
 * (byte 2) is whatever the ECU reports (the car's gateway and cluster say 0xFF, the request mask was 0x0C): it is NOT compared with the request. */
bool cn_poller_dtc_more(const cn_poller_t *p, uint16_t *total_records);

#endif
