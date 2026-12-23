/* SPDX-License-Identifier: Apache-2.0
 * Web-page jobs on the poller (2026-12-10h): the cell check chunk (POST /api/cells/check) and the fault-code read (POST /api/dtc?ecu=N).
 *
 * The web code (components/cn_web) has no CAN path. It decides nothing about the bus: a request that passed its enum-only checks reaches this module
 * through a hook in main.c, which only leaves a flag here (cn_webjob_request_*, any task, lock-free). EVERYTHING else runs in the OWNER task,
 * in cn_webjob_step(), right after cn_poller_step(): it starts the existing, gated poller jobs (cn_poller_cells_start / cn_poller_dtc_start), exactly
 * as main.c does for the BLE requests 0x03 / 0x04. The frames are those of the BLE jobs: a service 0x22 read of a cell-range DID, or 0x19 02 0C to
 * an ECU of the table, every one authorised by the gate. No web input is an id, a DID, a length or a byte: the ECU is an index 0..2 (the same three
 * ECUs the app offers: battery, cluster, gateway).
 *
 * One job at a time for both transports (web and BLE): a request while a cell job or a DTC read runs, or is queued, is refused (busy).
 * When no polling session runs the job first asks for a web batch (DASHBOARD) and waits at most CN_WJ_SESSION_WAIT_MS for the polling session;
 * the chunk rules of the poller (about 10 s per chunk, one cell per request, three failed reads fail the job, any stop resets the pass) apply
 * unchanged. The poller ends the batch after the chunk / the DTC read by itself. */
#ifndef CN_WEBJOB_H
#define CN_WEBJOB_H

#include <stdatomic.h>

#include "cn_poller.h"

#define CN_WJ_SESSION_WAIT_MS 3000u        /* wait for the polling session of the job's batch */
#define CN_WJ_ECU_CANCEL 0xFEu             /* cn_webjob_request_dtc(j, CN_WJ_ECU_CANCEL) = the web "stop the job" flag (no ECU, no job) */
#define CN_WJ_ECU_MAX 2u                   /* ECU index 0 battery, 1 cluster, 2 gateway (the three the app offers) */
#define CN_WJ_DTC_MAX 31u                  /* records kept (3 + 4 x 31 = 127 bytes, the ISO-TP payload limit) */

/* request results (also the web "why") */
#define CN_WJ_OK 0
#define CN_WJ_BUSY 1
#define CN_WJ_NO_POLLER 2
#define CN_WJ_BAD 3

/* the web cell state code: the poller's cn_cells_state_t (0 idle, 1 running, 2 done, 3 failed) plus 4 = stopped by the user (2026-12-10l) */
#define CN_WJ_CELLS_STOPPED 4u

typedef enum { CN_WJ_SRC_NONE = 0, CN_WJ_SRC_WEB = 1, CN_WJ_SRC_BLE = 2 } cn_wj_src_t;
typedef enum { CN_WJ_IDLE = 0, CN_WJ_WAIT_SESSION = 1, CN_WJ_RUN = 2 } cn_wj_phase_t;

typedef struct {
    cn_dtc_state_t state;                  /* IDLE (nothing read yet), RUNNING, DONE, FAILED */
    uint8_t ecu, nrc, src, n;              /* n = records in rec[] */
    bool more;                             /* 2026-12-10i: the ECU has more records than fit (rec[] holds the first CN_WJ_DTC_MAX) */
    uint16_t total;                        /* records the ECU announced (>= n; 0 when unknown) */
    uint32_t t_ms;                         /* when the read ended (running: when it started) */
    uint8_t rec[4u * CN_WJ_DTC_MAX];       /* code[3] + status, as in the 0x59 02 0C answer */
} cn_wj_dtc_t;

typedef struct {
    cn_poller_t *pl;
    cn_cellpager_t sink;                   /* the pager the poller wants for cn_poller_cells_start; the web reads the poller's pass instead (cn_poller_cells_view) */
    atomic_uint req;                       /* HTTP task -> owner: 0 none, 1 cell chunk, 2 + ecu DTC read */
    atomic_uint cancel;                    /* 2026-12-10l: HTTP task -> owner: stop the web job (cells / fault codes). Always accepted, it only stops work */
    atomic_uint active;                    /* owner: a job runs (web or BLE). The web side is busy while req != 0 or active != 0 */
    uint8_t phase, kind, ecu, posted;      /* owner only; kind 1 cells, 2 dtc */
    uint8_t cells_stopped;                 /* the last cell chunk was stopped by the user (the pass is kept and shown as partial) */
    uint8_t cells_src, cells_failed;       /* who asked for the last cell chunk; the chunk could not start (no polling session in time) */
    uint32_t t0;
    cn_wj_dtc_t dtc;                       /* the one result slot of the fault-code read */
} cn_webjob_t;

void cn_webjob_init(cn_webjob_t *j, cn_poller_t *pl);
/* any task (the web hook). CN_WJ_OK = queued for the owner task, CN_WJ_BUSY, CN_WJ_NO_POLLER, CN_WJ_BAD (ecu above CN_WJ_ECU_MAX). Sends nothing. */
int cn_webjob_request_cells(cn_webjob_t *j);
int cn_webjob_request_dtc(cn_webjob_t *j, uint8_t ecu);
/* any task (the web hook): stop the web job (a queued one is dropped, a running one is cancelled in the poller). Always CN_WJ_OK. Sends nothing; a BLE job is not touched. */
int cn_webjob_request_cancel(cn_webjob_t *j);
/* owner task, after cn_poller_step */
void cn_webjob_step(cn_webjob_t *j, uint32_t now);
/* owner task: main.c started a BLE job itself (opcode 0x03 / 0x04): the web sees it as one job at a time and shows who asked */
void cn_webjob_note_ble_cells(cn_webjob_t *j);
void cn_webjob_note_ble_dtc(cn_webjob_t *j);
void cn_webjob_supersede_dtc(cn_webjob_t *j);   /* 2026-12-10m: owner task; cancels the running fault-code read (web or BLE) for a new BLE request, sends nothing */
/* 10n: BLE STOP_JOB (0x05), owner task: stops EVERY job (web or BLE): a queued request is dropped, a cell chunk goes to "stopped" with the pass kept, a fault-code read goes idle
 * (late answer ignored), a batch only this job asked for is cancelled. Sends nothing. Idempotent. Returns a bit mask of what was running: 1 cells, 2 fault codes. */
unsigned cn_webjob_stop(cn_webjob_t *j);
unsigned cn_webjob_stop_mask(cn_webjob_t *j, unsigned mask);   /* 1 cells, 2 fault codes (a new BLE request supersedes the other kind) */
void cn_webjob_ble_batch(cn_webjob_t *j, bool on);   /* 10n: owner task: ask for / cancel the one batch a BLE fault-code read needs (mailbox post only) */
/* the cell chunk state as the web shows it: the poller's, with "failed" when the chunk could not start */
cn_cells_state_t cn_webjob_cells_state(const cn_webjob_t *j);
/* the same as the web code (0..3 as above, CN_WJ_CELLS_STOPPED when the user stopped the last web chunk) */
uint8_t cn_webjob_cells_code(const cn_webjob_t *j);

#endif
