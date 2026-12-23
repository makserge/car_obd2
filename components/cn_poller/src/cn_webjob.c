/* SPDX-License-Identifier: Apache-2.0
 * Web-page jobs on the poller: see cn_webjob.h. Owner task only except the two request functions (lock-free flags). */
#include "cn_webjob.h"

#include <string.h>

void cn_webjob_init(cn_webjob_t *j, cn_poller_t *pl)
{
    memset(j, 0, sizeof *j);
    j->pl = pl;
    cn_cellpager_init(&j->sink);
    atomic_init(&j->req, 0u);
    atomic_init(&j->active, 0u);
    atomic_init(&j->cancel, 0u);
}

static int request(cn_webjob_t *j, unsigned what)
{
    if (j == NULL || j->pl == NULL) {
        return CN_WJ_NO_POLLER;
    }
    /* sequentially consistent: the owner sets active BEFORE it clears req, so one of the two is always seen set while a job is queued or runs */
    if (atomic_load(&j->req) != 0u || atomic_load(&j->active) != 0u) {
        return CN_WJ_BUSY;                              /* a job is queued or running (web or BLE): one at a time */
    }
    unsigned zero = 0u;
    if (!atomic_compare_exchange_strong(&j->req, &zero, what)) {
        return CN_WJ_BUSY;
    }
    return CN_WJ_OK;
}

int cn_webjob_request_cells(cn_webjob_t *j)
{
    return request(j, 1u);
}

int cn_webjob_request_cancel(cn_webjob_t *j)
{
    if (j == NULL || j->pl == NULL) {
        return CN_WJ_NO_POLLER;
    }
    atomic_store(&j->cancel, 1u);
    return CN_WJ_OK;
}

int cn_webjob_request_dtc(cn_webjob_t *j, uint8_t ecu)
{
    if (ecu == CN_WJ_ECU_CANCEL) {
        return cn_webjob_request_cancel(j);                /* the web "Stop": only a flag for the owner task */
    }
    if (ecu > CN_WJ_ECU_MAX) {
        return CN_WJ_BAD;
    }
    return request(j, 2u + (unsigned)ecu);
}

static void do_cancel(cn_webjob_t *j);

/* 2026-12-10m: a new BLE fault-code request while a read runs: cancel the running one (web or BLE), the result slot goes idle. Owner task. Sends nothing. */
void cn_webjob_supersede_dtc(cn_webjob_t *j)
{
    cn_poller_t *p = j->pl;
    if (p == NULL || cn_poller_dtc_state(p) != CN_DTC_RUNNING) {
        return;
    }
    if (j->phase != (uint8_t)CN_WJ_IDLE && j->kind == 2u) {
        do_cancel(j);
    } else {
        cn_poller_dtc_cancel(p);
        j->dtc.state = CN_DTC_IDLE;
        j->dtc.n = 0;
        j->dtc.more = false;
        j->dtc.total = 0;
    }
}

void cn_webjob_note_ble_cells(cn_webjob_t *j)
{
    j->cells_src = (uint8_t)CN_WJ_SRC_BLE;
    j->cells_failed = 0;
    j->cells_stopped = 0;
    atomic_store(&j->active, 1u);
}

void cn_webjob_note_ble_dtc(cn_webjob_t *j)
{
    j->dtc.src = (uint8_t)CN_WJ_SRC_BLE;
    atomic_store(&j->active, 1u);
}

cn_cells_state_t cn_webjob_cells_state(const cn_webjob_t *j)
{
    cn_cells_state_t s = cn_poller_cells_state(j->pl);
    if (j->cells_failed != 0u && s != CN_CELLS_RUNNING) {
        return CN_CELLS_FAILED;
    }
    return s;
}

/* the result of a DTC read (web or BLE) goes into the one slot as soon as the poller has it */
static void observe_dtc(cn_webjob_t *j, uint32_t now)
{
    cn_poller_t *p = j->pl;
    cn_dtc_state_t s = cn_poller_dtc_state(p);
    if (s == CN_DTC_RUNNING) {
        if (j->dtc.state != CN_DTC_RUNNING) {              /* started (by the web step below, or by main.c for BLE) */
            j->dtc.state = CN_DTC_RUNNING;
            j->dtc.ecu = p->dtc.ecu;
            j->dtc.nrc = 0;
            j->dtc.n = 0;
            j->dtc.more = false;
            j->dtc.total = 0;
            j->dtc.t_ms = now;
        }
    } else if (j->dtc.state == CN_DTC_RUNNING && (s == CN_DTC_DONE || s == CN_DTC_FAILED)) {
        j->dtc.t_ms = now;
        j->dtc.ecu = p->dtc.ecu;
        if (s == CN_DTC_DONE) {
            uint16_t len = 0;
            const uint8_t *r = cn_poller_dtc_result(p, &len);
            unsigned n = len >= 3u ? ((unsigned)len - 3u) / 4u : 0u;
            if (n > CN_WJ_DTC_MAX) {
                n = CN_WJ_DTC_MAX;
            }
            if (n != 0u) {
                memcpy(j->dtc.rec, &r[3], 4u * n);
            }
            j->dtc.n = (uint8_t)n;
            j->dtc.total = (uint16_t)n;
            {
                uint16_t tot = 0;
                bool more = cn_poller_dtc_more(p, &tot);
                j->dtc.more = more || (len >= 3u && ((unsigned)len - 3u) / 4u > CN_WJ_DTC_MAX);
                if (tot > j->dtc.total) {
                    j->dtc.total = tot;
                }
            }
            j->dtc.nrc = 0;
            j->dtc.state = CN_DTC_DONE;
        } else {
            j->dtc.n = 0;
            j->dtc.nrc = cn_poller_dtc_fail_nrc(p);
            j->dtc.state = CN_DTC_FAILED;
        }
    }
}

uint8_t cn_webjob_cells_code(const cn_webjob_t *j)
{
    cn_cells_state_t s = cn_webjob_cells_state(j);
    cn_cells_view_t v;
    bool pstop = j->phase == (uint8_t)CN_WJ_IDLE && cn_poller_cells_view(j->pl, &v) && v.stopped;       /* 10n: also a BLE job stopped by 0x05 / a session that ended under it */
    if ((j->cells_stopped != 0u || pstop) && s == CN_CELLS_IDLE) {
        return CN_WJ_CELLS_STOPPED;
    }
    return (uint8_t)s;
}

/* 2026-12-10l: the user stopped the web job. Owner task. Nothing is sent: the poller job is switched off (no further request, the answer of a request
 * already on the bus is ignored), a batch that only this job asked for is cancelled, and the result slot says so: cells = "stopped" with the pass kept,
 * fault codes = idle (no result: the page ignores it). A BLE job (active without a web phase) is not touched. */
static void do_cancel(cn_webjob_t *j)
{
    cn_poller_t *p = j->pl;
    if (atomic_load(&j->req) != 0u) {                      /* queued, not started yet: just drop it */
        unsigned r = atomic_load(&j->req);
        atomic_store(&j->req, 0u);
        if (r == 1u) {
            j->cells_stopped = 1u;
        }
    }
    if (j->phase != (uint8_t)CN_WJ_IDLE) {
        if (j->kind == 1u) {
            cn_poller_cells_cancel(p);
            j->cells_stopped = 1u;
            j->cells_failed = 0;
        } else {
            cn_poller_dtc_cancel(p);
            j->dtc.state = CN_DTC_IDLE;
            j->dtc.n = 0;
            j->dtc.more = false;
            j->dtc.total = 0;
        }
        if (j->posted != 0u) {
            cn_fsm_post_web_poll(p->fsm, false);           /* the batch was asked for by this job only: cancel it (a Start of the page keeps running) */
        }
        j->phase = (uint8_t)CN_WJ_IDLE;
    }
}

static void job_failed_to_start(cn_webjob_t *j, uint32_t now)
{
    if (j->kind == 1u) {
        j->cells_failed = 1u;
    } else {
        j->dtc.state = CN_DTC_FAILED;                       /* "failed with nrc 0" = no answer */
        j->dtc.ecu = j->ecu;
        j->dtc.nrc = 0;
        j->dtc.n = 0;
        j->dtc.t_ms = now;
    }
}

void cn_webjob_step(cn_webjob_t *j, uint32_t now)
{
    cn_poller_t *p = j->pl;
    if (p == NULL) {
        return;
    }
    if (atomic_load(&j->cancel) != 0u) {
        atomic_store(&j->cancel, 0u);
        do_cancel(j);
    }
    observe_dtc(j, now);
    if (j->phase == (uint8_t)CN_WJ_IDLE) {
        unsigned r = atomic_load(&j->req);
        if (r != 0u) {
            atomic_store(&j->active, 1u);                      /* active BEFORE req is cleared: the web side never sees both zero while a job is queued */
            atomic_store(&j->req, 0u);
            j->kind = r == 1u ? 1u : 2u;
            j->ecu = r >= 2u ? (uint8_t)(r - 2u) : 0u;
            j->t0 = now;
            j->posted = 0;
            j->phase = (uint8_t)CN_WJ_WAIT_SESSION;
            if (j->kind == 1u) {
                j->cells_src = (uint8_t)CN_WJ_SRC_WEB;
                j->cells_failed = 0;
                j->cells_stopped = 0;
            } else {
                j->dtc.src = (uint8_t)CN_WJ_SRC_WEB;
            }
        }
    }
    if (j->phase == (uint8_t)CN_WJ_WAIT_SESSION) {
        if (p->fsm->profile == (uint8_t)CN_PROFILE_OFF && j->posted == 0u) {
            j->posted = 1u;
            cn_fsm_post_web_poll(p->fsm, true);               /* no batch runs: ask for a web batch (DASHBOARD); the mailbox is applied by the next tick */
        }
        bool started = j->kind == 1u ? cn_poller_cells_start(p, &j->sink) : cn_poller_dtc_start(p, j->ecu);
        if (started) {
            j->phase = (uint8_t)CN_WJ_RUN;
            observe_dtc(j, now);
        } else if ((uint32_t)(now - j->t0) >= CN_WJ_SESSION_WAIT_MS) {
            job_failed_to_start(j, now);
            j->phase = (uint8_t)CN_WJ_IDLE;
        }
    } else if (j->phase == (uint8_t)CN_WJ_RUN) {
        bool running = j->kind == 1u ? cn_poller_cells_state(p) == CN_CELLS_RUNNING : cn_poller_dtc_state(p) == CN_DTC_RUNNING;
        if (!running) {
            observe_dtc(j, now);
            j->phase = (uint8_t)CN_WJ_IDLE;
        }
    }
    {
        /* nothing of ours runs: active follows the poller (a BLE job keeps it set) */
        bool ble_job = cn_poller_cells_state(p) == CN_CELLS_RUNNING || cn_poller_dtc_state(p) == CN_DTC_RUNNING;
        atomic_store(&j->active, (j->phase != (uint8_t)CN_WJ_IDLE || ble_job) ? 1u : 0u);
    }
}

/* 10n: stop the jobs in `mask` (1 cells, 2 fault codes), web or BLE. Owner task. Sends nothing. Returns the mask of what was really running or queued. */
unsigned cn_webjob_stop_mask(cn_webjob_t *j, unsigned mask)
{
    cn_poller_t *p = j->pl;
    unsigned was = 0u;
    if (p == NULL) {
        return 0u;
    }
    if (atomic_load(&j->req) != 0u) {                      /* a web request queued, not started */
        unsigned r = atomic_load(&j->req);
        if ((r == 1u && (mask & 1u) != 0u) || (r >= 2u && (mask & 2u) != 0u)) {
            was |= r == 1u ? 1u : 2u;
            atomic_store(&j->req, 0u);
            if (r == 1u) {
                j->cells_stopped = 1u;
            }
        }
    }
    if (j->phase != (uint8_t)CN_WJ_IDLE && ((j->kind == 1u && (mask & 1u) != 0u) || (j->kind == 2u && (mask & 2u) != 0u))) {
        was |= j->kind == 1u ? 1u : 2u;
        do_cancel(j);                                      /* also cancels a batch this job alone asked for */
    }
    if ((mask & 1u) != 0u && cn_poller_cells_state(p) == CN_CELLS_RUNNING) {      /* a BLE chunk (0x03) */
        was |= 1u;
        cn_poller_cells_cancel(p);
        j->cells_stopped = 1u;
        j->cells_failed = 0;
    }
    if ((mask & 2u) != 0u && cn_poller_dtc_state(p) == CN_DTC_RUNNING) {          /* a BLE read (0x04) */
        was |= 2u;
        cn_poller_dtc_cancel(p);
        j->dtc.state = CN_DTC_IDLE;
        j->dtc.n = 0;
        j->dtc.more = false;
        j->dtc.total = 0;
    }
    return was;
}

unsigned cn_webjob_stop(cn_webjob_t *j)
{
    return cn_webjob_stop_mask(j, 3u);
}

/* 10n: a BLE fault-code request that finds no polling session asks for one batch (as a web job does); on = start, off = cancel it again. Owner task, mailbox post only. */
void cn_webjob_ble_batch(cn_webjob_t *j, bool on)
{
    if (j != NULL && j->pl != NULL) {
        if (on) {
            cn_fsm_post_ble_batch(j->pl->fsm);        /* 10p: a BLE batch: it ends with the link and with the app lease (it was web_poll before: that outlived a disconnect) */
        } else {
            cn_fsm_post_web_poll(j->pl->fsm, false);
        }
    }
}
