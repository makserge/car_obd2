/* SPDX-License-Identifier: Apache-2.0
 * Minimal request loop (mock iteration only): reads the DIDs of the compile-time table one by one through the
 * safety core's gate (cn_fsm_request_permit -> cn_gate_request -> ISO-TP -> gate). It owns no CAN access of its
 * own: every frame goes through cn_gate_isotp_out. Not the final poller (real DIDs and decoding are M7). */
#ifndef POLLER_H
#define POLLER_H

#include "cn_adapter_fsm.h"
#include "cn_isotp.h"

typedef struct {
    cn_fsm_t *fsm;
    const cn_tables_t *tbl;
    cn_isotp_t it;
    bool pend, isotp_err;
    uint8_t pend_did, next_did;
    uint32_t t_sent;
    uint32_t reqs_ok, reqs_nrc, reqs_timeout;
} poller_t;

void poller_init(poller_t *p, cn_fsm_t *fsm, const cn_tables_t *tbl);
void poller_rx(void *ctx, const cn_can_frame_t *f);      /* cn_rx_sink_fn */
void poller_step(poller_t *p, uint32_t now);

#endif
