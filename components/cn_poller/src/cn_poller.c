/* SPDX-License-Identifier: Apache-2.0
 * UDS poller: scheduler, request/response client, decoder glue, cell block job.
 *
 * Safety structure (see README.md):
 *  - one request outstanding; a new one only after cn_fsm_request_permit() AND cn_gate_request()
 *  - frames leave ONLY through poll_gate_out() -> cn_can_tx_gate_submit() (hard rejects halt the poller)
 *  - ECU frames reach ISO-TP ONLY while a request is outstanding and the gate is open
 *  - a stop (gate closed / FSM left the polling states) drops the transaction at once, silently
 *  - every failed read is reported to the FSM; stop-caused aborts are not blamed on the ECU */
#include "cn_poller.h"

#include <string.h>

#define UDS_SID_RDBI 0x22u
#define UDS_POS_RDBI 0x62u
#define UDS_NEG 0x7Fu
#define UDS_NRC_PENDING 0x78u
#define SIG_HV_V 0x03u
#define SIG_HV_I 0x04u
#define SIG_HV_P 0x05u
#define SIG_CHARGE_POWER 0x14u
#define SIG_HVT_MIN 0x06u
#define SIG_HVT_MAX 0x07u
#define SIG_CELL_MIN 0x08u
#define SIG_CELL_MAX 0x09u
#define SIG_CELL_DELTA 0x0Au
#define SIG_CHARGE_STATE 0x13u
#define SIG_DRIVE_STATE 0x18u
#define POWER_WINDOW_MS 5000u        /* V and I read this far apart still give a power (2026-12-10l) */
#define CELL_DELTA_COHERENT_MS 15000u   /* min / max cell voltage read this far apart still give a delta (cells move slowly) */
#define HONOUR_SLACK_MS 1000u
#define CN_DTC_CAP_MS 12000u          /* overall bound of one fault-code read (request to answer, pendings included) */
#define CELL_CHUNK_MS 10000u          /* a chunk of the cell range job ends after this long ... */
#define CELL_MARGIN_MS 3000u          /* ... or when less than this is left to the batch cap */
#define CELL_PASS_MAX_AGE_MS 180000u  /* a pass idle (no cell read, no chunk end, no stop) for longer than this restarts at cell 0 (10m: was the age since the pass start, which reset a long resumed pass mid-run) */
#define CELL_FAIL_RUN_MAX 3u          /* failed reads in a row that fail the job */      /* a row is due in a batch when its last good answer is older than interval - 1 s */

static bool expired(uint32_t now, uint32_t t)
{
    return (int32_t)(now - t) >= 0;
}

static uint32_t now_ms(const cn_poller_t *p)
{
    return p->hal->clock_ms(p->hal->ctx);
}

void cn_poller_cfg_default(cn_poller_cfg_t *c)
{
    memset(c, 0, sizeof *c);
    c->min_gap_ms = 100u;
    c->settle_ms = 200u;
    c->p2_ms = CN_P2_MS;
    c->p2star_ms = CN_P2STAR_MS;
    c->max_pending78 = 8u;
    c->unsupported_after = 1u;
    c->malformed_after = 3u;
    c->max_batch = 1u;
    c->cell_gap_ms = 200u;
    c->cell_max_ms = 12000u;
    c->allow_mock = false;
    c->unknown_reduce_ms = CN_T_UNKNOWN_REDUCE_MS;
    c->unknown_gap_ms = CN_UNKNOWN_STATE_GAP_MS;
    c->gate_22_only = true;
    c->gate_22_only_set = true;
}

/* ---------------- small helpers ---------------- */

static uint8_t eff_profile(const cn_fsm_t *f)
{
    if (f->state == CN_ST_CHARGING_POLLING || f->profile == (uint8_t)CN_PROFILE_CHARGING) {
        return (uint8_t)CN_PL_CHG;
    }
    return f->profile == (uint8_t)CN_PROFILE_DRIVING ? (uint8_t)CN_PL_DRIVE : (uint8_t)CN_PL_DASH;
}

static bool is_state_did(const cn_poller_t *p, uint8_t i)
{
    return (int)i == (int)p->drive_did || (int)i == (int)p->charge_did;
}

bool cn_poller_did_usable(const cn_poller_t *p, uint8_t i, uint32_t now)
{
    if (p == NULL || i >= p->tab->n_dids) {
        return false;
    }
    return !p->did[i].local_unsup && cn_fsm_did_allowed(p->fsm, i, now);
}

static uint32_t backoff_ms(const cn_poller_t *p, uint8_t i, uint8_t streak)
{
    uint32_t base = p->tab->dids[i].interval_ms[p->eff_prof];
    if (base == 0u) {
        base = cn_dtab_max_interval(p->tab, i);
    }
    if (base < 1000u) {
        base = 1000u;
    }
    uint32_t sh = streak > 6u ? 6u : streak;
    uint64_t d = (uint64_t)base << sh;
    return d > CN_NRC_SKIP_MAX_MS ? CN_NRC_SKIP_MAX_MS : (uint32_t)d;
}

const cn_poller_stats_t *cn_poller_stats(const cn_poller_t *p) { return &p->stats; }
bool cn_poller_busy(const cn_poller_t *p) { return p->st == CN_PL_WAIT; }
bool cn_poller_halted(const cn_poller_t *p) { return p->st == CN_PL_HALTED; }
bool cn_poller_reduced(const cn_poller_t *p) { return p->reduced; }
bool cn_poller_foreign_hold(const cn_poller_t *p) { return p->hold_active; }
uint8_t cn_poller_eff_profile(const cn_poller_t *p) { return p->eff_prof; }
cn_cells_state_t cn_poller_cells_state(const cn_poller_t *p) { return p->cells.state; }
cn_dtc_state_t cn_poller_dtc_state(const cn_poller_t *p) { return p->dtc.state; }
uint8_t cn_poller_dtc_fail_nrc(const cn_poller_t *p) { return p->dtc.fail_nrc; }

bool cn_poller_dtc_more(const cn_poller_t *p, uint16_t *total_records)
{
    if (total_records != NULL) {
        *total_records = p->dtc.total_len >= 3u ? (uint16_t)((p->dtc.total_len - 3u) / 4u) : 0u;
    }
    return p->dtc.more;
}

const uint8_t *cn_poller_dtc_result(const cn_poller_t *p, uint16_t *len)
{
    if (len != NULL) {
        *len = p->dtc.result_len;
    }
    return p->dtc.result;
}

/* ---------------- queue ---------------- */

bool cn_poller_enqueue(cn_poller_t *p, uint8_t did_idx)
{
    if (p == NULL || did_idx >= p->tab->n_dids || p->q_n >= CN_POLLER_QUEUE_N || p->did[did_idx].in_queue) {
        return false;
    }
    p->queue[(p->q_head + p->q_n) % CN_POLLER_QUEUE_N] = did_idx;
    p->q_n++;
    p->did[did_idx].in_queue = true;
    return true;
}

static void queue_pop(cn_poller_t *p)
{
    if (p->q_n > 0u) {
        p->did[p->queue[p->q_head]].in_queue = false;
        p->q_head = (uint8_t)((p->q_head + 1u) % CN_POLLER_QUEUE_N);
        p->q_n--;
    }
}

static void queue_clear(cn_poller_t *p)
{
    while (p->q_n > 0u) {
        queue_pop(p);
    }
    p->q_head = 0;
}

/* ---------------- transmit wrapper: the only frame path, through the gate ---------------- */

static int poll_gate_out(void *ctx, const cn_can_frame_t *f)
{
    cn_poller_t *p = (cn_poller_t *)ctx;
    cn_gate_result_t r = cn_can_tx_gate_submit(&p->fsm->gate, f);
    if (r == CN_GATE_OK) {
        return 0;
    }
    p->gate_verdict = r;
    p->stats.last_gate = r;
    if (cn_gate_deny_is_hard(r)) {
        p->gate_hard_seen = true;
        p->stats.gate_hard++;
    } else {
        p->stats.gate_soft++;
    }
    return -1;
}

/* ---------------- cell block job ---------------- */

static bool has_cell_range(const cn_poller_t *p)
{
    return p->tab->cellrange.count != 0u;
}

/* a queued, not yet started page must not run any more */
static void cells_purge_queue(cn_poller_t *p)
{
    if (p->q_n > 0u) {
        uint8_t keep[CN_POLLER_QUEUE_N];
        uint8_t nk = 0;
        while (p->q_n > 0u) {
            uint8_t i = p->queue[p->q_head];
            queue_pop(p);
            if ((p->tab->dids[i].flags & CN_DIDF_CELLPAGE) == 0u) {
                keep[nk++] = i;
            }
        }
        for (uint8_t k = 0; k < nk; k++) {
            (void)cn_poller_enqueue(p, keep[k]);
        }
    }
}

static void cells_fail(cn_poller_t *p)
{
    if (p->cells.state == CN_CELLS_RUNNING) {
        p->cells.state = CN_CELLS_FAILED;
        p->cells.page_pending = false;
        p->stats.cell_jobs_failed++;
        p->cells.pass_active = false;               /* range job: every failure ends the pass, a new request starts at cell 0 */
        p->cells.cursor = 0;
        p->cells.fail_run = 0;
        p->cells.have_t_first = false;
        cells_purge_queue(p);
    }
}

/* the cell range job is over (a chunk ended, or it failed): this batch reads nothing more, the batch ends */
static void rcells_end_batch(cn_poller_t *p)
{
    for (uint8_t i = 0; i < p->tab->n_dids; i++) {
        p->did[i].tried = true;
    }
    if (p->fsm->batch_mode) {
        cn_fsm_batch_done(p->fsm);
    }
}

/* ---------------- DTC read job (DTC_CORE_SCOPE.md): one shot, app-triggered ---------------- */

static void dtc_fail(cn_poller_t *p, cn_uds_result_t res, uint8_t nrc)
{
    if (p->dtc.state == CN_DTC_RUNNING) {
        p->dtc.state = CN_DTC_FAILED;
        p->dtc.fail_res = res;
        p->dtc.fail_nrc = nrc;
    }
}

void cn_poller_cells_abort(cn_poller_t *p)
{
    if (p != NULL) {
        cells_fail(p);
    }
}

/* 2026-12-10l: the user stopped the cell check (web "Stop"). Unlike an abort this is not a failure: the pass (the cells read so far and the cursor)
 * stays for the view and for the next chunk, the state goes back to IDLE, nothing more is requested (the queued cell pages are dropped, the batch
 * ends). A request already on the bus cannot be unsent: its late answer is ignored (rcell_done returns for a state other than RUNNING). Sends nothing. */
void cn_poller_cells_cancel(cn_poller_t *p)
{
    if (p == NULL || p->cells.state != CN_CELLS_RUNNING) {
        return;
    }
    p->cells.state = CN_CELLS_IDLE;
    p->cells.stopped = true;                         /* 10n: shown as "stopped" (partial kept), never "failed" */
    p->cells.page_pending = false;
    p->cells.fail_run = 0;
    p->cells.pass_last = now_ms(p);
    cells_purge_queue(p);
    if (has_cell_range(p)) {
        rcells_end_batch(p);
    }
}

/* 2026-12-10l: the user stopped / switched the fault-code read: no further request, a late answer is ignored (finish_dtc_ok / dtc_fail need RUNNING). Sends nothing. */
void cn_poller_dtc_cancel(cn_poller_t *p)
{
    if (p != NULL && p->dtc.state == CN_DTC_RUNNING) {
        p->dtc.state = CN_DTC_IDLE;
        p->dtc.result_len = 0;
    }
}

bool cn_poller_cells_start(cn_poller_t *p, cn_cellpager_t *pager)
{
    if (p == NULL || pager == NULL || p->tab->cells.count == 0u || (p->cells.n_pages == 0u && !has_cell_range(p)) ||
        p->cells.state == CN_CELLS_RUNNING || !p->session || p->st == CN_PL_HALTED) {
        return false;
    }
    if (!cn_fsm_request_permit(p->fsm)) {
        return false;
    }
    uint32_t now = now_ms(p);
    if (has_cell_range(p)) {
        bool fresh = !p->cells.pass_active || p->cells.cursor >= p->tab->cellrange.count ||
                     (int32_t)(now - p->cells.pass_last) > (int32_t)CELL_PASS_MAX_AGE_MS;   /* idle time, 10m: a long pass with a stop in between is no mid-run reset */
        if (fresh) {
            for (unsigned i = 0; i < CN_CELL_MAX; i++) {
                p->cells.cells[i] = CN_CELL_NOT_READ;
            }
            p->cells.cursor = 0;
            p->cells.have_t_first = false;
            p->cells.pass_active = true;
            p->cells.pass_t0 = now;
            p->cells.pass_last = now;
        }
        p->cells.pager = pager;
        p->cells.chunk_t0 = now;
        p->cells.started = now;                      /* the hard bound (cfg.cell_max_ms) counts per chunk */
        p->cells.fail_run = 0;
        p->cells.page_pending = false;
        p->cells.stopped = false;
        p->cells.state = CN_CELLS_RUNNING;
        return true;
    }
    p->cells.stopped = false;
    for (unsigned i = 0; i < CN_CELL_MAX; i++) {
        p->cells.cells[i] = CN_CELL_NOT_READ;
    }
    p->cells.pager = pager;
    p->cells.next_page = 0;
    p->cells.ok_pages = 0;
    p->cells.started = now;
    p->cells.next_at = now;
    p->cells.have_t_first = false;
    p->cells.page_pending = false;
    p->cells.state = CN_CELLS_RUNNING;
    return true;
}

bool cn_poller_cells_view(const cn_poller_t *p, cn_cells_view_t *v)
{
    if (p == NULL || v == NULL) {
        return false;
    }
    memset(v, 0, sizeof *v);
    v->state = p->cells.state;
    v->stopped = p->cells.stopped && p->cells.state == CN_CELLS_IDLE;
    v->count = has_cell_range(p) ? p->tab->cellrange.count : 0u;
    v->have_pass = p->cells.pass_active && v->count != 0u;
    if (v->have_pass) {
        v->attempted = p->cells.cursor > v->count ? v->count : p->cells.cursor;
        v->complete = p->cells.cursor >= v->count;
        v->t_ms = p->cells.have_t_first ? p->cells.t_first : p->cells.pass_t0;
        memcpy(v->mv, p->cells.cells, sizeof v->mv);
    } else {
        for (unsigned i = 0; i < CN_CELL_MAX; i++) {
            v->mv[i] = CN_CELL_NOT_READ;
        }
    }
    return true;
}

void cn_poller_dtc_abort(cn_poller_t *p)
{
    if (p != NULL) {
        dtc_fail(p, CN_UDS_RES_ISOTP_ERR, 0);
    }
}

bool cn_poller_dtc_start(cn_poller_t *p, uint8_t ecu_idx)
{
    if (p == NULL || ecu_idx >= p->tab->n_ecus || p->dtc.state == CN_DTC_RUNNING || !p->session ||
        p->st == CN_PL_HALTED) {
        return false;
    }
    if (!cn_fsm_request_permit(p->fsm)) {
        return false;
    }
    p->dtc.state = CN_DTC_RUNNING;
    p->dtc.ecu = ecu_idx;
    p->dtc.result_len = 0;
    p->dtc.fail_res = CN_UDS_RES_OK;
    p->dtc.fail_nrc = 0;
    p->dtc.more = false;
    p->dtc.total_len = 0;
    return true;
}

static void cells_decode_page(cn_poller_t *p, uint8_t did_idx, const uint8_t *data, uint32_t t_sent)
{
    const cn_dtab_did_t *d = &p->tab->dids[did_idx];
    cn_dtab_rule_t r = p->tab->cells.rule;
    unsigned n = ((unsigned)d->rsp_len - r.offset) / r.len;
    for (unsigned k = 0; k < n; k++) {
        r.offset = (uint8_t)(p->tab->cells.rule.offset + k * p->tab->cells.rule.len);
        int64_t raw;
        uint16_t mv = CN_CELL_NOT_READ;
        if (cn_dtab_decode(&r, data, d->rsp_len, &raw) == CN_DEC_OK && raw >= (int64_t)CN_CELL_MV_MIN &&
            raw <= (int64_t)CN_CELL_MV_MAX) {
            mv = (uint16_t)raw;
        }
        unsigned ci = (unsigned)d->cell_first + k;
        if (ci < CN_CELL_MAX) {
            p->cells.cells[ci] = mv;
        }
    }
    if (!p->cells.have_t_first) {
        p->cells.have_t_first = true;
        p->cells.t_first = t_sent;
    }
    p->cells.ok_pages++;
}

/* a page request ended (ok = data valid) or was skipped (ok = false, data NULL) */
static void cells_page_done(cn_poller_t *p, uint8_t did_idx, bool ok, const uint8_t *data, uint32_t t_sent)
{
    if (p->cells.state != CN_CELLS_RUNNING || !p->cells.page_pending) {
        return;
    }
    p->cells.page_pending = false;
    p->cells.next_page++;
    p->cells.next_at = now_ms(p) + p->cfg.cell_gap_ms;
    if (ok && data != NULL) {
        cells_decode_page(p, did_idx, data, t_sent);
    }
}

/* the chunk of the cell range job is over: all cells of the pass go to the pager with the trailer, the batch ends */
static void rcells_finish_chunk(cn_poller_t *p, uint32_t now)
{
    cn_pl_cells_t *c = &p->cells;
    uint8_t count = p->tab->cellrange.count;
    bool complete = c->cursor >= count;
    if (cn_cellpager_begin_ex(c->pager, c->cells, count, c->have_t_first ? c->t_first : c->pass_t0, true, c->cursor, complete) < 0) {
        cells_fail(p);
        rcells_end_batch(p);
        return;
    }
    c->pass_last = now;
    if (complete) {                                  /* 2026-12-10h: CELL_COUNT = the cells of this pass that were read, with the pass time */
        unsigned nread = 0;
        for (unsigned i = 0; i < count; i++) {
            nread += c->cells[i] != CN_CELL_NOT_READ ? 1u : 0u;
        }
        if (nread != 0u) {
            (void)cn_sigstore_update_keep(p->store, 0x19u, (int64_t)nread, CN_SRC_UDS, c->have_t_first ? c->t_first : c->pass_t0, NULL);
        }
    }
    c->state = CN_CELLS_DONE;                        /* the pass (cursor, cells) stays for the next chunk */
    p->stats.cell_jobs_done++;
    rcells_end_batch(p);                             /* nothing periodic is read after the chunk: the batch ends */
}

/* idle step of the range job: end the chunk when it is time (cursor at the end, 10 s, less than 3 s to the batch cap) */
static void rcells_pump(cn_poller_t *p, uint32_t now)
{
    cn_pl_cells_t *c = &p->cells;
    bool end = c->cursor >= p->tab->cellrange.count || (int32_t)(now - c->chunk_t0) >= (int32_t)CELL_CHUNK_MS ||
               (p->fsm->batch_until != 0u && (int32_t)(p->fsm->batch_until - now) < (int32_t)CELL_MARGIN_MS);
    if (end) {
        rcells_finish_chunk(p, now);
    }
}

static void cells_pump(cn_poller_t *p, uint32_t now, bool can_push)
{
    cn_pl_cells_t *c = &p->cells;
    if (c->state != CN_CELLS_RUNNING) {
        return;
    }
    if (expired(now, c->started + p->cfg.cell_max_ms)) {
        cells_fail(p);
        if (has_cell_range(p)) {
            rcells_end_batch(p);                     /* the hard bound of a chunk: the job failed, nothing more is sent in this batch */
        }
        return;
    }
    if (has_cell_range(p)) {                         /* the chunks of the cell range job: see rcells_pump */
        if (can_push) {
            rcells_pump(p, now);
        }
        return;
    }
    if (!can_push || c->page_pending) {
        return;
    }
    if (c->next_page >= c->n_pages) {
        if (c->ok_pages > 0u &&
            cn_cellpager_begin(c->pager, c->cells, p->tab->cells.count, c->t_first) >= 0) {
            c->state = CN_CELLS_DONE;
            p->stats.cell_jobs_done++;
        } else {
            cells_fail(p);
        }
        return;
    }
    if (expired(now, c->next_at) && cn_poller_enqueue(p, c->pages[c->next_page])) {
        c->page_pending = true;
    }
}

/* ---------------- session handling ---------------- */

static void drop_transaction(cn_poller_t *p)
{
    p->last_end_ms = now_ms(p);
    cn_isotp_abort(&p->it);
    p->st = CN_PL_IDLE;
    p->have_resp = false;
    p->pend_flood = false;
    p->rlen = 0;
    p->rx_err = CN_ISOTP_OK;
}

static void abort_by_stop(cn_poller_t *p)
{
    /* The FSM closed the gate (which already dropped the authorisation). Nothing is sent, nothing
     * is reported: a stop is not an ECU failure. */
    p->stats.aborted_by_stop++;
    if (p->req.is_dtc) {
        dtc_fail(p, CN_UDS_RES_ISOTP_ERR, 0);   /* the app asked again: report it, don't leave it "running" forever */
    }
    drop_transaction(p);
}

static void update_state_intervals(cn_poller_t *p)
{
    if (p->drive_did < 0 || p->charge_did < 0) {                  /* fixed-profile mode: no state DIDs, the core keeps its defaults */
        cn_fsm_set_state_intervals(p->fsm, 0u, 0u);
        return;
    }
    /* L-3: the age window of the state values follows the ACTIVE profile interval, not the longest of all profiles */
    uint32_t dv = p->tab->dids[p->drive_did].interval_ms[p->eff_prof];
    uint32_t ch = p->tab->dids[p->charge_did].interval_ms[p->eff_prof];
    cn_fsm_set_state_intervals(p->fsm, dv, ch);
}

static void begin_session(cn_poller_t *p, uint32_t now)
{
    p->session = true;
    p->stats.sessions++;
    for (uint8_t i = 0; i < p->tab->n_dids; i++) {
        p->did[i].tried = false;
        if (p->did[i].fail_streak == 0u || expired(now, p->did[i].next_due)) {
            p->did[i].next_due = now;
        }
    }
    p->gap_until = now;
    p->last_eff = p->eff_prof = eff_profile(p->fsm);
    update_state_intervals(p);
    p->state_next_at = now;
    p->reduced = false;
    queue_clear(p);
    drop_transaction(p);
}

static void end_session(cn_poller_t *p)
{
    if (p->st == CN_PL_WAIT) {
        abort_by_stop(p);
    }
    drop_transaction(p);
    if (p->cells.state == CN_CELLS_RUNNING && has_cell_range(p) && p->fsm->last_stop == (uint8_t)CN_STOP_APP) {
        /* 10n (10m result E1): the session ended under a running cell chunk (stop reason CN_STOP_APP: the app left, the link dropped, profile switched to OFF; every other stop reason stays a failure). That is a stop,
         * not a failure: the cells read so far and the cursor are KEPT (partial, not complete), the state is "stopped". Nothing is sent. */
        p->cells.state = CN_CELLS_IDLE;
        p->cells.stopped = true;
        p->cells.page_pending = false;
        p->cells.fail_run = 0;
        p->cells.pass_last = now_ms(p);
    } else {
        cells_fail(p);
    }
    dtc_fail(p, CN_UDS_RES_ISOTP_ERR, 0);   /* armed but not yet started: the session ended under it */
    queue_clear(p);
    p->session = false;
}

static void new_cycle(cn_poller_t *p)
{
    for (uint8_t i = 0; i < p->tab->n_dids; i++) {
        p->did[i].local_unsup = false;
        p->did[i].single_only = false;
        p->did[i].fail_streak = 0;
        p->did[i].hard_streak = 0;
        p->did[i].have_ok = false;                  /* 2026-12-08: the car slept / the bus went quiet: everything is read again */
        p->did[i].last_ok_ms = 0;
    }
    /* 2026-12-10i: the cell pass is NOT reset here. On the silent bus of the car every batch end leads the FSM through LISTEN_ONLY_ASLEEP
     * (nothing else broadcasts), so this function ran between two chunks and the cell check started over at cell 0 after every chunk
     * (10h car test). A pass ends by its failure, by its age (CELL_PASS_MAX_AGE_MS, checked at every chunk start) or when it is complete. */
}

static void halt(cn_poller_t *p)
{
    /* hard gate reject: that is a bug, never a condition to retry. The FSM latched FAULT through its
     * hard callback; the poller stays down until the session ends. */
    cn_isotp_abort(&p->it);
    cn_gate_request_done(&p->fsm->gate);
    p->last_end_ms = now_ms(p);
    p->have_resp = false;
    p->st = CN_PL_HALTED;
}

/* ---------------- result handling ---------------- */

static void did_failed(cn_poller_t *p, uint8_t i, uint32_t now, bool alone)
{
    cn_pl_did_t *d = &p->did[i];
    if (alone) {
        if (d->fail_streak < 255u) {
            d->fail_streak++;
        }
        d->next_due = now + backoff_ms(p, i, d->fail_streak);
        d->tried = true;                          /* batch mode: one try per batch, a refused / silent DID does not hold it open */
    } else {
        d->single_only = true;                    /* a batch failed: find the culprit by reading alone */
        d->next_due = now + p->cfg.settle_ms;
    }
}

static void report_failure(cn_poller_t *p, cn_uds_result_t res, uint8_t nrc)
{
    const cn_pl_req_t *r = &p->req;
    uint8_t di = r->n == 1u ? r->did_idx[0] : (uint8_t)CN_DID_NONE;
    cn_fsm_report_uds(p->fsm, r->ecu, di, res, nrc);
}

/* a cell of the range job ended: ok = the answer was good (mv = the value, NOT_READ when implausible), otherwise the cell stays unread */
static void rcell_done(cn_poller_t *p, bool ok, uint16_t mv, uint32_t t_sent)
{
    cn_pl_cells_t *c = &p->cells;
    if (c->state != CN_CELLS_RUNNING) {
        return;
    }
    if (c->cursor < p->tab->cellrange.count) {
        c->cursor++;
    }
    c->pass_last = now_ms(p);
    if (ok) {
        c->cells[p->req.cell_idx] = mv;
        c->fail_run = 0;
        if (!c->have_t_first) {
            c->have_t_first = true;
            c->t_first = t_sent;
        }
    } else {
        c->fail_run++;
        if (c->fail_run >= CELL_FAIL_RUN_MAX) {
            cells_fail(p);                           /* three in a row: the job fails, the pass is reset, nothing more is sent: the batch ends */
            rcells_end_batch(p);
        }
    }
}

static void finish_failed(cn_poller_t *p, cn_uds_result_t res, uint8_t nrc, uint32_t now)
{
    cn_isotp_abort(&p->it);
    cn_gate_request_done(&p->fsm->gate);
    p->last_end_ms = now;
    p->st = CN_PL_IDLE;
    p->have_resp = false;
    p->pend_flood = false;
    switch (res) {
    case CN_UDS_RES_NRC: p->stats.nrc++; break;
    case CN_UDS_RES_TIMEOUT: p->stats.timeouts++; break;
    default: p->stats.isotp_errors++; break;
    }
    report_failure(p, res, nrc);
    if (p->req.is_dtc) {
        dtc_fail(p, res, nrc);
    }
    if (res == CN_UDS_RES_TIMEOUT && p->fsm->batch_mode && !p->req.is_dtc && !p->req.is_cell && !p->req.is_rcell) {
        /* 2026-12-08 (B.5.4, review S3: never a drive / charge state DID): a read that timed out says the ECU is silent (a charger without a session, a module that is off): the other
         * rows of that ECU are not asked in this batch, so a silent ECU costs one timeout per batch, not one per row */
        for (uint8_t j = 0; j < p->tab->n_dids; j++) {
            if (p->tab->dids[j].ecu == p->req.ecu && !is_state_did(p, j)) {
                p->did[j].tried = true;
            }
        }
    }
    if (p->req.is_rcell) {
        rcell_done(p, false, CN_CELL_NOT_READ, now);
    }
    bool alone = p->req.n == 1u;
    for (uint8_t k = 0; k < p->req.n; k++) {
        uint8_t i = p->req.did_idx[k];
        did_failed(p, i, now, alone);
        if (alone && res == CN_UDS_RES_NRC && nrc != 0x21u && nrc != 0x22u && !is_state_did(p, i)) {   /* H-1c: never drop a state DID for good */
            if (p->did[i].hard_streak < 255u) {
                p->did[i].hard_streak++;
            }
            if (p->did[i].hard_streak >= p->cfg.unsupported_after) {
                p->did[i].local_unsup = true;
            }
        }
        if (p->req.is_cell) {
            cells_page_done(p, i, false, NULL, 0);
        }
    }
    uint32_t until = now + p->cfg.settle_ms;
    if (expired(until, p->gap_until)) {
        p->gap_until = until;      /* keep the later of the two */
    }
}

static void malformed(cn_poller_t *p, uint32_t now)
{
    p->stats.malformed++;
    for (uint8_t k = 0; k < p->req.n; k++) {
        cn_pl_did_t *d = &p->did[p->req.did_idx[k]];
        if (p->req.n == 1u) {
            if (d->hard_streak < 255u) {
                d->hard_streak++;
            }
            if (d->hard_streak >= p->cfg.malformed_after && !is_state_did(p, p->req.did_idx[k])) {
                d->local_unsup = true;
            }
        }
    }
    finish_failed(p, CN_UDS_RES_ISOTP_ERR, 0, now);
}

static void store_signal(cn_poller_t *p, const cn_dtab_sig_t *s, const uint8_t *data, size_t n, uint32_t rx_ms,
                         uint8_t src)
{
    cn_sigstore_t *st = p->store;
    int64_t raw = 0;
    cn_dec_t dc = cn_dtab_decode(&s->rule, data, n, &raw);
    cn_sigentry_t *e = &st->e[s->sig_id];
    if (dc != CN_DEC_OK) {
        /* NA marker, or (cannot happen after validation + exact length) an undecodable field */
        if (cn_sigstore_set_na(st, s->sig_id, src, rx_ms) == CN_CODEC_OK) {
            p->stats.signals_na++;
        }
    } else {
        /* 2026-12-04: the car's display SOC byte 0xF1 (dashboard 100 %) decodes to 100.4 %: a small overshoot of the 0.1 % scale is 100.0 %, not a fault */
        if (s->sig_id == 0x01u && raw > 1000 && raw <= 1010) {
            raw = 1000;
        }
        bool bad = s->has_range && (raw < s->min_raw || raw > s->max_raw);
        if ((s->sig_id == SIG_DRIVE_STATE || s->sig_id == SIG_CHARGE_STATE) && !CN_STATE_VALID(s->state_map, raw)) {
            bad = true;                             /* M-4: not a defined state of the state map of the table: unknown */
        }
        /* 2026-12-10l: a truly impossible reading (out of range, state not in the map, counter backwards) is never shown as "invalid": the
         * previous value stays (it ages to STALE by itself), or the signal stays "no data". It is only counted. */
        cn_sigentry_t prev = *e;
        if (cn_sigstore_update(st, s->sig_id, raw, src, rx_ms) != CN_CODEC_OK) {
            return;                                 /* older than the stored sample: ignored */
        }
        if (bad || e->state == CN_Q_INVALID) {
            *e = prev;                              /* rejected: the old entry (or "no data") stays; an implausible counter does not become the maximum either */
            p->stats.signals_invalid++;
        } else if (e->state == CN_Q_VALID) {
            p->stats.signals_valid++;
        } else if (e->state == CN_Q_NA) {
            p->stats.signals_na++;
        }
    }
    /* vehicle state values go to the FSM: only a VALID value counts, everything else is "unknown" */
    if (s->sig_id == SIG_DRIVE_STATE || s->sig_id == SIG_CHARGE_STATE) {
        uint8_t v = (e->seen && e->rx_ms == rx_ms && e->state == CN_Q_VALID) ? e->val[0] : 0xFFu;
        if (s->sig_id == SIG_DRIVE_STATE) {
            cn_fsm_report_drive_state(p->fsm, v);
        } else {
            cn_fsm_report_charge_state(p->fsm, v);
        }
    }
}

static bool entry_ok(const cn_sigentry_t *e)
{
    return e->seen && e->state == CN_Q_VALID;
}

static uint8_t derived_src(const cn_sigentry_t *a, const cn_sigentry_t *b)
{
    return (a->source == CN_SRC_MOCK || b->source == CN_SRC_MOCK) ? CN_SRC_MOCK : CN_SRC_DERIVED;
}

static uint32_t older(const cn_sigentry_t *a, const cn_sigentry_t *b)
{
    return (int32_t)(a->rx_ms - b->rx_ms) <= 0 ? a->rx_ms : b->rx_ms;
}

static int16_t s16_of(const cn_sigentry_t *e) { return (int16_t)cn_get_u16(e->val); }

/* power = newest valid V x newest valid I.
 * 2026-12-10l (owner rule: "invalid" is never shown): V (1E3B) and I (1E3D) are two reads 0.5..1.5 s apart and a batch may stop between them, so the
 * old rule (both within 1 s, else mark INVALID) left the tiles "invalid". The voltage moves slowly: a V and an I read up to POWER_WINDOW_MS apart
 * give a good enough product. Outside the window, or with an input missing / NA, the previous power is left untouched (it ages to STALE by itself).
 * A product outside the signal range is rejected the same way (previous value kept). */
static void derive_power(cn_poller_t *p, uint32_t rx_now)
{
    cn_sigstore_t *st = p->store;
    const cn_sigentry_t *v = &st->e[SIG_HV_V];
    const cn_sigentry_t *i = &st->e[SIG_HV_I];
    bool fresh = (v->seen && v->rx_ms == rx_now) || (i->seen && i->rx_ms == rx_now);
    if (!fresh) {
        return;
    }
    int32_t gap = (int32_t)(v->rx_ms - i->rx_ms);
    if (entry_ok(v) && entry_ok(i) && gap >= -(int32_t)POWER_WINDOW_MS && gap <= (int32_t)POWER_WINDOW_MS) {
        int64_t prod = (int64_t)cn_get_u16(v->val) * (int64_t)s16_of(i);       /* 0.1 V x 0.1 A */
        int64_t q = prod / 1000;                                               /* 0.01 kW */
        int64_t rem = prod % 1000;
        if (rem >= 500) { q += 1; } else if (rem <= -500) { q -= 1; }
        /* CHARGE_POWER = max(0, -HV_POWER), the same source and the same time as the power it comes from (positive power = out of the pack = not charging = 0) */
        (void)cn_sigstore_update_keep(st, SIG_HV_P, q, derived_src(v, i), older(v, i), NULL);
        (void)cn_sigstore_update_keep(st, SIG_CHARGE_POWER, q < 0 ? -q : 0, derived_src(v, i), older(v, i), NULL);
    }
}

static void derive_cell_delta(cn_poller_t *p, uint32_t rx_now)
{
    cn_sigstore_t *st = p->store;
    const cn_sigentry_t *lo = &st->e[SIG_CELL_MIN];
    const cn_sigentry_t *hi = &st->e[SIG_CELL_MAX];
    bool fresh = (lo->seen && lo->rx_ms == rx_now) || (hi->seen && hi->rx_ms == rx_now);
    if (!fresh) {
        return;
    }
    /* 2026-12-09: cell voltages move slowly, so a min and a max read in two different batches (a batch cut by the cap, or the
     * two rows falling due in different ticks) still give a usable delta. Reads further apart than CELL_DELTA_COHERENT_MS leave the
     * last delta alone (it ages to STALE by itself); the delta is only INVALID when an input is invalid / not available, or when
     * min > max in two reads from the same cycle (a real contradiction). The old rule (1 s) marked it INVALID periodically. */
    bool ok = entry_ok(lo) && entry_ok(hi);
    int32_t gap = (int32_t)(lo->rx_ms - hi->rx_ms);
    bool loose = gap >= -(int32_t)CELL_DELTA_COHERENT_MS && gap <= (int32_t)CELL_DELTA_COHERENT_MS;
    if (ok && loose && cn_get_u16(hi->val) >= cn_get_u16(lo->val)) {
        int64_t d = (int64_t)cn_get_u16(hi->val) - (int64_t)cn_get_u16(lo->val);
        (void)cn_sigstore_update_keep(st, SIG_CELL_DELTA, d, derived_src(lo, hi), older(lo, hi), NULL);
    }
    /* every other case (an input NA / missing, reads further apart than the window, min > max): the last delta stays untouched (2026-12-10l: never INVALID) */
}

static void derive_all(cn_poller_t *p, uint32_t rx_now)
{
    /* 2026-12-10l: no min/max cross check that marks anything INVALID any more (min > max: both readings stay, the delta keeps its last value) */
    if (p->derive_power) {
        derive_power(p, rx_now);
    }
    if (p->derive_delta) {
        derive_cell_delta(p, rx_now);
    }
}

static void finish_ok(cn_poller_t *p, uint32_t now)
{
    const cn_pl_req_t *r = &p->req;
    const uint8_t *pl = p->rbuf;
    size_t pos = 1;
    cn_gate_request_done(&p->fsm->gate);
    cn_isotp_abort(&p->it);
    p->last_end_ms = now;
    p->st = CN_PL_IDLE;
    p->have_resp = false;
    p->stats.ok++;
    cn_fsm_report_uds(p->fsm, r->ecu, r->did_idx[0], CN_UDS_RES_OK, 0);
    for (uint8_t k = 0; k < r->n; k++) {
        uint8_t di = r->did_idx[k];
        const cn_dtab_did_t *d = &p->tab->dids[di];
        const uint8_t *data = &pl[pos + 2u];
        uint8_t src = d->prov == (uint8_t)CN_PROV_MOCK ? CN_SRC_MOCK : CN_SRC_UDS;
        for (uint8_t s = 0; s < p->tab->n_sigs; s++) {
            if (p->tab->sigs[s].did_idx == di) {
                store_signal(p, &p->tab->sigs[s], data, d->rsp_len, r->t_sent, src);
            }
        }
        if ((d->flags & CN_DIDF_CELLPAGE) != 0u) {
            cells_page_done(p, di, true, data, r->t_sent);
        }
        cn_pl_did_t *pd = &p->did[di];
        pd->fail_streak = 0;
        pd->hard_streak = 0;
        pd->tried = true;                         /* batch mode: read once in this batch (a fast interval does not make it due again) */
        pd->have_ok = true;                       /* interval honouring: the next batch reads this row only when this answer is old enough */
        pd->last_ok_ms = r->t_sent;
        uint32_t iv = d->interval_ms[p->eff_prof];
        pd->next_due = iv != 0u ? r->t_sent + iv : now + 1000u;
        pos += 2u + d->rsp_len;
    }
    derive_all(p, r->t_sent);
}

static void finish_rcell_ok(cn_poller_t *p, uint32_t now)
{
    const cn_pl_req_t *r = &p->req;
    const cn_dtab_cellrange_t *cr = &p->tab->cellrange;
    cn_gate_request_done(&p->fsm->gate);
    cn_isotp_abort(&p->it);
    p->last_end_ms = now;
    p->st = CN_PL_IDLE;
    p->have_resp = false;
    p->stats.ok++;
    cn_fsm_report_uds(p->fsm, r->ecu, (uint8_t)CN_DID_NONE, CN_UDS_RES_OK, 0);        /* ECU health only: a cell is no table row */
    int64_t raw = 0;
    uint16_t mv = CN_CELL_NOT_READ;
    if (cn_dtab_decode(&p->tab->cells.rule, &p->rbuf[3], cr->rsp_len, &raw) == CN_DEC_OK && raw >= (int64_t)CN_CELL_MV_MIN &&
        raw <= (int64_t)CN_CELL_MV_MAX) {
        mv = (uint16_t)raw;                          /* outside 2500..4300 mV the cell stays "not read" (the answer itself was good) */
    }
    rcell_done(p, true, mv, r->t_sent);
}

static void finish_dtc_ok(cn_poller_t *p, uint32_t now)
{
    cn_gate_request_done(&p->fsm->gate);
    cn_isotp_abort(&p->it);
    p->last_end_ms = now;
    p->st = CN_PL_IDLE;
    p->have_resp = false;
    p->stats.ok++;
    if (p->dtc.state != CN_DTC_RUNNING) {
        return;                                         /* 2026-12-10l: the read was cancelled while the answer was on its way: ignored */
    }
    size_t n = p->rlen;
    p->dtc.more = false;
    p->dtc.total_len = (uint16_t)n;
    if (p->rx_trunc) {                                  /* 2026-12-10i: a list longer than the buffer: the first whole records, and the flag */
        n = 3u + (((n > 3u ? n : 3u) - 3u) / 4u) * 4u;
        p->dtc.more = true;
        p->dtc.total_len = p->rx_total;
    }
    if (n > sizeof p->dtc.result) {
        n = sizeof p->dtc.result;                       /* never reached (the caller checked), kept as a bound */
    }
    memcpy(p->dtc.result, p->rbuf, n);
    p->dtc.result_len = (uint16_t)n;
    p->dtc.state = CN_DTC_DONE;
}

/* 0x19 02 0C answer: 0x59 0x02 0x0C followed by zero or more 4-byte records (DTC[3] + status byte). Unlike
 * a DID read the record count isn't known ahead of time, so there is no fixed resp_len to check against;
 * only the fixed 3-byte echo and a record area that is a whole number of 4-byte records are checked here.
 * The gate already refused every other 0x19 byte pattern (cn_uds_gate.c), so SID/subfunction/mask match. */
static void handle_dtc_response(cn_poller_t *p, uint32_t now)
{
    const uint8_t *pl = p->rbuf;
    size_t n = p->rlen;
    if (n >= 1u && pl[0] == UDS_NEG) {
        if (n != 3u || pl[1] != 0x19u) {
            malformed(p, now);
            return;
        }
        finish_failed(p, CN_UDS_RES_NRC, pl[2], now);
        return;
    }
    /* 2026-12-10i: byte 2 is the ECU's DTCStatusAvailabilityMask (ISO 14229-1 10.2), NOT an echo of the requested mask: the car's cluster answers
     * 03 59 02 FF (no codes) and the gateway 59 02 FF + records. A cut list (rx_trunc) has no whole-record length to check, its kept part is cut to whole records. */
    if (n < 3u || pl[0] != 0x59u || pl[1] != 0x02u || (!p->rx_trunc && ((n - 3u) % 4u) != 0u) || (p->rx_trunc && n < 7u) ||
        n > sizeof p->dtc.result) {
        malformed(p, now);
        return;
    }
    finish_dtc_ok(p, now);
}

/* one cell of the range job: 62 <did> <rsp_len data bytes>, exactly */
static void handle_rcell_response(cn_poller_t *p, uint32_t now)
{
    const cn_pl_req_t *r = &p->req;
    const uint8_t *pl = p->rbuf;
    size_t n = p->rlen;
    if (n >= 1u && pl[0] == UDS_NEG) {
        if (n != 3u || pl[1] != UDS_SID_RDBI) {
            malformed(p, now);
            return;
        }
        finish_failed(p, CN_UDS_RES_NRC, pl[2], now);
        return;
    }
    if (n != r->resp_len || n < 3u || pl[0] != UDS_POS_RDBI || pl[1] != r->req[1] || pl[2] != r->req[2]) {
        malformed(p, now);
        return;
    }
    finish_rcell_ok(p, now);
}

static void handle_response(cn_poller_t *p, uint32_t now)
{
    if (p->req.is_dtc) {
        handle_dtc_response(p, now);
        return;
    }
    if (p->req.is_rcell) {
        handle_rcell_response(p, now);
        return;
    }
    const cn_pl_req_t *r = &p->req;
    const uint8_t *pl = p->rbuf;
    size_t n = p->rlen;
    if (n >= 1u && pl[0] == UDS_NEG) {
        if (n != 3u || pl[1] != UDS_SID_RDBI) {
            malformed(p, now);
            return;
        }
        finish_failed(p, CN_UDS_RES_NRC, pl[2], now);
        return;
    }
    if (n != r->resp_len || n < 3u || pl[0] != UDS_POS_RDBI) {
        malformed(p, now);
        return;
    }
    size_t pos = 1;
    for (uint8_t k = 0; k < r->n; k++) {
        const cn_dtab_did_t *d = &p->tab->dids[r->did_idx[k]];
        if (pl[pos] != (uint8_t)(d->did >> 8) || pl[pos + 1u] != (uint8_t)(d->did & 0xFFu)) {
            malformed(p, now);
            return;
        }
        pos += 2u + d->rsp_len;
    }
    finish_ok(p, now);
}

/* ---------------- RX sink (runs inside cn_fsm_tick, owner task) ---------------- */

/* M-2: a frame with an ECU response id while no request of ours is outstanding and the gate is open (we are not waiting
 * for anything). Late answers of our own request are excluded by a short grace period after each transaction. After
 * CN_UNSOL_MAX such frames within CN_UNSOL_WINDOW_MS another tester is assumed: polling is suspended for CN_UNSOL_HOLD_MS. */
static void unsolicited(cn_poller_t *p)
{
    if (p->st != CN_PL_IDLE || !p->session || p->hold_active || !cn_gate_is_open(&p->fsm->gate)) {
        return;
    }
    uint32_t now = now_ms(p);
    if ((int32_t)(now - p->last_end_ms) < (int32_t)CN_UNSOL_GRACE_MS) {
        return;
    }
    p->stats.unsol_frames++;
    if (p->unsol_n == 0u || (int32_t)(now - p->unsol_t0) > (int32_t)CN_UNSOL_WINDOW_MS) {
        p->unsol_n = 0;
        p->unsol_t0 = now;
    }
    p->unsol_n++;
    if (p->unsol_n >= CN_UNSOL_MAX) {
        p->unsol_n = 0;
        p->hold_active = true;
        p->hold_until = now + CN_UNSOL_HOLD_MS;
        p->stats.foreign_halts++;
        cn_fsm_report_foreign_tester(p->fsm);
    }
}

void cn_poller_rx(void *ctx, const cn_can_frame_t *f)
{
    cn_poller_t *p = (cn_poller_t *)ctx;
    if (p->st != CN_PL_WAIT) {
        const cn_ecu_t *any = NULL;
        for (uint8_t i = 0; i < p->tab->n_ecus; i++) {
            if (p->tab->ecus[i].resp_id == f->id && p->tab->ecus[i].ext == f->ext) {
                any = &p->tab->ecus[i];
            }
        }
        if (any != NULL) {
            p->stats.rx_dropped_idle++;
            unsolicited(p);
        }
        return;
    }
    const cn_ecu_t *e = &p->tab->ecus[p->req.ecu];
    if (f->id != e->resp_id || f->ext != e->ext) {
        return;                                     /* foreign frame or another ECU */
    }
    if (!cn_gate_outstanding(&p->fsm->gate) || !cn_gate_is_open(&p->fsm->gate) || p->have_resp) {
        p->stats.rx_dropped_idle++;                 /* stop in progress, or the answer is complete already */
        return;
    }
    if (p->rx_err != CN_ISOTP_OK) {
        /* M-1: the receive of this request failed already; the transaction ends at the next step. Feeding more frames
         * (a repeated first frame) could make ISO-TP ask for another flow control, which the gate denies as HARD. */
        p->stats.rx_after_error++;
        p->stats.rx_dropped_idle++;
        return;
    }
    uint32_t now = now_ms(p);
    p->req.resp_seen = true;
    p->stats.rx_fed++;
    cn_isotp_err_t r = cn_isotp_on_frame(&p->it, f, now);
    if (r != CN_ISOTP_OK) {
        p->rx_err = r;
        return;
    }
    if (!cn_isotp_rx_ready(&p->it)) {
        return;
    }
    uint8_t buf[CN_ISOTP_MAX_PAYLOAD];
    size_t n = cn_isotp_take(&p->it, buf, sizeof buf);
    if (n == 0u) {
        return;
    }
    p->rx_trunc = cn_isotp_rx_was_truncated(&p->it, &p->rx_total) && p->req.is_dtc;     /* only a DTC list may be cut; any other cut answer is not stored as such */
    if (n == 3u && buf[0] == UDS_NEG && buf[1] == p->req.req[0] && buf[2] == UDS_NRC_PENDING) {   /* 2026-12-10i: the SID of OUR request (22 or 19): a 7F 19 78 was taken for the final NRC 0x78 */
        /* responsePending: keep waiting (bounded), never resend. Consumed here so that several
         * pending frames in one drain cannot trip ISO-TP's "unexpected frame". */
        p->stats.pending78++;
        p->req.pend78 = true;
        p->req.t_pend78 = now;                      /* 2026-12-10i: ISO 14229 - every 0x78 restarts P2* (10h: only the first one did); still bounded by max_pending78 and the overall cap below */
        if (p->req.n_pend78 < 255u) {
            p->req.n_pend78++;
        }
        if (p->req.n_pend78 > p->cfg.max_pending78) {
            p->pend_flood = true;
        }
        return;
    }
    memcpy(p->rbuf, buf, n);
    p->rlen = n;
    p->have_resp = true;
}

/* ---------------- request selection and start ---------------- */

static bool due_periodic(const cn_poller_t *p, uint8_t i, uint32_t now)
{
    const cn_dtab_did_t *d = &p->tab->dids[i];
    if ((d->flags & CN_DIDF_CELLPAGE) != 0u || d->interval_ms[p->eff_prof] == 0u) {
        return false;
    }
    if (p->fsm->batch_mode) {
        if (p->did[i].tried) {
            return false;
        }
        /* 2026-12-08, interval honouring (change spec B.5): in a requested batch a row with a good answer is due again only when that
         * answer is at least (interval of the ACTIVE profile - 1 s) old. Never answered rows and rows in a failure backoff keep the
         * next_due rule (the backoff). The times survive batch ends and profile changes, so a batch reads only what is due. */
        if (p->did[i].have_ok && p->did[i].fail_streak == 0u && !is_state_did(p, i)) {
            uint32_t iv = d->interval_ms[p->eff_prof];
            uint32_t need = iv > HONOUR_SLACK_MS ? iv - HONOUR_SLACK_MS : 0u;
            if ((int32_t)(now - p->did[i].last_ok_ms) < (int32_t)need) {
                return false;
            }
            return cn_poller_did_usable(p, i, now);
        }
    }
    return expired(now, p->did[i].next_due) && cn_poller_did_usable(p, i, now);
}

static uint32_t overdue(const cn_poller_t *p, uint8_t i, uint32_t now)
{
    int32_t o = (int32_t)(now - p->did[i].next_due);
    return o < 0 ? 0u : (uint32_t)o;
}

/* H-1 reduced mode: the drive / charge state DIDs ONLY, at most one request per cfg.unknown_gap_ms, alternating */
static bool pick_reduced(cn_poller_t *p, uint32_t now, uint8_t *sel, uint8_t *n)
{
    *n = 0;
    if (!expired(now, p->state_next_at)) {
        return false;
    }
    int cand[2] = { p->drive_did, p->charge_did };
    for (unsigned k = 0; k < 2u; k++) {
        int c = cand[(k + (p->state_rr ? 1u : 0u)) & 1u];
        if (c >= 0 && cn_poller_did_usable(p, (uint8_t)c, now)) {
            sel[0] = (uint8_t)c;
            *n = 1;
            p->state_rr = !p->state_rr;
            return true;
        }
    }
    return false;
}

/* 10t: read order inside a DRIVING batch. The values the app shows first and fastest come first: SOC, speed, HV voltage / current (not in the DRIVING set today, listed
 * so that they would come before the temperatures), range, energy content, odometer, then the temperatures. Lower rank = earlier. Only the ORDER of the reads of one batch
 * changes: every DID is still read once, the set, the intervals, the 500 ms spacing, the gate and every stop rule are untouched, and the BLE signal records are keyed by
 * signal id (cn_vdata_next walks the ids), so no wire byte moves. SOC stays the first read (it is on the BMS like before: a negative answer to the first request stops the
 * batch, rule of 10r). Any other DID (and every other profile) has rank 255 = the old rule (most overdue first, round robin). */
static uint8_t drive_rank(const cn_poller_t *p, uint8_t i)
{
    if (p->eff_prof != (uint8_t)CN_PL_DRIVE) {
        return 255u;
    }
    switch (p->tab->dids[i].did) {
    case 0x028Cu: return 0u;      /* SOC */
    case 0xF40Du: return 1u;      /* speed */
    case 0x1E3Bu: return 2u;      /* HV voltage */
    case 0x1E3Du: return 3u;      /* HV current */
    case 0x2AB6u: return 4u;      /* range */
    case 0x2AB8u: return 5u;      /* energy content */
    case 0x295Au: return 6u;      /* odometer */
    case 0x2609u: return 7u;      /* outside temperature */
    case 0x1E0Eu: return 8u;      /* battery temperature max */
    case 0x1E0Fu: return 9u;      /* battery temperature min */
    default: return 255u;
    }
}

/* Fills sel[0..*n); *from_queue = the primary comes from the queue head (popped by the caller on success) */
static bool pick(cn_poller_t *p, uint32_t now, uint8_t *sel, uint8_t *n, bool *from_queue)
{
    const cn_dtab_t *t = p->tab;
    *n = 0;
    *from_queue = false;
    /* 1. drive / charge state first: the FSM needs them fresher than 3 x interval */
    int best = -1;
    uint32_t best_o = 0;
    int cand[2] = { p->drive_did, p->charge_did };
    for (unsigned k = 0; k < 2u; k++) {
        if (cand[k] >= 0 && due_periodic(p, (uint8_t)cand[k], now)) {
            uint32_t o = overdue(p, (uint8_t)cand[k], now);
            if (best < 0 || o > best_o) {
                best = cand[k];
                best_o = o;
            }
        }
    }
    if (best >= 0) {
        sel[0] = (uint8_t)best;
        *n = 1;
        return true;
    }
    /* 2. queue head (cell pages wait for their pacing; unusable heads are dropped) */
    while (p->q_n > 0u) {
        uint8_t i = p->queue[p->q_head];
        bool is_cell = (t->dids[i].flags & CN_DIDF_CELLPAGE) != 0u;
        if (is_cell && !expired(now, p->cells.next_at)) {
            break;
        }
        if (!cn_poller_did_usable(p, i, now)) {
            queue_pop(p);
            if (is_cell) {
                cells_page_done(p, i, false, NULL, 0);
            }
            continue;
        }
        sel[0] = i;
        *n = 1;
        *from_queue = true;
        return true;
    }
    /* 3. periodic: most overdue first, round robin from the last served DID breaks ties */
    best = -1;
    best_o = 0;
    uint8_t best_rk = 255u;
    for (uint8_t k = 0; k < t->n_dids; k++) {
        uint8_t i = (uint8_t)((p->rr + 1u + k) % t->n_dids);
        if (!due_periodic(p, i, now)) {
            continue;
        }
        uint32_t o = overdue(p, i, now);
        uint8_t rk = drive_rank(p, i);
        if (best < 0 || rk < best_rk || (rk == best_rk && o > best_o)) {      /* 10t: the DRIVING order first, then the old rule */
            best = (int)i;
            best_o = o;
            best_rk = rk;
        }
    }
    if (best < 0) {
        return false;
    }
    sel[0] = (uint8_t)best;
    *n = 1;
    const cn_dtab_did_t *d0 = &t->dids[best];
    if (p->cfg.max_batch > 1u && (d0->flags & CN_DIDF_NO_BATCH) == 0u && !p->did[best].single_only &&
        !is_state_did(p, (uint8_t)best)) {
        unsigned resp = 1u + 2u + d0->rsp_len;
        for (uint8_t k = 0; k < t->n_dids && *n < p->cfg.max_batch && *n < CN_MAX_DIDS_PER_REQ; k++) {
            uint8_t i = (uint8_t)((p->rr + 1u + k) % t->n_dids);
            const cn_dtab_did_t *d = &t->dids[i];
            if ((int)i == best || d->ecu != d0->ecu || (d->flags & CN_DIDF_NO_BATCH) != 0u || p->did[i].single_only ||
                is_state_did(p, i) || !due_periodic(p, i, now) || resp + 2u + d->rsp_len > CN_ISOTP_MAX_PAYLOAD) {
                continue;
            }
            sel[(*n)++] = i;
            resp += 2u + d->rsp_len;
        }
    }
    return true;
}

static uint32_t soft_gap(cn_poller_t *p, cn_gate_result_t g)
{
    switch (g) {
    case CN_GATE_DENY_CYCLE_CAP: return 1000u;
    case CN_GATE_DENY_RATE_GAP:
    case CN_GATE_DENY_RATE_WINDOW: return p->cfg.min_gap_ms;
    default: return 100u;
    }
}

/* One shot, direct dispatch: not a DID read (no did_idx entries, r.n stays 0), fixed 3-byte request, any
 * ECU already configured in the table. A start failure (soft or hard gate deny, or an ISO-TP send error)
 * is reported to the app at once as FAILED: this is an on-demand read, not a periodic poll, so there is no
 * silent background retry -- the app already has the trigger to ask again. */
static void start_dtc_request(cn_poller_t *p, uint32_t now)
{
    cn_pl_req_t r;
    memset(&r, 0, sizeof r);
    r.ecu = p->dtc.ecu;
    r.req[0] = 0x19u;
    r.req[1] = 0x02u;
    r.req[2] = CN_UDS_DTC_STATUS_MASK;
    r.req_len = 3u;
    r.is_dtc = true;

    cn_gate_result_t g = cn_gate_request(&p->fsm->gate, r.ecu, r.req, r.req_len, now);
    if (g != CN_GATE_OK) {
        p->stats.last_gate = g;
        if (cn_gate_deny_is_hard(g)) {
            p->stats.gate_hard++;
            p->st = CN_PL_HALTED;
        } else {
            p->stats.gate_soft++;
            p->gap_until = now + soft_gap(p, g);
        }
        dtc_fail(p, CN_UDS_RES_ISOTP_ERR, 0);
        return;
    }
    r.t_sent = now;
    p->req = r;
    p->st = CN_PL_WAIT;
    p->have_resp = false;
    p->pend_flood = false;
    p->rlen = 0;
    p->rx_err = CN_ISOTP_OK;
    p->gate_verdict = CN_GATE_OK;
    p->gate_hard_seen = false;
    p->gap_until = now + p->cfg.min_gap_ms;
    p->stats.requests++;
    if (p->stats.max_outstanding < 1u) {
        p->stats.max_outstanding = 1u;
    }
    const cn_ecu_t *e = &p->tab->ecus[r.ecu];
    cn_isotp_init(&p->it, e->req_id, e->resp_id, e->ext, poll_gate_out, p);
    cn_isotp_set_rx_truncate(&p->it, true);        /* 2026-12-10i: a DTC list longer than the buffer is cut, not refused with an overflow */
    p->rx_trunc = false;
    cn_isotp_err_t se = cn_isotp_send(&p->it, r.req, r.req_len, now);
    if (se != CN_ISOTP_OK) {
        if (p->gate_hard_seen) {
            halt(p);
        } else if (!cn_fsm_is_polling(p->fsm) || !cn_gate_is_open(&p->fsm->gate)) {
            abort_by_stop(p);
        } else {
            finish_failed(p, CN_UDS_RES_ISOTP_ERR, 0, now);
        }
    }
}

/* One cell of the range job: 22 hi lo, direct dispatch (no table row, r.n stays 0). A soft deny waits and tries again (the chunk is bounded in
 * time); a hard deny halts the poller like any other request. */
static void start_rcell_request(cn_poller_t *p, uint32_t now)
{
    const cn_dtab_cellrange_t *cr = &p->tab->cellrange;
    uint16_t did = (uint16_t)(cr->did_first + p->cells.cursor);
    cn_pl_req_t r;
    memset(&r, 0, sizeof r);
    r.ecu = cr->ecu;
    r.req[0] = UDS_SID_RDBI;
    r.req[1] = (uint8_t)(did >> 8);
    r.req[2] = (uint8_t)(did & 0xFFu);
    r.req_len = 3u;
    r.resp_len = (uint16_t)(3u + cr->rsp_len);
    r.is_rcell = true;
    r.cell_idx = p->cells.cursor;

    cn_gate_result_t g = cn_gate_request(&p->fsm->gate, r.ecu, r.req, r.req_len, now);
    if (g != CN_GATE_OK) {
        p->stats.last_gate = g;
        if (cn_gate_deny_is_hard(g)) {
            p->stats.gate_hard++;
            p->st = CN_PL_HALTED;
        } else {
            p->stats.gate_soft++;
            p->gap_until = now + soft_gap(p, g);
        }
        return;
    }
    r.t_sent = now;
    p->req = r;
    p->st = CN_PL_WAIT;
    p->have_resp = false;
    p->pend_flood = false;
    p->rlen = 0;
    p->rx_err = CN_ISOTP_OK;
    p->gate_verdict = CN_GATE_OK;
    p->gate_hard_seen = false;
    p->gap_until = now + p->cfg.min_gap_ms;
    p->stats.requests++;
    if (p->stats.max_outstanding < 1u) {
        p->stats.max_outstanding = 1u;
    }
    const cn_ecu_t *e = &p->tab->ecus[r.ecu];
    cn_isotp_init(&p->it, e->req_id, e->resp_id, e->ext, poll_gate_out, p);
    cn_isotp_err_t se = cn_isotp_send(&p->it, r.req, r.req_len, now);
    if (se != CN_ISOTP_OK) {
        if (p->gate_hard_seen) {
            halt(p);
        } else if (!cn_fsm_is_polling(p->fsm) || !cn_gate_is_open(&p->fsm->gate)) {
            abort_by_stop(p);
        } else {
            finish_failed(p, CN_UDS_RES_ISOTP_ERR, 0, now);
        }
    }
}

static void start_request(cn_poller_t *p, uint32_t now, const uint8_t *sel, uint8_t n, bool from_queue)
{
    const cn_dtab_t *t = p->tab;
    cn_pl_req_t r;
    memset(&r, 0, sizeof r);
    r.ecu = t->dids[sel[0]].ecu;
    r.n = n;
    r.req[0] = UDS_SID_RDBI;
    r.resp_len = 1;
    for (uint8_t k = 0; k < n; k++) {
        r.did_idx[k] = sel[k];
        r.req[1u + 2u * k] = (uint8_t)(t->dids[sel[k]].did >> 8);
        r.req[2u + 2u * k] = (uint8_t)(t->dids[sel[k]].did & 0xFFu);
        r.resp_len = (uint16_t)(r.resp_len + 2u + t->dids[sel[k]].rsp_len);
    }
    r.req_len = (uint8_t)(1u + 2u * n);
    r.is_cell = (t->dids[sel[0]].flags & CN_DIDF_CELLPAGE) != 0u;

    cn_gate_result_t g = cn_gate_request(&p->fsm->gate, r.ecu, r.req, r.req_len, now);
    if (g != CN_GATE_OK) {
        p->stats.last_gate = g;
        if (cn_gate_deny_is_hard(g)) {
            p->stats.gate_hard++;
            p->st = CN_PL_HALTED;                  /* the FSM latches FAULT through its hard callback */
        } else {
            p->stats.gate_soft++;
            p->gap_until = now + soft_gap(p, g);
        }
        return;
    }
    if (from_queue) {
        queue_pop(p);
    }
    r.t_sent = now;
    p->req = r;
    p->st = CN_PL_WAIT;
    p->have_resp = false;
    p->pend_flood = false;
    p->rlen = 0;
    p->rx_err = CN_ISOTP_OK;
    p->gate_verdict = CN_GATE_OK;
    p->gate_hard_seen = false;
    p->gap_until = now + p->cfg.min_gap_ms;
    p->rr = sel[0];
    p->stats.requests++;
    if (p->stats.max_outstanding < 1u) {
        p->stats.max_outstanding = 1u;
    }
    const cn_ecu_t *e = &t->ecus[r.ecu];
    cn_isotp_init(&p->it, e->req_id, e->resp_id, e->ext, poll_gate_out, p);
    cn_isotp_err_t se = cn_isotp_send(&p->it, r.req, r.req_len, now);
    if (se != CN_ISOTP_OK) {
        if (p->gate_hard_seen) {
            halt(p);
        } else if (!cn_fsm_is_polling(p->fsm) || !cn_gate_is_open(&p->fsm->gate)) {
            abort_by_stop(p);
        } else {
            finish_failed(p, CN_UDS_RES_ISOTP_ERR, 0, now);
        }
    }
}

static void service_wait(cn_poller_t *p, uint32_t now)
{
    cn_gate_t *gate = &p->fsm->gate;
    if (!cn_gate_outstanding(gate) || !cn_gate_is_open(gate) || !cn_fsm_is_polling(p->fsm)) {
        abort_by_stop(p);
        return;
    }
    cn_isotp_err_t pe = cn_isotp_poll(&p->it, now);        /* N_Bs / N_Cr timeouts and STmin pacing */
    if (p->gate_hard_seen) {
        halt(p);
        return;
    }
    if (pe != CN_ISOTP_OK || p->rx_err != CN_ISOTP_OK) {
        finish_failed(p, CN_UDS_RES_ISOTP_ERR, 0, now);
        return;
    }
    if (p->have_resp) {
        handle_response(p, now);
        return;
    }
    uint32_t cap = p->req.t_sent + p->cfg.p2star_ms + CN_ISOTP_N_CR_MS;
    if (p->req.is_dtc) {
        cap = p->req.t_sent + CN_DTC_CAP_MS;          /* 2026-12-10i: a fault-code read may be answered slowly (the battery ECU: pending first); inside the 15 s batch cap */
    }
    uint32_t dl = cap;
    if (p->req.pend78) {
        dl = p->req.t_pend78 + p->cfg.p2star_ms;
    } else if (!p->req.resp_seen) {
        dl = p->req.t_sent + p->cfg.p2_ms;
    }
    if (p->pend_flood || expired(now, dl) || expired(now, cap)) {
        finish_failed(p, CN_UDS_RES_TIMEOUT, 0, now);
    }
}

/* ---------------- main step ---------------- */

void cn_poller_step(cn_poller_t *p)
{
    cn_fsm_t *f = p->fsm;
    uint32_t now = now_ms(p);
    bool polling = cn_fsm_is_polling(f) && cn_gate_is_open(&f->gate);
    if (!polling) {
        if (p->session) {
            end_session(p);
        }
        if (f->state == CN_ST_LISTEN_ONLY_ASLEEP || f->state == CN_ST_ADAPTER_SLEEP) {
            new_cycle(p);                           /* "until the next deep sleep" */
        }
        if (p->st == CN_PL_HALTED) {
            p->st = CN_PL_IDLE;
        }
        return;
    }
    p->eff_prof = eff_profile(f);
    if (!p->session) {
        begin_session(p, now);
    }
    if (p->eff_prof != p->last_eff) {
        for (uint8_t i = 0; i < p->tab->n_dids; i++) {
            uint32_t iv = p->tab->dids[i].interval_ms[p->eff_prof];
            if (iv != 0u && (int32_t)(p->did[i].next_due - (now + iv)) > 0) {
                p->did[i].next_due = now + iv;
            }
        }
        p->last_eff = p->eff_prof;
        update_state_intervals(p);
    }
    if (p->st == CN_PL_HALTED) {
        return;
    }
    if (p->st == CN_PL_WAIT) {
        service_wait(p, now);
        cells_pump(p, now, false);
        return;
    }
    if (p->hold_active) {
        if (!expired(now, p->hold_until)) {
            return;                                 /* M-2: another tester on our ids: stay silent */
        }
        p->hold_active = false;
        p->unsol_n = 0;
    }
    /* H-1: unknown drive state for long enough: nothing but the state DIDs, rarely (the FSM stops polling at the cap) */
    p->reduced = cn_fsm_state_unknown_ms(f) >= p->cfg.unknown_reduce_ms;
    if (p->reduced) {
        cells_fail(p);                              /* no cell job; queued one-shot reads wait */
        dtc_fail(p, CN_UDS_RES_TIMEOUT, 0);          /* the car went state-unknown for too long: not an ECU failure */
    } else {
        cells_pump(p, now, true);
    }
    if (!expired(now, p->gap_until) || f->profile == (uint8_t)CN_PROFILE_OFF) {
        return;
    }
    if (!cn_fsm_request_permit(f)) {
        return;
    }
    if (p->dtc.state == CN_DTC_RUNNING) {
        start_dtc_request(p, now);                   /* on-demand: ahead of the regular periodic queue */
        return;
    }
    if (p->cells.state == CN_CELLS_RUNNING && has_cell_range(p)) {
        start_rcell_request(p, now);                 /* 2026-12-08: while the cell job runs, only cells are read (no periodic row) */
        return;
    }
    uint8_t sel[CN_POLLER_MAX_BATCH];
    uint8_t n = 0;
    bool from_queue = false;
    bool got = p->reduced ? pick_reduced(p, now, sel, &n) : pick(p, now, sel, &n, &from_queue);
    if (!got) {
        /* 2026-12-04: the polling is a requested batch of reads. Every read of the active set was due when the session began; when none
         * is due any more (each was answered, refused or backed off) and nothing else runs, the batch is complete: the core ends
         * polling by itself and nothing is sent until the next request. */
        if (!p->reduced && p->st == CN_PL_IDLE && p->q_n == 0u && p->cells.state != CN_CELLS_RUNNING &&
            p->dtc.state != CN_DTC_RUNNING) {
            cn_fsm_batch_done(f);
        }
        return;
    }
    start_request(p, now, sel, n, from_queue);
    if (p->reduced && p->st == CN_PL_WAIT) {
        p->state_next_at = now + p->cfg.unknown_gap_ms;
        p->stats.reduced_requests++;
    }
}

/* ---------------- init ---------------- */

static bool core_matches(const cn_fsm_t *f, const cn_dtab_t *t)
{
    const cn_tables_t *c = f->tbl;
    if (c == NULL || c->ecus == NULL || c->dids == NULL || c->n_dids != t->n_dids || c->n_ecus != t->n_ecus) {
        return false;
    }
    for (uint8_t i = 0; i < t->n_ecus; i++) {
        if (c->ecus[i].req_id != t->ecus[i].req_id || c->ecus[i].resp_id != t->ecus[i].resp_id ||
            c->ecus[i].ext != t->ecus[i].ext) {
            return false;
        }
    }
    for (uint8_t i = 0; i < t->n_dids; i++) {
        if (c->dids[i].did != t->dids[i].did || c->dids[i].ecu != t->dids[i].ecu) {
            return false;
        }
    }
    /* the gate's DID range must be exactly the table's cell range (2026-12-08): else the poller would read what the gate refuses, or the gate
     * would allow what the poller never reads */
    if (c->range.count != t->cellrange.count ||
        (t->cellrange.count != 0u && (c->range.did_first != t->cellrange.did_first || c->range.ecu != t->cellrange.ecu))) {
        return false;
    }
    return true;
}

cn_poller_err_t cn_poller_init(cn_poller_t *p, cn_fsm_t *fsm, const cn_dtab_t *tab, cn_sigstore_t *store,
                               const cn_poller_cfg_t *cfg)
{
    if (p == NULL || fsm == NULL || tab == NULL || store == NULL || fsm->hal == NULL) {
        return CN_POLLER_ERR_ARG;
    }
    memset(p, 0, sizeof *p);
    p->fsm = fsm;
    p->hal = fsm->hal;
    p->tab = tab;
    p->store = store;
    if (cfg != NULL) {
        p->cfg = *cfg;
    } else {
        cn_poller_cfg_default(&p->cfg);
    }
    if (p->cfg.max_batch < 1u) {
        p->cfg.max_batch = 1u;
    }
    if (p->cfg.max_batch > CN_POLLER_MAX_BATCH) {
        p->cfg.max_batch = CN_POLLER_MAX_BATCH;
    }
    if (p->cfg.min_gap_ms < CN_MIN_REQ_GAP_MS) {
        p->cfg.min_gap_ms = CN_MIN_REQ_GAP_MS;     /* never below the gate's own floor */
    }
    if (p->cfg.unknown_reduce_ms == 0u) {
        p->cfg.unknown_reduce_ms = CN_T_UNKNOWN_REDUCE_MS;
    }
    if (p->cfg.unknown_gap_ms < 1000u) {
        p->cfg.unknown_gap_ms = p->cfg.unknown_gap_ms == 0u ? CN_UNKNOWN_STATE_GAP_MS : 1000u;
    }
    if (p->cfg.unsupported_after < 1u) {
        p->cfg.unsupported_after = 1u;
    }
    if (p->cfg.malformed_after < 1u) {
        p->cfg.malformed_after = 1u;
    }
    p->init_err = cn_dtab_validate(tab, p->cfg.allow_mock);
    if (p->init_err != CN_DTAB_OK) {
        return CN_POLLER_ERR_TABLE;
    }
    if (!core_matches(fsm, tab)) {
        return CN_POLLER_ERR_CORE_MISMATCH;
    }
    p->drive_did = (int8_t)cn_dtab_find_did_by_signal(tab, SIG_DRIVE_STATE);
    p->charge_did = (int8_t)cn_dtab_find_did_by_signal(tab, SIG_CHARGE_STATE);
    p->derive_power = cn_dtab_find_did_by_signal(tab, SIG_HV_V) >= 0 && cn_dtab_find_did_by_signal(tab, SIG_HV_I) >= 0 &&
                      cn_dtab_find_did_by_signal(tab, SIG_HV_P) < 0;
    p->derive_delta = cn_dtab_find_did_by_signal(tab, SIG_CELL_MIN) >= 0 &&
                      cn_dtab_find_did_by_signal(tab, SIG_CELL_MAX) >= 0 &&
                      cn_dtab_find_did_by_signal(tab, SIG_CELL_DELTA) < 0;
    for (uint8_t i = 0; i < tab->n_dids; i++) {
        if ((tab->dids[i].flags & CN_DIDF_CELLPAGE) != 0u) {
            /* pages in cell order, not in table order */
            uint8_t at = p->cells.n_pages;
            while (at > 0u && tab->dids[p->cells.pages[at - 1u]].cell_first > tab->dids[i].cell_first) {
                p->cells.pages[at] = p->cells.pages[at - 1u];
                at--;
            }
            p->cells.pages[at] = i;
            p->cells.n_pages++;
        }
    }
    cn_fsm_bind_state_dids(fsm, (uint8_t)p->drive_did, (uint8_t)p->charge_did);
    p->eff_prof = (uint8_t)CN_PL_DASH;
    update_state_intervals(p);                      /* L-3: re-done on every profile change */
    if (p->cfg.gate_22_only || !p->cfg.gate_22_only_set) {
        cn_gate_set_read_only(&fsm->gate, true);    /* L-2: a zeroed cfg keeps the safe default */
    }
    cn_fsm_set_rx_sink(fsm, cn_poller_rx, p);
    return CN_POLLER_OK;
}
