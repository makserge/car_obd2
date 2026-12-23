/* SPDX-License-Identifier: Apache-2.0 - see poller.h */
#include "poller.h"

#include <string.h>

void poller_init(poller_t *p, cn_fsm_t *fsm, const cn_tables_t *tbl)
{
    memset(p, 0, sizeof *p);
    p->fsm = fsm;
    p->tbl = tbl;
    cn_isotp_init(&p->it, tbl->ecus[0].req_id, tbl->ecus[0].resp_id, tbl->ecus[0].ext, cn_gate_isotp_out, &fsm->gate);
    cn_fsm_set_rx_sink(fsm, poller_rx, p);
}

void poller_rx(void *ctx, const cn_can_frame_t *f)
{
    poller_t *p = (poller_t *)ctx;
    if (!p->pend) {
        return;                      /* only listen while a request is outstanding (no unsolicited flow control) */
    }
    if (cn_isotp_on_frame(&p->it, f, p->fsm->now) != CN_ISOTP_OK) {
        p->isotp_err = true;
    }
}

static void fail(poller_t *p, cn_uds_result_t r, uint8_t nrc)
{
    cn_isotp_abort(&p->it);
    cn_gate_request_done(&p->fsm->gate);
    p->pend = false;
    p->isotp_err = false;
    cn_fsm_report_uds(p->fsm, 0, p->pend_did, r, nrc);
    if (r == CN_UDS_RES_NRC) {
        p->reqs_nrc++;
    } else {
        p->reqs_timeout++;
    }
}

void poller_step(poller_t *p, uint32_t now)
{
    cn_fsm_t *f = p->fsm;
    if (!cn_fsm_is_polling(f)) {
        cn_isotp_abort(&p->it);
        p->pend = false;
        p->isotp_err = false;
        return;
    }
    cn_isotp_err_t pe = cn_isotp_poll(&p->it, now);
    if (p->pend) {
        if (pe != CN_ISOTP_OK || p->isotp_err) {
            fail(p, CN_UDS_RES_ISOTP_ERR, 0);
            return;
        }
        if (cn_isotp_rx_ready(&p->it)) {
            uint8_t resp[CN_ISOTP_MAX_PAYLOAD];
            size_t n = cn_isotp_take(&p->it, resp, sizeof resp);
            cn_gate_request_done(&f->gate);
            p->pend = false;
            if (n >= 3u && resp[0] == 0x7Fu) {
                cn_fsm_report_uds(f, 0, p->pend_did, CN_UDS_RES_NRC, resp[2]);
                p->reqs_nrc++;
            } else {
                cn_fsm_report_uds(f, 0, p->pend_did, CN_UDS_RES_OK, 0);
                p->reqs_ok++;
            }
            return;
        }
        if ((uint32_t)(now - p->t_sent) >= CN_P2_MS) {
            fail(p, CN_UDS_RES_TIMEOUT, 0);
        }
        return;
    }
    if (!cn_fsm_request_permit(f)) {
        return;
    }
    uint8_t n = p->tbl->n_dids;
    int pick = -1;
    for (uint8_t k = 0; k < n; k++) {
        uint8_t idx = (uint8_t)((p->next_did + k) % n);
        if (cn_fsm_did_allowed(f, idx, now)) {
            pick = idx;
            break;
        }
    }
    if (pick < 0) {
        return;
    }
    uint16_t did = p->tbl->dids[pick].did;
    uint8_t req[3] = { 0x22, (uint8_t)(did >> 8), (uint8_t)(did & 0xFFu) };
    if (cn_gate_request(&f->gate, 0, req, 3, now) != CN_GATE_OK) {
        return;
    }
    p->next_did = (uint8_t)((pick + 1) % n);
    p->pend_did = (uint8_t)pick;
    p->pend = true;
    p->t_sent = now;
    p->isotp_err = false;
    if (cn_isotp_send(&p->it, req, 3, now) != CN_ISOTP_OK) {
        fail(p, CN_UDS_RES_ISOTP_ERR, 0);
    }
}
