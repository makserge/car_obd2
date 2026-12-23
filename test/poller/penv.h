/* SPDX-License-Identifier: Apache-2.0
 * Test environment of the poller tests: fake clock, mock CAN HAL, FSM booted with the table derived
 * from a cn_dtab_t, the REAL poller, a value store, and a scripted ECU (ISO-TP server with injectable
 * behaviour: delays, 0x78 floods, NRCs, wrong lengths, truncated multi-frame answers). Counts invariant
 * violations on every TX and every step. The mock firmware's built-in ECU stays silent in scripted mode. */
#ifndef PENV_H
#define PENV_H

#include "cn_mock_can.h"
#include "cn_poller.h"
#include "cn_poller_mock_table.h"
#include "cn_hal_pure.h"            /* 2026-12-10h: the production RX wake decision (cn_rxwake_*) is used by penv_step_fine, not a copy of it */

#define SE_MAX_EVENTS 96u

typedef struct {
    uint32_t due;
    cn_can_frame_t f;
} se_event_t;

typedef struct {
    uint8_t drive, charge;
    uint16_t hv_v;          /* 0.1 V */
    int16_t hv_i;           /* 0.1 A */
    uint16_t soc;           /* 0.1 % */
    uint16_t speed;         /* 0.01 km/h */
    uint32_t odo;           /* 0.1 km */
    int16_t hvt_min, hvt_max;
    uint16_t cell_min, cell_max, v12, range;
    uint16_t outt_raw;      /* ECU raw (0.5 degC steps, offset -40) */
    uint16_t cells[CN_CELL_MAX];
} truth_t;

typedef struct {
    bool scripted;               /* false: the mock firmware's own ECU answers (2 data bytes per DID) */
    bool silent;                 /* never answer */
    uint8_t nrc;                 /* != 0: answer every request with this NRC */
    uint8_t pending78;           /* number of 0x78 frames before the answer */
    uint32_t pend_gap_ms;
    uint32_t first_delay_ms;     /* delay of the first frame */
    uint32_t delay_ms;           /* delay of the final answer after the last pending */
    int len_delta;               /* >0 pad, <0 cut that many data bytes at the end of the answer */
    bool wrong_echo;             /* corrupt the DID echo of the first DID */
    int truncate_cf;             /* multi-frame answers: send only this many CFs (-1 = all) */
    bool wrong_sn;               /* second CF carries a wrong sequence number */
    bool junk_pci;               /* answer with a reserved PCI */
    uint32_t requests, ff_requests;
    uint32_t last_req_len;
    uint8_t last_req[CN_ISOTP_MAX_PAYLOAD];
    /* 0x19 02 0C (DTC read) answer: dtc_n raw 4-byte records (DTC[3] + status), appended after the fixed
     * 0x59 0x02 0x0C echo. s->nrc (shared with the 0x22 scripting above) answers with NRC 0x19 instead. */
    uint8_t dtc_records[(CN_ISOTP_MAX_PAYLOAD - 3u) / 4u * 4u];
    uint16_t dtc_n;
    /* internals */
    uint8_t rq[CN_ISOTP_MAX_PAYLOAD];
    uint16_t rq_len, rq_pos;
    uint8_t rq_sn;
    bool rq_multi;
    uint8_t rsp[CN_ISOTP_MAX_PAYLOAD];
    uint16_t rsp_len, rsp_pos;
    uint8_t rsp_sn;
    bool wait_fc;
    se_event_t ev[SE_MAX_EVENTS];
    uint8_t n_ev;
} sece_t;

typedef struct penv {
    bool app_silent;             /* 10p: false (default) = the BLE app is alive: it writes an accepted Control write every 2 s (renews the app lease of a BLE batch); true = it never writes */
    uint32_t now;
    cn_mock_t mock;
    cn_hal_t hal;
    cn_fsm_t fsm;
    cn_boot_info_t bi;
    cn_did_t core_dids[CN_MAX_DIDS];
    cn_tables_t core;
    const cn_dtab_t *tab;
    cn_sigstore_t store;
    cn_poller_t pl;
    cn_poller_cfg_t cfg;
    cn_poller_err_t init_rc;
    truth_t truth;
    sece_t se;

    uint32_t v_tx_state, v_tx_mode, v_tx_unqualified, v_overlap, v_after_stop;
    uint32_t tx_total, tx_req_starts, max_req_per_s;
    uint32_t req_ts[64];
    uint32_t req_n;
    bool req_open;
    uint32_t last_state_ms;
    cn_rxwake_t rxwake;          /* 2026-12-10h: the same object type main.c arms through hal_rx_wake_arm */
    uint32_t early_steps;        /* 2026-12-10h: bus steps run off the 100 ms grid by the RX wake (penv_step_fine) */
} penv_t;

void penv_init(penv_t *e, const cn_dtab_t *tab, const cn_poller_cfg_t *cfg);   /* cfg NULL: default, allow_mock */
void penv_step(penv_t *e);                       /* +100 ms: scripted ECU, fsm tick, poller step, checks */
void penv_step_fine(penv_t *e, bool wake);        /* 2026-12-10h: 100 ms in 1 ms slices, with / without the RX wake of main.c */
void penv_run(penv_t *e, uint32_t ms);
bool penv_to_polling(penv_t *e, uint8_t profile);
void penv_default_truth(truth_t *t);
uint32_t penv_violations(const penv_t *e);
/* number of completed / failed requests as seen by the poller */
static inline uint32_t penv_reqs(const penv_t *e) { return e->pl.stats.requests; }

#endif
