/* SPDX-License-Identifier: Apache-2.0
 * Portable OTA core (see cn_ota.h, OTA_PROTOCOL.md CONTRACT v3, OTA_DESIGN.md). No platform header. */
#include "cn_ota.h"

#include <string.h>

#include "cn_ed25519.h"

/* fw-info magic, stored INVERTED (each byte ^ 0xFF) so that this firmware's own code does not contain the plain magic:
 * the only plain occurrence in an image is its fw-info record (OTA_PROTOCOL.md 2.4 requires exactly one). */
static const uint8_t k_fwi_magic_inv[CN_OTA_FWINFO_MAGIC_LEN] = {
    0xBC, 0xB1, 0xB9, 0xA8, 0xB6, 0xB1, 0xB9, 0xB0, 0x5A, 0xA5, 0x3C, 0xC3, 0x69, 0x96, 0xF0, 0x0F,
};
static const uint8_t k_hdr_magic[8] = { 'C', 'N', 'O', 'T', 'A', 'H', 'D', 'R' };

static uint8_t fwi_magic(unsigned i)
{
    return (uint8_t)(k_fwi_magic_inv[i] ^ 0xFFu);
}

static uint16_t rd16(const uint8_t *p)
{
    return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8));
}

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static void wr16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static void wr32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu);
    p[3] = (uint8_t)(v >> 24);
}

/* ================================================================ pure helpers */

uint32_t cn_ota_crc32(const uint8_t *d, size_t n)
{
    uint32_t c = 0xFFFFFFFFu;
    for (size_t i = 0; i < n; i++) {
        c ^= d[i];
        for (unsigned k = 0; k < 8u; k++) {
            c = (c & 1u) != 0u ? (c >> 1) ^ 0xEDB88320u : c >> 1;
        }
    }
    return c ^ 0xFFFFFFFFu;
}

bool cn_ota_hdr_parse(const uint8_t *b, size_t len, cn_ota_hdr_t *h)
{
    if (b == NULL || h == NULL || len < CN_OTA_HDR_LEN) {
        return false;
    }
    memset(h, 0, sizeof *h);
    h->format_version = rd16(&b[8]);
    h->header_len = rd16(&b[10]);
    h->board_id = rd32(&b[12]);
    h->fw_version = rd32(&b[16]);
    h->image_len = rd32(&b[20]);
    h->flags = rd32(&b[24]);
    h->key_id = b[28];
    h->sig_alg = b[29];
    h->reserved0 = rd16(&b[30]);
    memcpy(h->sha256, &b[32], 32);
    memcpy(h->version_str, &b[64], 32);
    return true;
}

/* printable ASCII 1..31 chars, NUL-terminated, NUL-padded */
static bool vstr_ok(const uint8_t *s)
{
    unsigned n = 0;
    while (n < 32u && s[n] != 0u) {
        if (s[n] < 0x20u || s[n] > 0x7Eu) {
            return false;
        }
        n++;
    }
    if (n == 0u || n > 31u) {
        return false;
    }
    for (unsigned i = n; i < 32u; i++) {
        if (s[i] != 0u) {
            return false;
        }
    }
    return true;
}

bool cn_ota_version_allowed(uint32_t fw_version, uint32_t running_version, uint32_t min_version)
{
    return fw_version > running_version && fw_version > min_version;
}

uint32_t cn_ota_min_after_confirm(uint32_t min_version, uint32_t running_version)
{
    return running_version > min_version ? running_version : min_version;
}

uint16_t cn_ota_hdr_check(const cn_ota_hdr_t *h, const uint8_t raw[CN_OTA_HDR_LEN], uint32_t board_id,
                          uint32_t running_version, uint32_t min_version)
{
    if (h == NULL || raw == NULL) {
        return CN_OTA_ERR_BAD_LENGTH;
    }
    if (memcmp(raw, k_hdr_magic, sizeof k_hdr_magic) != 0) {
        return CN_OTA_ERR_HDR_MAGIC;
    }
    if (h->format_version != CN_OTA_FORMAT_VERSION || h->header_len != CN_OTA_HDR_LEN ||
        h->sig_alg != CN_OTA_SIG_ALG_ED25519) {
        return CN_OTA_ERR_HDR_FORMAT;
    }
    if (h->board_id != board_id) {
        return CN_OTA_ERR_HDR_BOARD;
    }
    if (h->image_len < CN_OTA_IMAGE_MIN || h->image_len > CN_OTA_SLOT_SIZE) {
        return CN_OTA_ERR_HDR_SIZE;
    }
    if ((h->flags & ~CN_OTA_FLAGS_KNOWN) != 0u || h->reserved0 != 0u || !vstr_ok(&raw[64])) {
        return CN_OTA_ERR_HDR_FIELDS;
    }
    for (unsigned i = 96; i < CN_OTA_HDR_LEN; i++) {
        if (raw[i] != 0u) {
            return CN_OTA_ERR_HDR_FIELDS;
        }
    }
    if ((h->flags & CN_OTA_FLAG_TX_ENABLED) != 0u) {
        return CN_OTA_ERR_TX_ENABLED;                     /* a transmit-capable image is NEVER accepted over the air */
    }
    if (!cn_ota_version_allowed(h->fw_version, running_version, min_version)) {
        return CN_OTA_ERR_DOWNGRADE;
    }
    return CN_OTA_OK;
}

bool cn_ota_keys_present(const cn_ota_key_t *keys, size_t n_keys)
{
    if (keys == NULL) {
        return false;
    }
    for (size_t i = 0; i < n_keys; i++) {
        if (keys[i].key_id != 0u) {
            return true;
        }
    }
    return false;
}

uint16_t cn_ota_sig_check(const cn_ota_key_t *keys, size_t n_keys, const uint8_t hdr[CN_OTA_HDR_LEN],
                          const uint8_t sig[CN_OTA_SIG_LEN])
{
    if (keys == NULL || hdr == NULL || sig == NULL) {
        return CN_OTA_ERR_KEY_UNKNOWN;
    }
    uint8_t id = hdr[28];
    if (id == 0u) {
        return CN_OTA_ERR_KEY_UNKNOWN;
    }
    for (size_t i = 0; i < n_keys; i++) {
        if (keys[i].key_id == id) {
            return cn_ed25519_verify(sig, hdr, CN_OTA_HDR_LEN, keys[i].pub) ? CN_OTA_OK : CN_OTA_ERR_SIGNATURE;
        }
    }
    return CN_OTA_ERR_KEY_UNKNOWN;
}

/* 2026-12-04: only an adapter that is itself transmitting (gate open / polling) blocks an update. The car being awake, foreign traffic on the
 * bus and the 12 V level (>= 13 V "running") are no longer reasons: on the ID.3 they were almost never met together, so no update could
 * be installed (see the test of 2026-12-04: refused at 13 V and above, refused at 12.3 V, accepted at 12.7 V but the restart was refused). */
static bool bus_active(const cn_ota_env_t *e)
{
    return e->gate_open || e->polling;
}

/* CONTRACT v3: after a car was seen since boot (a CAN frame, or a valid V12 >= 6 V) a missing / invalid / < 6 V reading
 * can no longer mean "bench, no car": the "car running" interlock would be blind, so it is refused (0x0105) */
static bool v12_unusable(const cn_ota_env_t *e)
{
    return e->car_seen && (!e->v12_valid || e->v12_mv < CN_OTA_V12_NOCAR_MV);
}

/* V12 too low (or unusable after a car was seen) for the given floor; below 6 V without a car: bench, allowed */
static bool v12_low(const cn_ota_env_t *e, uint16_t floor_mv)
{
    return v12_unusable(e) || (e->v12_valid && e->v12_mv >= CN_OTA_V12_NOCAR_MV && e->v12_mv < floor_mv);
}

uint16_t cn_ota_chunk_max(uint16_t mtu)
{
    uint32_t pl = mtu > 3u ? (uint32_t)mtu - 3u : 0u;
    if (pl > CN_OTA_ATT_MAX_PAYLOAD) {
        pl = CN_OTA_ATT_MAX_PAYLOAD;
    }
    return (uint16_t)(pl > CN_OTA_CHUNK_PREFIX ? pl - CN_OTA_CHUNK_PREFIX : 0u);
}

uint16_t cn_ota_interlock_begin(bool window_open, const cn_ota_env_t *e)
{
    if (!window_open) {
        return CN_OTA_ERR_WINDOW_CLOSED;
    }
    if (e == NULL || !e->link_secure) {
        return CN_OTA_ERR_LINK_NOT_SECURE;
    }
    if (bus_active(e)) {
        return CN_OTA_ERR_BUS_ACTIVE;
    }
    if (v12_low(e, CN_OTA_V12_MIN_MV)) {
        return CN_OTA_ERR_V12_LOW;                         /* with a car: V12 >= 12.0 V (the core's undervoltage level) and a valid reading */
    }
    return CN_OTA_OK;
}

uint16_t cn_ota_interlock_session(bool window_open, const cn_ota_env_t *e)
{
    if (!window_open) {
        return CN_OTA_ERR_WINDOW_CLOSED;
    }
    if (e == NULL) {
        return CN_OTA_ERR_BUS_ACTIVE;
    }
    if (v12_low(e, CN_OTA_V12_ABORT_MV)) {
        return CN_OTA_ERR_V12_LOW;                         /* v3.1: also below the core's undervoltage level */
    }
    if (bus_active(e)) {
        return CN_OTA_ERR_BUS_ACTIVE;
    }
    return CN_OTA_OK;
}

uint16_t cn_ota_interlock_commit(bool window_open, const cn_ota_env_t *e)
{
    uint16_t il = cn_ota_interlock_session(window_open, e);
    if (il != CN_OTA_OK) {
        return il;
    }
    if (v12_low(e, CN_OTA_V12_MIN_MV)) {
        return CN_OTA_ERR_V12_LOW;                         /* the new image must not boot into the core's undervoltage rule */
    }
    return CN_OTA_OK;
}

uint16_t cn_ota_window_close_reason(const cn_ota_env_t *e)
{
    if (e == NULL) {
        return CN_OTA_ERR_BUS_ACTIVE;
    }
    if (bus_active(e)) {                                   /* only a transmitting adapter closes the window */
        return CN_OTA_ERR_BUS_ACTIVE;
    }
    return CN_OTA_OK;
}

bool cn_ota_window_from_boot(bool power_on_reset, uint8_t pc_count_after_boot, bool repair_gesture)
{
    return power_on_reset && !repair_gesture && pc_count_after_boot == CN_OTA_GESTURE_POR_COUNT;
}

bool cn_ota_fwinfo_parse(const uint8_t *b, size_t len, cn_ota_fwinfo_t *fi)
{
    if (b == NULL || fi == NULL || len < CN_OTA_FWINFO_LEN) {
        return false;
    }
    for (unsigned i = 0; i < CN_OTA_FWINFO_MAGIC_LEN; i++) {
        if (b[i] != fwi_magic(i)) {
            return false;
        }
    }
    fi->board_id = rd32(&b[16]);
    fi->fw_version = rd32(&b[20]);
    fi->flags = rd32(&b[24]);
    fi->reserved = rd32(&b[28]);
    memcpy(fi->version_str, &b[32], 32);
    return true;
}

uint8_t cn_ota_ctl_wellformed(const uint8_t *b, size_t n)
{
    if (b == NULL || n == 0u) {
        return CN_OTA_ATT_MALFORMED;
    }
    switch (b[0]) {
    case CN_OTA_OP_BEGIN:
        return n == CN_OTA_BEGIN_LEN ? 0u : CN_OTA_ATT_MALFORMED;
    case CN_OTA_OP_STATUS:
    case CN_OTA_OP_ABORT:
    case CN_OTA_OP_FINISH:
    case CN_OTA_OP_REBOOT:
    case CN_OTA_OP_WIFI_ON:                               /* CONTRACT v4: answered by the glue (web UI), BAD_OPCODE in cn_ota */
        return n == 1u ? 0u : CN_OTA_ATT_MALFORMED;
    default:
        return CN_OTA_ATT_MALFORMED;
    }
}

cn_ota_selftest_t cn_ota_selftest_eval(const cn_ota_selftest_in_t *in)
{
    /* tx_built does NOT gate this (cn_ota.h, 2026-12-02): every image can transmit since WP3, by design. */
    if (in == NULL || in->can_tx_attempts != 0u || in->can_normal_mode_seen) {
        return CN_OTA_SELFTEST_FAIL;
    }
    bool ble_ok = in->ble_synced && (in->ble_secure_seen || in->ble_adv_ms >= CN_OTA_SELFTEST_ADV_MS);
    if (in->uptime_ms >= CN_OTA_SELFTEST_MIN_MS && in->core_init_ok && in->owner_loops >= CN_OTA_SELFTEST_MIN_LOOPS &&
        ble_ok && in->ota_service_ok) {
        return CN_OTA_SELFTEST_PASS;
    }
    if (in->uptime_ms >= CN_OTA_SELFTEST_DEADLINE_MS) {
        return CN_OTA_SELFTEST_FAIL;
    }
    return CN_OTA_SELFTEST_WAIT;
}

/* ================================================================ state machine */

static void emit(cn_ota_t *o, const uint8_t *b, size_t n)
{
    if (o->cfg.notify != NULL) {
        o->cfg.notify(o->cfg.notify_ctx, b, n);
    }
}

static uint8_t info_flags(const cn_ota_t *o, const cn_ota_env_t *e)
{
    uint8_t f = 0;
    if (o->window_open) {
        f |= CN_OTA_IF_WINDOW_OPEN;
    }
    if (o->state >= CN_OTA_ST_RECEIVING) {
        f |= CN_OTA_IF_SESSION;
    }
    if (o->cfg.pending_verify) {
        f |= CN_OTA_IF_PENDING_VERIFY;
    }
    if (cn_ota_keys_present(o->cfg.keys, CN_OTA_KEY_SLOTS)) {
        f |= CN_OTA_IF_KEYS;
    }
    if (e != NULL && cn_ota_interlock_begin(o->window_open, e) == CN_OTA_OK) {
        f |= CN_OTA_IF_INTERLOCK_OK;
    }
    if (o->cfg.mock_build) {
        f |= CN_OTA_IF_MOCK;
    }
    return f;
}

static void resp(cn_ota_t *o, uint8_t op, uint16_t err, const cn_ota_env_t *e)
{
    if (err != CN_OTA_OK) {
        o->last_err = err;
    }
    uint8_t b[CN_OTA_RESP_LEN];
    b[0] = CN_OTA_N_RESP;
    b[1] = op;
    wr16(&b[2], err);
    b[4] = (uint8_t)o->state;
    b[5] = info_flags(o, e);
    wr32(&b[6], o->next_offset);
    wr16(&b[10], o->next_seq);
    wr16(&b[12], o->ctl_chunk_max);                       /* CONTRACT v3: min(MTU - 3, 244) - 10 of this command */
    wr16(&b[14], (uint16_t)CN_OTA_WINDOW_BYTES);
    emit(o, b, sizeof b);
}

static void ack(cn_ota_t *o)
{
    uint8_t b[CN_OTA_ACK_LEN];
    b[0] = CN_OTA_N_ACK;
    b[1] = (uint8_t)o->state;
    wr32(&b[2], o->next_offset);
    wr16(&b[6], o->next_seq);
    emit(o, b, sizeof b);
}

static void nak(cn_ota_t *o, uint16_t err, uint32_t now)
{
    if (o->nak_hold && (uint32_t)(now - o->nak_ms) < CN_OTA_NAK_HOLDOFF_MS) {
        return;                                            /* one NAK, then quiet until progress or 500 ms */
    }
    o->nak_hold = true;
    o->nak_ms = now;
    uint8_t b[CN_OTA_NAK_LEN];
    b[0] = CN_OTA_N_NAK;
    b[1] = (uint8_t)o->state;
    wr16(&b[2], err);
    wr32(&b[4], o->next_offset);
    wr16(&b[8], o->next_seq);
    emit(o, b, sizeof b);
}

static void event(cn_ota_t *o, uint16_t err)
{
    uint8_t b[CN_OTA_EVENT_LEN];
    b[0] = CN_OTA_N_EVENT;
    b[1] = (uint8_t)o->state;
    wr16(&b[2], err);
    wr32(&b[4], o->next_offset);
    emit(o, b, sizeof b);
}

/* ends the session: the inactive slot is discarded, the boot partition is NOT touched */
static void end_session(cn_ota_t *o, uint16_t err)
{
    if (o->flash_open && o->cfg.flash.abort != NULL) {
        o->cfg.flash.abort(o->cfg.flash.ctx);
    }
    o->flash_open = false;
    o->sig_ok = false;
    o->state = o->window_open ? CN_OTA_ST_IDLE : CN_OTA_ST_DISABLED;
    o->next_offset = 0;
    o->next_seq = 0;
    o->nak_hold = false;
    memset(o->begin_msg, 0, sizeof o->begin_msg);
    if (err != CN_OTA_OK) {
        o->last_err = err;
    }
}

static void fail_event(cn_ota_t *o, uint16_t err)
{
    end_session(o, err);
    event(o, err);
}

void cn_ota_init(cn_ota_t *o, const cn_ota_cfg_t *cfg)
{
    memset(o, 0, sizeof *o);
    if (cfg != NULL) {
        o->cfg = *cfg;
    }
    o->state = CN_OTA_ST_DISABLED;                         /* OFF by default: only a local action opens the window */
}

void cn_ota_open_window(cn_ota_t *o, uint32_t now, uint32_t duration_ms)
{
    if (duration_ms == 0u) {
        return;
    }
    o->window_open = true;
    o->window_end_ms = now + duration_ms;
    if (o->state == CN_OTA_ST_DISABLED) {
        o->state = CN_OTA_ST_IDLE;
    }
}

bool cn_ota_session_active(const cn_ota_t *o)
{
    return o->state == CN_OTA_ST_RECEIVING || o->state == CN_OTA_ST_PAUSED || o->state == CN_OTA_ST_VERIFYING;
}

void cn_ota_close_window(cn_ota_t *o, uint16_t reason)
{
    if (!o->window_open) {
        return;
    }
    o->window_open = false;
    if (cn_ota_session_active(o)) {
        fail_event(o, reason);
    } else if (o->state == CN_OTA_ST_IDLE) {
        o->state = CN_OTA_ST_DISABLED;
        if (reason != CN_OTA_OK) {
            o->last_err = reason;
        }
    }
    /* READY stays READY: the verified image is already activated and starts at the next reset */
}

static void fw_scan(cn_ota_t *o, const uint8_t *d, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        uint8_t c = d[i];
        if (o->fw_capturing) {
            o->fw_rec[o->fw_cap_n++] = c;
            if (o->fw_cap_n >= (uint8_t)sizeof o->fw_rec) {
                o->fw_capturing = false;
            }
        }
        /* the magic has no self-overlap (its first byte occurs nowhere else in it), so a restart is exact */
        if (c == fwi_magic(o->fw_match)) {
            o->fw_match++;
            if (o->fw_match == CN_OTA_FWINFO_MAGIC_LEN) {
                o->fw_match = 0;
                if (o->fw_count < 255u) {
                    o->fw_count++;
                }
                if (o->fw_count == 1u) {
                    o->fw_capturing = true;
                    o->fw_cap_n = 0;
                }
            }
        } else {
            o->fw_match = c == fwi_magic(0) ? 1u : 0u;
        }
    }
}

/* fw-info record vs header (section 2.4) */
static uint16_t fw_check(const cn_ota_t *o)
{
    if (o->fw_count != 1u || o->fw_cap_n != (uint8_t)sizeof o->fw_rec || o->fw_capturing) {
        return CN_OTA_ERR_FWINFO;
    }
    const uint8_t *r = o->fw_rec;                          /* record without its 16-byte magic */
    uint32_t board = rd32(&r[0]), ver = rd32(&r[4]), flags = rd32(&r[8]), rsv = rd32(&r[12]);
    if ((flags & CN_OTA_FWI_TX_BUILT) != 0u) {
        return CN_OTA_ERR_FWINFO;                          /* the image itself says it can transmit: never over the air */
    }
    if (board != o->hdr.board_id || ver != o->hdr.fw_version || rsv != 0u ||
        (flags & CN_OTA_FLAGS_KNOWN) != (o->hdr.flags & CN_OTA_FLAGS_KNOWN) || (flags & ~CN_OTA_FLAGS_KNOWN) != 0u ||
        memcmp(&r[16], o->hdr.version_str, 32) != 0) {
        return CN_OTA_ERR_FWINFO;
    }
    return CN_OTA_OK;
}

static void do_begin(cn_ota_t *o, const uint8_t *b, size_t n, const cn_ota_env_t *e, uint16_t mtu, uint32_t now)
{
    if (n != CN_OTA_BEGIN_LEN || mtu < CN_OTA_MIN_MTU) {
        resp(o, CN_OTA_OP_BEGIN, CN_OTA_ERR_BAD_LENGTH, e);
        return;
    }
    if (o->state == CN_OTA_ST_VERIFYING || o->state == CN_OTA_ST_READY) {
        resp(o, CN_OTA_OP_BEGIN, CN_OTA_ERR_BAD_STATE, e);
        return;
    }
    bool in_session = o->state == CN_OTA_ST_RECEIVING || o->state == CN_OTA_ST_PAUSED;
    bool same = in_session && memcmp(o->begin_msg, &b[1], sizeof o->begin_msg) == 0;
    if (in_session && !same) {
        resp(o, CN_OTA_OP_BEGIN, CN_OTA_ERR_BUSY, e);      /* one session at a time: ABORT it first */
        return;
    }
    uint16_t il = cn_ota_interlock_begin(o->window_open, e);
    if (il != CN_OTA_OK) {
        resp(o, CN_OTA_OP_BEGIN, il, e);
        return;
    }
    if (same) {                                            /* resume (section 8.1): signature already verified */
        o->state = CN_OTA_ST_RECEIVING;
        o->chunk_max = cn_ota_chunk_max(mtu);              /* the new connection's MTU */
        o->last_activity_ms = now;
        o->nak_hold = false;
        o->n_resumes++;
        resp(o, CN_OTA_OP_BEGIN, CN_OTA_OK, e);
        return;
    }
    if (!cn_ota_keys_present(o->cfg.keys, CN_OTA_KEY_SLOTS)) {
        resp(o, CN_OTA_OP_BEGIN, CN_OTA_ERR_NO_KEYS, e);
        return;
    }
    const uint8_t *hdr = &b[1];
    const uint8_t *sig = &b[1u + CN_OTA_HDR_LEN];
    cn_ota_hdr_t h;
    (void)cn_ota_hdr_parse(hdr, CN_OTA_HDR_LEN, &h);
    uint16_t err = cn_ota_hdr_check(&h, hdr, o->cfg.board_id, o->cfg.running_version, o->cfg.min_version);
    if (err == CN_OTA_OK && ((h.flags & CN_OTA_FLAG_MOCK) != 0u) != o->cfg.mock_build) {
        err = CN_OTA_ERR_MOCK_MISMATCH;                    /* round 3 L5: a mock image never goes to a real device, nor back */
    }
    if (err == CN_OTA_OK) {
        err = cn_ota_sig_check(o->cfg.keys, CN_OTA_KEY_SLOTS, hdr, sig);   /* BEFORE anything touches flash */
    }
    if (err != CN_OTA_OK) {
        resp(o, CN_OTA_OP_BEGIN, err, e);
        return;
    }
    if (o->cfg.flash.begin == NULL || o->cfg.flash.begin(o->cfg.flash.ctx, h.image_len) != 0) {
        resp(o, CN_OTA_OP_BEGIN, CN_OTA_ERR_FLASH, e);
        return;
    }
    o->flash_open = true;
    o->sig_ok = true;
    o->hdr = h;
    memcpy(o->begin_msg, &b[1], sizeof o->begin_msg);
    o->next_offset = 0;
    o->next_seq = 0;
    o->chunk_max = cn_ota_chunk_max(mtu);
    cn_sha256_init(&o->sha);
    o->fw_match = 0;
    o->fw_cap_n = 0;
    o->fw_capturing = false;
    o->fw_count = 0;
    o->session_start_ms = now;
    o->last_activity_ms = now;
    o->nak_hold = false;
    o->state = CN_OTA_ST_RECEIVING;
    o->last_err = CN_OTA_OK;
    o->n_sessions++;
    resp(o, CN_OTA_OP_BEGIN, CN_OTA_OK, e);
}

static void do_finish(cn_ota_t *o, const cn_ota_env_t *e, uint32_t now)
{
    if (o->state != CN_OTA_ST_RECEIVING) {
        resp(o, CN_OTA_OP_FINISH, CN_OTA_ERR_BAD_STATE, e);
        return;
    }
    if (o->next_offset != o->hdr.image_len) {
        resp(o, CN_OTA_OP_FINISH, CN_OTA_ERR_INCOMPLETE, e);  /* session kept */
        return;
    }
    /* CONTRACT v3: the environment of THIS command must pass the session interlocks before anything is finalised; the
     * window's own expiry counts even between two ticks. Refused: session kept (RECEIVING, hash context untouched), the
     * next tick applies section 7 (a persisting condition ends the session there). */
    bool win = o->window_open && (int32_t)(now - o->window_end_ms) < 0;
    uint16_t il = cn_ota_interlock_commit(win, e);
    if (il != CN_OTA_OK) {
        resp(o, CN_OTA_OP_FINISH, il, e);
        return;
    }
    o->last_activity_ms = now;
    o->state = CN_OTA_ST_VERIFYING;
    uint8_t dig[CN_SHA256_LEN];
    cn_sha256_final(&o->sha, dig);
    uint16_t err = CN_OTA_OK;
    if (!o->sig_ok) {
        err = CN_OTA_ERR_SIGNATURE;                        /* defensive: no session without a verified signature */
    } else if (memcmp(dig, o->hdr.sha256, sizeof dig) != 0) {
        err = CN_OTA_ERR_HASH;
    } else {
        err = fw_check(o);
    }
    if (err == CN_OTA_OK && (o->cfg.flash.finish == NULL || o->cfg.flash.finish(o->cfg.flash.ctx) != 0)) {
        err = CN_OTA_ERR_FLASH;
    }
    if (err == CN_OTA_OK) {
        o->flash_open = false;                             /* closed by finish: nothing left to abort */
        if (o->cfg.flash.activate == NULL || o->cfg.flash.activate(o->cfg.flash.ctx) != 0) {
            err = CN_OTA_ERR_FLASH;
        }
    }
    if (err != CN_OTA_OK) {
        end_session(o, err);
        resp(o, CN_OTA_OP_FINISH, err, e);
        return;
    }
    o->state = CN_OTA_ST_READY;
    resp(o, CN_OTA_OP_FINISH, CN_OTA_OK, e);
}

static void send_status(cn_ota_t *o, const cn_ota_env_t *e, uint32_t now)
{
    uint8_t b[CN_OTA_STATUS_LEN];
    b[0] = CN_OTA_N_STATUS;
    cn_ota_info(o, e, now, &b[1]);
    emit(o, b, sizeof b);
}

void cn_ota_on_control(cn_ota_t *o, const uint8_t *b, size_t n, const cn_ota_env_t *e, uint16_t mtu, uint32_t now)
{
    if (b == NULL || n == 0u) {
        return;
    }
    uint8_t op = b[0];
    o->ctl_chunk_max = cn_ota_chunk_max(mtu);
    if (op == CN_OTA_OP_STATUS) {
        if (mtu < CN_OTA_STATUS_MIN_MTU) {
            uint16_t keep = o->last_err;                   /* CONTRACT v3: 29 bytes do not fit, say so (not an OTA error) */
            resp(o, op, CN_OTA_ERR_BAD_LENGTH, e);
            o->last_err = keep;
            return;
        }
        send_status(o, e, now);
        return;
    }
    if (op < CN_OTA_OP_BEGIN || op > CN_OTA_OP_REBOOT) {
        resp(o, op, CN_OTA_ERR_BAD_OPCODE, e);
        return;
    }
    if (op != CN_OTA_OP_BEGIN && n != 1u) {
        resp(o, op, CN_OTA_ERR_BAD_LENGTH, e);
        return;
    }
    if (o->state == CN_OTA_ST_DISABLED) {
        resp(o, op, CN_OTA_ERR_WINDOW_CLOSED, e);
        return;
    }
    switch (op) {
    case CN_OTA_OP_BEGIN:
        do_begin(o, b, n, e, mtu, now);
        break;
    case CN_OTA_OP_ABORT:
        if (o->state == CN_OTA_ST_READY) {
            resp(o, op, CN_OTA_ERR_BAD_STATE, e);
        } else {
            if (cn_ota_session_active(o)) {
                end_session(o, CN_OTA_ERR_ABORTED);
            }
            resp(o, op, CN_OTA_OK, e);
        }
        break;
    case CN_OTA_OP_FINISH:
        do_finish(o, e, now);
        break;
    default: /* CN_OTA_OP_REBOOT */
        if (o->state != CN_OTA_ST_READY) {
            resp(o, op, CN_OTA_ERR_BAD_STATE, e);
        } else {
            /* CONTRACT v3: never restart on command unless the window is open and the session interlocks pass (no restart
             * while driving); refused: READY stays, the image starts at the next reset / sleep entry */
            bool win = o->window_open && (int32_t)(now - o->window_end_ms) < 0;
            uint16_t il = cn_ota_interlock_commit(win, e);
            if (il != CN_OTA_OK) {
                resp(o, op, il, e);
            } else {
                o->reboot_due = true;
                o->reboot_at_ms = now + CN_OTA_REBOOT_DELAY_MS;
                resp(o, op, CN_OTA_OK, e);
            }
        }
        break;
    }
}

void cn_ota_on_data(cn_ota_t *o, const uint8_t *b, size_t n, const cn_ota_env_t *e, uint32_t now)
{
    if (o->window_open && (int32_t)(now - o->window_end_ms) >= 0) {
        cn_ota_close_window(o, CN_OTA_ERR_WINDOW_CLOSED);  /* expired between two ticks */
    }
    if (o->state != CN_OTA_ST_RECEIVING) {
        nak(o, CN_OTA_ERR_BAD_STATE, now);
        return;
    }
    uint16_t il = cn_ota_interlock_session(o->window_open, e);
    if (il != CN_OTA_OK) {
        if (il == CN_OTA_ERR_WINDOW_CLOSED) {
            o->window_open = false;
        }
        fail_event(o, il);
        return;
    }
    if (b == NULL || n < CN_OTA_CHUNK_PREFIX + 1u || n - CN_OTA_CHUNK_PREFIX > o->chunk_max) {   /* v3: MTU-bound */
        o->n_len++;
        nak(o, CN_OTA_ERR_CHUNK_LEN, now);
        return;
    }
    uint16_t seq = rd16(&b[0]);
    uint32_t off = rd32(&b[2]);
    uint32_t crc = rd32(&b[6]);
    const uint8_t *pl = &b[CN_OTA_CHUNK_PREFIX];
    uint32_t len = (uint32_t)(n - CN_OTA_CHUNK_PREFIX);
    if ((uint64_t)off + (uint64_t)len > (uint64_t)o->hdr.image_len) {
        fail_event(o, CN_OTA_ERR_CHUNK_OVERSIZE);
        return;
    }
    if (off < o->next_offset) {
        o->n_dup++;                                        /* duplicate (already in flash): dropped silently */
        return;
    }
    if (off > o->next_offset) {
        o->n_gap++;
        nak(o, CN_OTA_ERR_CHUNK_GAP, now);
        return;
    }
    if (seq != o->next_seq) {
        o->n_seq++;
        nak(o, CN_OTA_ERR_CHUNK_SEQ, now);
        return;
    }
    if (cn_ota_crc32(pl, len) != crc) {
        o->n_crc++;
        nak(o, CN_OTA_ERR_CHUNK_CRC, now);
        return;
    }
    if (o->cfg.flash.write == NULL || o->cfg.flash.write(o->cfg.flash.ctx, off, pl, len) != 0) {
        fail_event(o, CN_OTA_ERR_FLASH);
        return;
    }
    cn_sha256_update(&o->sha, pl, len);
    fw_scan(o, pl, len);
    uint32_t prev = o->next_offset;
    o->next_offset += len;
    o->next_seq = (uint16_t)(o->next_seq + 1u);
    o->last_activity_ms = now;
    o->nak_hold = false;
    if (prev / CN_OTA_ACK_BYTES != o->next_offset / CN_OTA_ACK_BYTES || o->next_offset == o->hdr.image_len) {
        ack(o);
    }
}

void cn_ota_tick(cn_ota_t *o, const cn_ota_env_t *e, uint32_t now)
{
    if (o->window_open && (int32_t)(now - o->window_end_ms) >= 0) {
        cn_ota_close_window(o, CN_OTA_ERR_WINDOW_CLOSED);
    }
    if (o->window_open) {
        uint16_t r = cn_ota_window_close_reason(e);
        if (r != CN_OTA_OK) {
            cn_ota_close_window(o, r);                     /* bus active / car awake / V12 running: close at once */
        }
    }
    if (o->state == CN_OTA_ST_RECEIVING || o->state == CN_OTA_ST_PAUSED) {
        uint16_t il = cn_ota_interlock_session(o->window_open, e);
        if (il != CN_OTA_OK) {
            fail_event(o, il);
            return;
        }
        if (o->state == CN_OTA_ST_RECEIVING && (e == NULL || !e->link_secure)) {
            o->state = CN_OTA_ST_PAUSED;                   /* link lost: resumable until the idle timeout */
        }
        if ((uint32_t)(now - o->last_activity_ms) >= CN_OTA_IDLE_MS) {
            fail_event(o, CN_OTA_ERR_TIMEOUT_IDLE);
            return;
        }
        if ((uint32_t)(now - o->session_start_ms) >= CN_OTA_SESSION_MAX_MS) {
            fail_event(o, CN_OTA_ERR_TIMEOUT_TOTAL);
            return;
        }
    }
}

void cn_ota_info(const cn_ota_t *o, const cn_ota_env_t *e, uint32_t now, uint8_t out[CN_OTA_INFO_LEN])
{
    memset(out, 0, CN_OTA_INFO_LEN);
    out[0] = 1;
    out[1] = info_flags(o, e);
    out[2] = (uint8_t)o->state;
    wr16(&out[4], o->last_err);
    uint32_t left = 0;
    if (o->window_open && (int32_t)(o->window_end_ms - now) > 0) {
        left = (o->window_end_ms - now + 999u) / 1000u;
    }
    wr16(&out[6], (uint16_t)(left > 0xFFFFu ? 0xFFFFu : left));
    wr32(&out[8], o->cfg.board_id);
    wr32(&out[12], o->cfg.running_version);
    wr32(&out[16], o->cfg.min_version);
    wr32(&out[20], o->next_offset);
    if (o->cfg.keys != NULL) {
        out[24] = o->cfg.keys[0].key_id;
        out[25] = o->cfg.keys[1].key_id;
    }
    wr16(&out[26], o->next_seq);                           /* CONTRACT v2: was reserved */
}

bool cn_ota_activated(const cn_ota_t *o)
{
    return o->state == CN_OTA_ST_READY;
}

bool cn_ota_reboot_due(cn_ota_t *o, const cn_ota_env_t *e, uint32_t now)
{
    if (o->reboot_due && (int32_t)(now - o->reboot_at_ms) >= 0) {
        o->reboot_due = false;
        bool win = o->window_open && (int32_t)(now - o->window_end_ms) < 0;
        uint16_t il = cn_ota_interlock_commit(win, e);   /* re-checked at the moment of the restart (CONTRACT v3) */
        if (il != CN_OTA_OK) {
            o->last_err = il;
            event(o, il);                                  /* cancelled: READY stays, next reset / sleep entry starts it */
            return false;
        }
        return true;
    }
    return false;
}
