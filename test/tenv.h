/* SPDX-License-Identifier: Apache-2.0
 * Test environment: fake clock + mock CAN HAL + FSM + a minimal test poller (the real poller is a
 * later task). Counts invariant violations on every TX and every step. */
#ifndef TENV_H
#define TENV_H

#include "cn_mock_can.h"

typedef struct tenv {
    uint32_t now;
    cn_mock_t mock;
    cn_hal_t hal;
    cn_fsm_t fsm;
    cn_boot_info_t bi;

    /* violation counters (all must stay 0) */
    uint32_t v_tx_state;        /* TX while state not 3/4 */
    uint32_t v_tx_mode;         /* TX while controller not in normal mode */
    uint32_t v_tx_unqualified;  /* TX while qualify counter < T_QUALIFY */
    uint32_t v_mode_step;       /* mode != NORMAL in a polling state, or NORMAL elsewhere */
    uint32_t v_gate_step;       /* gate open outside polling states or unqualified */
    uint32_t v_nonsingle;
    uint32_t v_close_order;     /* controller set to listen-only while the gate was still open */
    uint32_t tx_total;
    uint32_t max_req_per_s;
    uint32_t req_ts[64];
    uint32_t req_n;

    /* test poller */
    bool poll_on;
    cn_isotp_t it;
    bool pend, isotp_err;
    uint32_t t_sent;
    uint8_t pend_did;
    uint8_t next_did;
    uint32_t reqs_ok, reqs_nrc, reqs_timeout;
    /* batch poller (opt-in, only with fsm.batch_mode): every DID of the table once per session, then cn_fsm_batch_done() */
    bool batch_poll;
    uint32_t batch_mask;        /* DIDs already read in this polling session */
    uint32_t batch_dones;       /* cn_fsm_batch_done() calls */
} tenv_t;

void tenv_init(tenv_t *e, const cn_boot_info_t *bi);
void tenv_reboot(tenv_t *e, const cn_boot_info_t *bi);
void tenv_step(tenv_t *e);                       /* +100 ms */
void tenv_run(tenv_t *e, uint32_t ms);
void tenv_connect(tenv_t *e, uint8_t profile);   /* bonded encrypted link + profile */
/* bus 400 fps, 14.2 V, app connected, runs until polling (max 90 s). true on success. */
bool tenv_to_polling(tenv_t *e, uint8_t profile);
bool tenv_run_until_state(tenv_t *e, cn_state_t s, uint32_t max_ms);
bool tenv_run_until_not_polling(tenv_t *e, uint32_t max_ms);
void tenv_boot_default(cn_boot_info_t *bi);
uint32_t tenv_violations(const tenv_t *e);

#endif
