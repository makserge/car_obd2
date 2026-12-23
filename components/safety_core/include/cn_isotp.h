/* SPDX-License-Identifier: Apache-2.0
 * Clean-room ISO-TP (ISO 15765-2) for classic CAN: SF, FF, CF, FC. Written from the public
 * standard description and the CarNav spec only. Half duplex, bounded buffers, no heap.
 * Frames leave through an injected out function (in the firmware: the TX gate). */
#ifndef CN_ISOTP_H
#define CN_ISOTP_H

#include "cn_config.h"
#include "cn_hal.h"

typedef enum {
    CN_ISOTP_OK = 0,
    CN_ISOTP_ERR_BUSY,        /* send while a transaction is running */
    CN_ISOTP_ERR_BADLEN,      /* zero/oversize length field, short frame */
    CN_ISOTP_ERR_OVERSIZE,    /* payload larger than the bounded buffer */
    CN_ISOTP_ERR_SEQ,         /* wrong consecutive-frame sequence number */
    CN_ISOTP_ERR_TIMEOUT,     /* N_Bs or N_Cr expired */
    CN_ISOTP_ERR_UNEXPECTED,  /* frame type not valid in the current state */
    CN_ISOTP_ERR_OVERFLOW,    /* peer sent FC overflow, or peer FF larger than our buffer */
    CN_ISOTP_ERR_BADPCI,      /* reserved PCI type or reserved flow status */
    CN_ISOTP_ERR_TX,          /* the out function refused the frame (gate reject, queue full) */
    CN_ISOTP_ERR_WAITLIMIT    /* too many FC WAIT frames */
} cn_isotp_err_t;

typedef int (*cn_isotp_out_fn)(void *ctx, const cn_can_frame_t *f);   /* 0 = accepted */

typedef enum { CN_ISOTP_IDLE = 0, CN_ISOTP_TX_WAIT_FC, CN_ISOTP_TX_CF, CN_ISOTP_RX_CF } cn_isotp_state_t;

typedef struct {
    uint32_t tx_id;
    uint32_t rx_id;
    bool ext;
    cn_isotp_out_fn out;
    void *out_ctx;

    cn_isotp_state_t tx_state;     /* IDLE, TX_WAIT_FC, TX_CF */
    cn_isotp_state_t rx_state;     /* IDLE, RX_CF */
    uint8_t tx_buf[CN_ISOTP_MAX_PAYLOAD];
    uint16_t tx_len, tx_pos;
    uint8_t tx_sn;
    uint8_t tx_bs, tx_bs_left, tx_stmin_ms, tx_wait_cnt;
    uint32_t tx_deadline, tx_last_cf;
    bool tx_have_cf;

    uint8_t rx_buf[CN_ISOTP_MAX_PAYLOAD];
    uint16_t rx_len, rx_pos;
    uint8_t rx_sn;
    uint32_t rx_deadline;
    bool rx_ready;
    /* 2026-12-10i: optional "truncate" receive (cn_isotp_set_rx_truncate, one DTC list only): a first frame longer than CN_ISOTP_MAX_PAYLOAD is accepted, the
     * first CN_ISOTP_MAX_PAYLOAD bytes are kept, the rest is read and DISCARDED (never written past rx_buf). Cleared by cn_isotp_init. */
    bool rx_trunc_ok;
    uint16_t rx_total;             /* the length the sender announced */
    bool rx_truncated;             /* the last message was longer than the buffer (valid until the next frame that starts a message) */

    cn_isotp_err_t last_err;
    uint32_t err_count;
} cn_isotp_t;

void cn_isotp_init(cn_isotp_t *it, uint32_t tx_id, uint32_t rx_id, bool ext, cn_isotp_out_fn out, void *out_ctx);
void cn_isotp_abort(cn_isotp_t *it);                     /* drops both directions, sends nothing */
cn_isotp_err_t cn_isotp_send(cn_isotp_t *it, const uint8_t *data, size_t len, uint32_t now);
/* Returns CN_ISOTP_OK for frames of other ids (ignored) and for valid frames. */
cn_isotp_err_t cn_isotp_on_frame(cn_isotp_t *it, const cn_can_frame_t *f, uint32_t now);
cn_isotp_err_t cn_isotp_poll(cn_isotp_t *it, uint32_t now);   /* timeouts and STmin pacing */
bool cn_isotp_tx_busy(const cn_isotp_t *it);
bool cn_isotp_rx_busy(const cn_isotp_t *it);
bool cn_isotp_busy(const cn_isotp_t *it);
bool cn_isotp_rx_ready(const cn_isotp_t *it);
/* 2026-12-10i: accept (and cut) a reply longer than the buffer: only for the one request whose reply is a list that may be longer. */
void cn_isotp_set_rx_truncate(cn_isotp_t *it, bool on);
/* true when the last message was cut; *total (optional) = the announced length. */
bool cn_isotp_rx_was_truncated(const cn_isotp_t *it, uint16_t *total);
/* Copies the received payload out and frees the receiver. Returns length, 0 if nothing / too small. */
size_t cn_isotp_take(cn_isotp_t *it, uint8_t *dst, size_t cap);

#endif
