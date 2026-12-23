/* SPDX-License-Identifier: Apache-2.0
 * Upload adapter: turns the body of PUT /api/ota/upload (header | signature | image) into the messages cn_ota already
 * understands from BLE (BEGIN, Data chunks with CRC-32, FINISH), and reads cn_ota's notifications (RESP / ACK / NAK / EVENT).
 * It decides nothing about the image: signature, board, version floor, TX_BUILT, mock refusal and the interlocks are cn_ota's.
 * Portable C, no ESP-IDF; the io hooks post to the OTA task on target and call cn_ota directly in the host tests. */
#include <stdio.h>
#include <string.h>

#include "cn_web.h"

static void put16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)(v >> 8); }
static void put32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)((v >> 8) & 0xFFu); p[2] = (uint8_t)((v >> 16) & 0xFFu); p[3] = (uint8_t)(v >> 24);
}
static uint16_t get16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8)); }
static uint32_t get32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static bool active(const cn_web_up_t *u)
{
    return u->st == CN_UP_HDR || u->st == CN_UP_BEGIN_WAIT || u->st == CN_UP_SEND || u->st == CN_UP_FINISH_WAIT;
}

static void fail(cn_web_up_t *u, uint16_t err, bool send_abort)
{
    if (u->st == CN_UP_FAIL || u->st == CN_UP_DONE || u->st == CN_UP_IDLE) {
        return;
    }
    u->st = CN_UP_FAIL;
    u->err = err;
    if (send_abort && u->began && !u->abort_sent && u->io.ctl != NULL) {
        uint8_t a = CN_OTA_OP_ABORT;
        u->abort_sent = true;
        (void)u->io.ctl(u->io.ctx, &a, 1);                       /* best effort: the session is dropped, the slot stays invalid */
    }
    u->began = false;
}

uint16_t cn_web_up_start(cn_web_up_t *u, const cn_web_up_io_t *io, bool has_clen, uint32_t clen, uint32_t now)
{
    memset(u, 0, sizeof *u);
    u->io = *io;
    if (!has_clen) {
        return CN_UP_E_LENGTH;
    }
    if (clen > CN_WEB_UP_MAX) {
        return CN_UP_E_TOOBIG;
    }
    if (clen < CN_WEB_UP_PREFIX + CN_OTA_IMAGE_MIN) {
        return CN_UP_E_LENGTH;
    }
    u->clen = clen;
    u->st = CN_UP_HDR;
    u->start_ms = now;
    u->last_ms = now;
    return CN_UP_E_NONE;
}

/* send what is queued locally (BEGIN, a full chunk, FINISH) if the OTA task takes it; false = still blocked */
static bool pump(cn_web_up_t *u, uint32_t now)
{
    if (u->begin_pend) {
        uint8_t m[CN_OTA_BEGIN_LEN];
        m[0] = CN_OTA_OP_BEGIN;
        memcpy(&m[1], u->hdr, CN_WEB_UP_PREFIX);                 /* header (128) then signature (64): the body order */
        u->begin_pend = false;
        u->st = CN_UP_BEGIN_WAIT;
        if (u->io.ctl(u->io.ctx, m, sizeof m) != 0) {
            u->begin_pend = true;
            u->st = CN_UP_HDR;
            return false;
        }
        u->last_ms = now;
        return u->st != CN_UP_FAIL;
    }
    if (u->st == CN_UP_SEND && u->fill > 0u && (u->fill == u->chunk_max || u->sent + u->fill == u->image_len)) {
        if (u->sent - u->acked + u->fill > u->window) {
            return false;                                        /* window full: wait for an ACK */
        }
        put16(&u->chunk[0], u->seq);
        put32(&u->chunk[2], u->sent);
        put32(&u->chunk[6], cn_ota_crc32(&u->chunk[CN_OTA_CHUNK_PREFIX], u->fill));
        size_t n = CN_OTA_CHUNK_PREFIX + (size_t)u->fill;
        uint16_t f = u->fill;
        if (u->io.data(u->io.ctx, u->chunk, n) != 0) {
            return false;                                        /* queue full: retried */
        }
        u->sent += f;
        u->seq = (uint16_t)(u->seq + 1u);
        u->fill = 0;
        u->last_ms = now;
        if (u->st == CN_UP_SEND && u->sent == u->image_len) {
            u->finish_pend = true;
        }
    }
    if (u->finish_pend && u->st == CN_UP_SEND && u->sent == u->image_len && u->fill == 0u) {
        uint8_t f = CN_OTA_OP_FINISH;
        u->finish_pend = false;
        u->st = CN_UP_FINISH_WAIT;
        if (u->io.ctl(u->io.ctx, &f, 1) != 0) {
            u->finish_pend = true;
            u->st = CN_UP_SEND;
            return false;
        }
        u->last_ms = now;
    }
    return true;
}

cn_up_state_t cn_web_up_feed(cn_web_up_t *u, const uint8_t *p, size_t n, size_t *used, uint32_t now)
{
    size_t i = 0;
    *used = 0;
    while (active(u)) {
        (void)pump(u, now);
        if (u->st == CN_UP_HDR && !u->begin_pend) {
            if (i >= n) {
                break;
            }
            size_t take = CN_WEB_UP_PREFIX - u->got;
            if (take > n - i) {
                take = n - i;
            }
            memcpy(&u->hdr[u->got], &p[i], take);
            u->got += (uint32_t)take;
            i += take;
            u->last_ms = now;
            if (u->got == CN_WEB_UP_PREFIX) {
                u->image_len = get32(&u->hdr[20]);
                if (u->clen != CN_WEB_UP_PREFIX + u->image_len) {   /* the header says how long the image is: must match exactly */
                    fail(u, CN_UP_E_LENGTH, false);
                    break;
                }
                u->begin_pend = true;
            }
            continue;
        }
        if (u->st == CN_UP_SEND) {
            bool full = u->fill == u->chunk_max || u->sent + u->fill == u->image_len;
            if (full || i >= n) {
                break;                                           /* blocked on the window / the queue, or out of input */
            }
            size_t room = (size_t)u->chunk_max - u->fill;
            size_t rest = (size_t)(u->image_len - u->sent - u->fill);
            size_t take = n - i;
            if (take > room) {
                take = room;
            }
            if (take > rest) {
                take = rest;
            }
            memcpy(&u->chunk[CN_OTA_CHUNK_PREFIX + u->fill], &p[i], take);
            u->fill = (uint16_t)(u->fill + take);
            u->got += (uint32_t)take;
            i += take;
            u->last_ms = now;
            continue;
        }
        break;                                                   /* BEGIN_WAIT / FINISH_WAIT / pending retry: caller waits */
    }
    *used = i;
    return u->st;
}

void cn_web_up_on_notify(cn_web_up_t *u, const uint8_t *b, size_t n, uint32_t now)
{
    if (n == 0u || !active(u)) {
        return;
    }
    switch (b[0]) {
    case CN_OTA_N_RESP:
        if (n < CN_OTA_RESP_LEN) {
            return;
        }
        if (b[1] == CN_OTA_OP_BEGIN && u->st == CN_UP_BEGIN_WAIT) {
            uint16_t err = get16(&b[2]);
            if (err != 0u) {
                fail(u, err, false);
            } else if (get32(&b[6]) != 0u) {
                fail(u, CN_UP_E_SESSION, false);                 /* a resume of somebody else's session: never taken over */
            } else {
                uint16_t cm = get16(&b[12]);
                u->chunk_max = cm > CN_OTA_CHUNK_MAX ? (uint16_t)CN_OTA_CHUNK_MAX : cm;
                u->window = get16(&b[14]) != 0u ? get16(&b[14]) : (uint16_t)CN_OTA_WINDOW_BYTES;
                if (u->chunk_max == 0u || u->window < u->chunk_max) {
                    u->began = true;
                    u->ever_began = true;
                    fail(u, CN_OTA_ERR_BAD_LENGTH, true);
                    return;
                }
                u->began = true;
                u->ever_began = true;
                u->acked = 0;
                u->st = CN_UP_SEND;
                u->last_ms = now;
            }
        } else if (b[1] == CN_OTA_OP_FINISH && u->st == CN_UP_FINISH_WAIT) {
            uint16_t err = get16(&b[2]);
            if (err == 0u) {
                u->st = CN_UP_DONE;
                u->began = false;
                u->last_ms = now;
            } else {
                fail(u, err, true);                              /* refused FINISH keeps the session: drop it */
            }
        }
        break;
    case CN_OTA_N_ACK:
        if (n >= CN_OTA_ACK_LEN) {
            uint32_t off = get32(&b[2]);
            if (off > u->acked && off <= u->sent) {
                u->acked = off;
                u->last_ms = now;
            }
        }
        break;
    case CN_OTA_N_NAK:
        if (n >= CN_OTA_NAK_LEN) {
            fail(u, get16(&b[2]), true);
        }
        break;
    case CN_OTA_N_EVENT:
        if (n >= CN_OTA_EVENT_LEN && get16(&b[2]) != 0u) {
            u->began = false;                                    /* cn_ota ended the session itself (bus active, V12, timeout) */
            fail(u, get16(&b[2]), false);
        }
        break;
    default:
        break;
    }
}

void cn_web_up_tick(cn_web_up_t *u, uint32_t now)
{
    if (!active(u)) {
        return;
    }
    (void)pump(u, now);
    if ((uint32_t)(now - u->start_ms) >= CN_WEB_UP_TOTAL_MS) {
        fail(u, CN_OTA_ERR_TIMEOUT_TOTAL, true);
    } else if ((uint32_t)(now - u->last_ms) >= CN_WEB_UP_IDLE_MS) {
        fail(u, CN_OTA_ERR_TIMEOUT_IDLE, true);
    }
}

void cn_web_up_abort(cn_web_up_t *u, uint16_t err)
{
    fail(u, err, true);
}

bool cn_web_up_waiting(const cn_web_up_t *u)
{
    if (u->st == CN_UP_BEGIN_WAIT || u->st == CN_UP_FINISH_WAIT || u->begin_pend || u->finish_pend) {
        return true;
    }
    return u->st == CN_UP_SEND && u->fill > 0u && (u->fill == u->chunk_max || u->sent + u->fill == u->image_len);
}

int cn_web_up_http(const cn_web_up_t *u)
{
    if (u->st == CN_UP_DONE) {
        return 200;
    }
    return u->st == CN_UP_FAIL ? cn_web_err_http(u->err) : 500;
}

size_t cn_web_up_json(const cn_web_up_t *u, char *buf, size_t cap)
{
    bool ok = u->st == CN_UP_DONE;
    int n = snprintf(buf, cap, "{\"ok\":%s,\"code\":\"0x%04x\",\"name\":\"%s\",\"sent\":%u,\"image_len\":%u}", ok ? "true" : "false",
                     (unsigned)(ok ? 0u : u->err), cn_web_err_name(ok ? 0u : u->err), (unsigned)u->acked, (unsigned)u->image_len);
    return n > 0 && (size_t)n < cap ? (size_t)n : 0u;
}
