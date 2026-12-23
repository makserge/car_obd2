/* SPDX-License-Identifier: Apache-2.0
 * Clean-room ISO-TP, classic CAN, 11 or 29 bit ids, fixed 8-byte frames (padded with CN_ISOTP_PAD).
 * Policy (spec 4.7): an unexpected frame, a wrong sequence number or an overflow aborts the
 * transaction and is reported as an error; the caller counts it as a timeout. */
#include "cn_isotp.h"

#include <string.h>

#define PCI_SF 0x0u
#define PCI_FF 0x1u
#define PCI_CF 0x2u
#define PCI_FC 0x3u

static bool expired(uint32_t now, uint32_t deadline)
{
    return (int32_t)(now - deadline) >= 0;
}

static cn_isotp_err_t fail(cn_isotp_t *it, cn_isotp_err_t e)
{
    it->last_err = e;
    it->err_count++;
    return e;
}

static void abort_tx(cn_isotp_t *it)
{
    it->tx_state = CN_ISOTP_IDLE;
    it->tx_len = 0;
    it->tx_pos = 0;
    it->tx_have_cf = false;
}

static void abort_rx(cn_isotp_t *it)
{
    it->rx_state = CN_ISOTP_IDLE;
    it->rx_len = 0;
    it->rx_pos = 0;
}

static void blank(cn_can_frame_t *f, const cn_isotp_t *it)
{
    f->id = it->tx_id;
    f->ext = it->ext;
    f->len = 8;
    memset(f->data, (int)CN_ISOTP_PAD, sizeof f->data);
}

static int emit(cn_isotp_t *it, const cn_can_frame_t *f)
{
    if (it->out == NULL) {
        return -1;
    }
    return it->out(it->out_ctx, f);
}

static uint8_t stmin_to_ms(uint8_t raw)
{
    if (raw <= 0x7Fu) {
        return raw;
    }
    if (raw >= 0xF1u && raw <= 0xF9u) {
        return 1u;          /* 100..900 us, rounded up to 1 ms */
    }
    return 0x7Fu;           /* reserved values: slowest (ISO 15765-2) */
}

void cn_isotp_init(cn_isotp_t *it, uint32_t tx_id, uint32_t rx_id, bool ext, cn_isotp_out_fn out, void *out_ctx)
{
    memset(it, 0, sizeof *it);
    it->tx_id = tx_id;
    it->rx_id = rx_id;
    it->ext = ext;
    it->out = out;
    it->out_ctx = out_ctx;
}

void cn_isotp_abort(cn_isotp_t *it)
{
    abort_tx(it);
    abort_rx(it);
    it->rx_ready = false;
}

void cn_isotp_set_rx_truncate(cn_isotp_t *it, bool on) { it->rx_trunc_ok = on; }

bool cn_isotp_rx_was_truncated(const cn_isotp_t *it, uint16_t *total)
{
    if (total != NULL) {
        *total = it->rx_total;
    }
    return it->rx_truncated;
}

bool cn_isotp_tx_busy(const cn_isotp_t *it) { return it->tx_state != CN_ISOTP_IDLE; }
bool cn_isotp_rx_busy(const cn_isotp_t *it) { return it->rx_state != CN_ISOTP_IDLE; }
bool cn_isotp_busy(const cn_isotp_t *it) { return it->tx_state != CN_ISOTP_IDLE || it->rx_state != CN_ISOTP_IDLE; }
bool cn_isotp_rx_ready(const cn_isotp_t *it) { return it->rx_ready; }

size_t cn_isotp_take(cn_isotp_t *it, uint8_t *dst, size_t cap)
{
    size_t n = it->rx_len > CN_ISOTP_MAX_PAYLOAD ? CN_ISOTP_MAX_PAYLOAD : it->rx_len;   /* a cut message (2026-12-10i): the kept part */
    if (!it->rx_ready || dst == NULL || cap < n) {
        return 0;
    }
    memcpy(dst, it->rx_buf, n);
    it->rx_ready = false;
    it->rx_len = 0;
    it->rx_pos = 0;
    return n;
}

cn_isotp_err_t cn_isotp_send(cn_isotp_t *it, const uint8_t *data, size_t len, uint32_t now)
{
    if (data == NULL || len == 0u) {
        return fail(it, CN_ISOTP_ERR_BADLEN);
    }
    if (len > CN_ISOTP_MAX_PAYLOAD) {
        return fail(it, CN_ISOTP_ERR_OVERSIZE);
    }
    if (it->tx_state != CN_ISOTP_IDLE || it->rx_state != CN_ISOTP_IDLE || it->rx_ready) {
        return fail(it, CN_ISOTP_ERR_BUSY);
    }
    cn_can_frame_t f;
    blank(&f, it);
    if (len <= 7u) {
        f.data[0] = (uint8_t)((PCI_SF << 4) | (uint8_t)len);
        memcpy(&f.data[1], data, len);
        if (emit(it, &f) != 0) {
            return fail(it, CN_ISOTP_ERR_TX);
        }
        return CN_ISOTP_OK;
    }
    memcpy(it->tx_buf, data, len);
    it->tx_len = (uint16_t)len;
    f.data[0] = (uint8_t)((PCI_FF << 4) | (uint8_t)((len >> 8) & 0x0Fu));
    f.data[1] = (uint8_t)(len & 0xFFu);
    memcpy(&f.data[2], data, 6);
    if (emit(it, &f) != 0) {
        abort_tx(it);
        return fail(it, CN_ISOTP_ERR_TX);
    }
    it->tx_pos = 6;
    it->tx_sn = 1;
    it->tx_have_cf = false;
    it->tx_wait_cnt = 0;
    it->tx_state = CN_ISOTP_TX_WAIT_FC;
    it->tx_deadline = now + CN_ISOTP_N_BS_MS;
    return CN_ISOTP_OK;
}

/* Sends consecutive frames as far as block size and STmin allow. */
static cn_isotp_err_t tx_pump(cn_isotp_t *it, uint32_t now)
{
    while (it->tx_state == CN_ISOTP_TX_CF) {
        if (it->tx_have_cf && (uint32_t)(now - it->tx_last_cf) < (uint32_t)it->tx_stmin_ms) {
            break;
        }
        cn_can_frame_t f;
        blank(&f, it);
        uint16_t remain = (uint16_t)(it->tx_len - it->tx_pos);
        uint16_t n = remain > 7u ? 7u : remain;
        f.data[0] = (uint8_t)((PCI_CF << 4) | (it->tx_sn & 0x0Fu));
        memcpy(&f.data[1], &it->tx_buf[it->tx_pos], n);
        if (emit(it, &f) != 0) {
            abort_tx(it);
            return fail(it, CN_ISOTP_ERR_TX);
        }
        it->tx_pos = (uint16_t)(it->tx_pos + n);
        it->tx_sn = (uint8_t)((it->tx_sn + 1u) & 0x0Fu);
        it->tx_last_cf = now;
        it->tx_have_cf = true;
        if (it->tx_pos >= it->tx_len) {
            abort_tx(it);       /* finished: back to idle */
            break;
        }
        if (it->tx_bs != 0u) {
            it->tx_bs_left--;
            if (it->tx_bs_left == 0u) {
                it->tx_state = CN_ISOTP_TX_WAIT_FC;
                it->tx_deadline = now + CN_ISOTP_N_BS_MS;
                it->tx_wait_cnt = 0;
                break;
            }
        }
        if (it->tx_stmin_ms > 0u) {
            break;
        }
    }
    return CN_ISOTP_OK;
}

static cn_isotp_err_t on_sf(cn_isotp_t *it, const cn_can_frame_t *f)
{
    if (it->rx_state != CN_ISOTP_IDLE || it->rx_ready) {
        abort_rx(it);
        it->rx_ready = false;
        return fail(it, CN_ISOTP_ERR_UNEXPECTED);
    }
    uint8_t n = (uint8_t)(f->data[0] & 0x0Fu);
    if (n == 0u || n > 7u || (uint8_t)(n + 1u) > f->len) {
        return fail(it, CN_ISOTP_ERR_BADLEN);
    }
    memcpy(it->rx_buf, &f->data[1], n);
    it->rx_total = n;
    it->rx_truncated = false;
    it->rx_len = n;
    it->rx_pos = n;
    it->rx_ready = true;
    return CN_ISOTP_OK;
}

static cn_isotp_err_t send_fc(cn_isotp_t *it, uint8_t fs)
{
    cn_can_frame_t f;
    blank(&f, it);
    f.data[0] = (uint8_t)((PCI_FC << 4) | (fs & 0x0Fu));
    f.data[1] = 0;      /* BS = 0: whole message without further FC */
    f.data[2] = 0;      /* STmin = 0 */
    return emit(it, &f) == 0 ? CN_ISOTP_OK : CN_ISOTP_ERR_TX;
}

static cn_isotp_err_t on_ff(cn_isotp_t *it, const cn_can_frame_t *f, uint32_t now)
{
    if (it->rx_state != CN_ISOTP_IDLE || it->rx_ready) {
        abort_rx(it);
        it->rx_ready = false;
        return fail(it, CN_ISOTP_ERR_UNEXPECTED);
    }
    if (f->len != 8u) {
        return fail(it, CN_ISOTP_ERR_BADLEN);
    }
    uint16_t len = (uint16_t)(((uint16_t)(f->data[0] & 0x0Fu) << 8) | f->data[1]);
    if (len <= 7u) {        /* must use a single frame; also rejects the 32-bit escape (len 0) */
        return fail(it, CN_ISOTP_ERR_BADLEN);
    }
    if (len > CN_ISOTP_MAX_PAYLOAD && !it->rx_trunc_ok) {
        (void)send_fc(it, 2u);                  /* flow status overflow */
        return fail(it, CN_ISOTP_ERR_OVERFLOW);
    }
    memcpy(it->rx_buf, &f->data[2], 6);
    it->rx_total = len;
    it->rx_truncated = len > CN_ISOTP_MAX_PAYLOAD;
    it->rx_len = len;
    it->rx_pos = 6;
    it->rx_sn = 1;
    it->rx_state = CN_ISOTP_RX_CF;
    it->rx_deadline = now + CN_ISOTP_N_CR_MS;
    if (send_fc(it, 0u) != CN_ISOTP_OK) {
        abort_rx(it);
        return fail(it, CN_ISOTP_ERR_TX);
    }
    return CN_ISOTP_OK;
}

static cn_isotp_err_t on_cf(cn_isotp_t *it, const cn_can_frame_t *f, uint32_t now)
{
    if (it->rx_state != CN_ISOTP_RX_CF) {
        return fail(it, CN_ISOTP_ERR_UNEXPECTED);
    }
    if ((f->data[0] & 0x0Fu) != it->rx_sn) {
        abort_rx(it);
        return fail(it, CN_ISOTP_ERR_SEQ);
    }
    uint16_t remain = (uint16_t)(it->rx_len - it->rx_pos);
    uint16_t n = remain > 7u ? 7u : remain;
    if ((uint16_t)(n + 1u) > f->len) {
        abort_rx(it);
        return fail(it, CN_ISOTP_ERR_BADLEN);
    }
    if (it->rx_pos < CN_ISOTP_MAX_PAYLOAD) {                 /* 2026-12-10i: bytes beyond the buffer (a cut message) are read and dropped */
        uint16_t room = (uint16_t)(CN_ISOTP_MAX_PAYLOAD - it->rx_pos);
        memcpy(&it->rx_buf[it->rx_pos], &f->data[1], n > room ? room : n);
    }
    it->rx_pos = (uint16_t)(it->rx_pos + n);
    it->rx_sn = (uint8_t)((it->rx_sn + 1u) & 0x0Fu);
    if (it->rx_pos >= it->rx_len) {
        it->rx_state = CN_ISOTP_IDLE;
        it->rx_ready = true;
    } else {
        it->rx_deadline = now + CN_ISOTP_N_CR_MS;
    }
    return CN_ISOTP_OK;
}

static cn_isotp_err_t on_fc(cn_isotp_t *it, const cn_can_frame_t *f, uint32_t now)
{
    if (it->tx_state != CN_ISOTP_TX_WAIT_FC) {
        return fail(it, CN_ISOTP_ERR_UNEXPECTED);   /* stray FC: nothing to abort */
    }
    if (f->len < 3u) {
        abort_tx(it);
        return fail(it, CN_ISOTP_ERR_BADLEN);
    }
    uint8_t fs = (uint8_t)(f->data[0] & 0x0Fu);
    if (fs == 0u) {
        it->tx_bs = f->data[1];
        it->tx_bs_left = f->data[1];
        it->tx_stmin_ms = stmin_to_ms(f->data[2]);
        it->tx_have_cf = false;
        it->tx_state = CN_ISOTP_TX_CF;
        return tx_pump(it, now);
    }
    if (fs == 1u) {
        it->tx_wait_cnt++;
        if (it->tx_wait_cnt > CN_ISOTP_MAX_WAIT_FC) {
            abort_tx(it);
            return fail(it, CN_ISOTP_ERR_WAITLIMIT);
        }
        it->tx_deadline = now + CN_ISOTP_N_BS_MS;
        return CN_ISOTP_OK;
    }
    abort_tx(it);
    return fail(it, fs == 2u ? CN_ISOTP_ERR_OVERFLOW : CN_ISOTP_ERR_BADPCI);
}

cn_isotp_err_t cn_isotp_on_frame(cn_isotp_t *it, const cn_can_frame_t *f, uint32_t now)
{
    if (f->id != it->rx_id || f->ext != it->ext) {
        return CN_ISOTP_OK;         /* not ours */
    }
    if (f->len == 0u) {
        return fail(it, CN_ISOTP_ERR_BADLEN);
    }
    switch ((uint8_t)(f->data[0] >> 4)) {
    case PCI_SF: return on_sf(it, f);
    case PCI_FF: return on_ff(it, f, now);
    case PCI_CF: return on_cf(it, f, now);
    case PCI_FC: return on_fc(it, f, now);
    default:     return fail(it, CN_ISOTP_ERR_BADPCI);
    }
}

cn_isotp_err_t cn_isotp_poll(cn_isotp_t *it, uint32_t now)
{
    cn_isotp_err_t r = CN_ISOTP_OK;
    if (it->rx_state == CN_ISOTP_RX_CF && expired(now, it->rx_deadline)) {
        abort_rx(it);
        r = fail(it, CN_ISOTP_ERR_TIMEOUT);
    }
    if (it->tx_state == CN_ISOTP_TX_WAIT_FC && expired(now, it->tx_deadline)) {
        abort_tx(it);
        r = fail(it, CN_ISOTP_ERR_TIMEOUT);
    } else if (it->tx_state == CN_ISOTP_TX_CF) {
        cn_isotp_err_t e = tx_pump(it, now);
        if (e != CN_ISOTP_OK) {
            r = e;
        }
    }
    return r;
}
