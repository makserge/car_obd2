/* SPDX-License-Identifier: Apache-2.0
 * Signal catalogue (spec 2), value store and Vehicle Data frame builder (spec 1.5).
 * INV-12: a value is never reported fresher than it is.
 *   - the age starts at the bus receive time stored with the value, never at caching or sending time
 *   - the age put on the wire is rounded UP (ceil), so it is never smaller than the true age
 *   - a value whose reported age > max(3 x its interval, 12 s) is STALE, a value from the future is STALE/unknown age
 *   - a snapshot taken while the car is asleep reports every valid value STALE
 *   - an older sample can never overwrite a newer one */
#include <string.h>

#include "cn_codec.h"

#define MS(x) ((uint32_t)(x))
#define S(x) ((uint32_t)(x) * 1000u)

/* id, name, len, type, flags, raw_per_unit, min, max, interval (slowest real read cadence, 2026-12-08), interval_charging (0 = not used) */
const cn_sigdef_t cn_sig_catalogue[] = {
    { 0x01, "SOC_DISPLAY",      2, CN_TY_U16, 0, 10, 0, 1010, S(10), 0 },
    { 0x02, "SOC_BMS",          2, CN_TY_U16, 0, 10, 0, 1000, S(10), 0 },
    { 0x03, "HV_VOLTAGE",       2, CN_TY_U16, 0, 10, 2500, 5000, S(5), 0 },   /* 250..500 V: a pack at 95 % SOC is 451.75 V, max charge 459 V (2026-12-09) */
    { 0x04, "HV_CURRENT",       2, CN_TY_S16, 0, 10, -8000, 8000, S(5), 0 },
    { 0x05, "HV_POWER",         2, CN_TY_S16, 0, 100, -32766, 32766, S(5), 0 },
    { 0x06, "HV_TEMP_MIN",      2, CN_TY_S16, 0, 10, -400, 800, S(60), 0 },
    { 0x07, "HV_TEMP_MAX",      2, CN_TY_S16, 0, 10, -400, 800, S(60), 0 },
    { 0x08, "CELL_V_MIN",       2, CN_TY_U16, 0, 1, 2500, 4300, S(10), 0 },
    { 0x09, "CELL_V_MAX",       2, CN_TY_U16, 0, 1, 2500, 4300, S(10), 0 },
    { 0x0A, "CELL_V_DELTA",     2, CN_TY_U16, 0, 1, 0, 1800, S(10), 0 },
    { 0x0B, "CELL_T_MIN",       2, CN_TY_S16, 0, 10, -400, 800, S(30), 0 },
    { 0x0C, "CELL_T_MAX",       2, CN_TY_S16, 0, 10, -400, 800, S(30), 0 },
    { 0x0D, "V12_CAR",          2, CN_TY_U16, 0, 1000, 9000, 16000, S(30), 0 },
    { 0x0E, "V12_SOC_EST",      1, CN_TY_U8,  0, 1, 0, 100, S(30), 0 },
    { 0x0F, "V12_ADAPTER",      2, CN_TY_U16, 0, 1000, 0, 30000, S(1), 0 },
    { 0x10, "ODOMETER",         4, CN_TY_U32, CN_SIGF_MONOTONIC, 10, 0, 4294967294LL, S(60), 0 },
    { 0x11, "SPEED",            2, CN_TY_U16, 0, 100, 0, 20000, S(10), 0 },
    { 0x12, "OUTSIDE_TEMP",     2, CN_TY_S16, 0, 10, -400, 600, S(60), 0 },
    { 0x13, "CHARGE_STATE",     1, CN_TY_U8,  0, 1, 0, 5, S(5), 0 },
    { 0x14, "CHARGE_POWER",     2, CN_TY_S16, 0, 100, 0, 20000, S(5), 0 },
    { 0x15, "RANGE_REMAINING",  2, CN_TY_U16, 0, 1, 0, 600, S(30), 0 },
    { 0x16, "ENERGY_IN_TOTAL",  4, CN_TY_U32, CN_SIGF_MONOTONIC, 1, 0, 4294967294LL, S(60), 0 },
    { 0x17, "ENERGY_OUT_TOTAL", 4, CN_TY_U32, CN_SIGF_MONOTONIC, 1, 0, 4294967294LL, S(60), 0 },
    { 0x18, "DRIVE_STATE",      1, CN_TY_U8,  0, 1, 0, 2, S(1), 0 },
    { 0x19, "CELL_COUNT",       1, CN_TY_U8,  CN_SIGF_ONCE, 1, 1, 128, 0, 0 },
    /* 2026-12-08 (change spec B.1): BMS / OBC / gateway values decoded from the Car Scanner captures. Stale after max(3 x interval, 12 s). */
    { 0x1A, "ENERGY_NOW",       2, CN_TY_U16, 0, 100, 0, 9000, S(10), 0 },           /* kWh, 710 DID 2AB8 */
    { 0x1B, "CHG_LIMIT_A",      2, CN_TY_U16, 0, 10, 0, 3000, S(10), 0 },            /* A, BMS DID 1E1B: the BMS DC charge-current limit of the pack (state dependent: 12..180 A seen on the car), 0..300 A is sane (10m; was 600 A) */
    { 0x1C, "V12_CURRENT",      2, CN_TY_S16, 0, 100, -30000, 30000, S(30), 0 },     /* A, 710 DID 2AF7 (s32 mA scaled to 0.01 A) */
    { 0x1D, "CELL_SOC_MAX",     2, CN_TY_U16, 0, 100, 0, 11000, S(600), 0 },         /* %, BMS DID 1E2C, slow row */
    { 0x1E, "CELL_SOC_MIN",     2, CN_TY_U16, 0, 100, 0, 11000, S(600), 0 },         /* %, BMS DID 1E2D, slow row */
    { 0x1F, "ENERGY_MAX",       2, CN_TY_U16, 0, 100, 2000, 9000, S(600), 0 },       /* kWh, 710 DID 2AB2, slow row */
    { 0x20, "V12_TEMP",         2, CN_TY_S16, 0, 10, -400, 850, S(30), 0 },          /* degC, 710 DID 2AF7 byte 8 */
    { 0x21, "CELL_V_MIN_NO",    1, CN_TY_U8,  0, 1, 1, 108, S(10), 0 },              /* number of the lowest cell, BMS DID 1E34 */
    { 0x22, "CELL_V_MAX_NO",    1, CN_TY_U8,  0, 1, 1, 108, S(10), 0 },              /* number of the highest cell, BMS DID 1E33 */
    { 0x23, "SOCKET_TEMP",      2, CN_TY_S16, 0, 10, -400, 1500, S(30), 0 },         /* degC, OBC DID 1DDA */
    { 0x24, "CABLE_PROX",       2, CN_TY_U16, 0, 1, 0, 6000, S(30), 0 },             /* mV, OBC DID 1525 */
    { 0x25, "OBC_DC_CURRENT",   2, CN_TY_U16, 0, 10, 0, 1000, S(30), 0 },            /* A, OBC DID 103D */
    { 0x26, "OBC_OUT_VOLTAGE",  2, CN_TY_U16, 0, 10, 0, 5000, S(30), 0 },            /* V, OBC DID 1DA7 */
};
const size_t cn_sig_catalogue_n = sizeof cn_sig_catalogue / sizeof cn_sig_catalogue[0];

const cn_sigdef_t *cn_sig_find(uint8_t id)
{
    if (id == 0u || id > CN_SIG_ID_MAX) {
        return NULL;
    }
    const cn_sigdef_t *d = &cn_sig_catalogue[id - 1u];       /* ids are 1..CN_SIG_ID_MAX in order, checked by the tests */
    return d->id == id ? d : NULL;
}

const cn_sigdef_t *cn_sig_find_by_name(const char *name)
{
    if (name == NULL) {
        return NULL;
    }
    for (size_t i = 0; i < cn_sig_catalogue_n; i++) {
        if (strcmp(cn_sig_catalogue[i].name, name) == 0) {
            return &cn_sig_catalogue[i];
        }
    }
    return NULL;
}

uint32_t cn_sig_na_raw(uint8_t type)
{
    switch (type) {
    case CN_TY_U8: return 0xFFu;
    case CN_TY_U16: return 0xFFFFu;
    case CN_TY_S16: return 0x7FFFu;
    default: return 0xFFFFFFFFu;
    }
}

int64_t cn_sig_from_milli(const cn_sigdef_t *d, int32_t milli)
{
    int64_t v = (int64_t)milli * (int64_t)d->raw_per_unit;
    return (v >= 0) ? (v + 500) / 1000 : -((-v + 500) / 1000);
}

/* ---------------- store ---------------- */

void cn_sigstore_init(cn_sigstore_t *s)
{
    memset(s, 0, sizeof *s);
}

static void put_raw(const cn_sigdef_t *d, uint8_t out[4], uint32_t v)
{
    memset(out, 0, 4);
    switch (d->len) {
    case 1: out[0] = (uint8_t)v; break;
    case 2: cn_put_u16(out, (uint16_t)v); break;
    default: cn_put_u32(out, v); break;
    }
}

static bool representable(uint8_t type, int64_t raw)
{
    switch (type) {
    case CN_TY_U8: return raw >= 0 && raw <= 0xFF;
    case CN_TY_U16: return raw >= 0 && raw <= 0xFFFF;
    case CN_TY_S16: return raw >= -32768 && raw <= 32767;
    default: return raw >= 0 && raw <= 0xFFFFFFFFLL;
    }
}

static int check_order(const cn_sigentry_t *e, uint32_t rx_ms)
{
    if (e->seen && (int32_t)(rx_ms - e->rx_ms) < 0) {
        return CN_CODEC_ERR_ORDER;
    }
    return CN_CODEC_OK;
}

static void commit(cn_sigentry_t *e, const cn_sigdef_t *d, uint8_t state, uint8_t source, uint32_t rx_ms, uint32_t rawbits)
{
    e->seen = true;
    e->state = state;
    e->source = (uint8_t)(source & 3u);
    e->rx_ms = rx_ms;
    put_raw(d, e->val, rawbits);
}

int cn_sigstore_update(cn_sigstore_t *s, uint8_t id, int64_t raw, uint8_t source, uint32_t rx_ms)
{
    const cn_sigdef_t *d = cn_sig_find(id);
    if (s == NULL || d == NULL) {
        return CN_CODEC_ERR_ID;
    }
    cn_sigentry_t *e = &s->e[id];
    int o = check_order(e, rx_ms);
    if (o != CN_CODEC_OK) {
        return o;
    }
    uint32_t na = cn_sig_na_raw(d->type);
    if (!representable(d->type, raw)) {
        commit(e, d, CN_Q_INVALID, source, rx_ms, na);       /* cannot even carry the number */
        return CN_CODEC_OK;
    }
    uint32_t bits = (uint32_t)(int32_t)0;
    if (d->type == CN_TY_S16) {
        bits = (uint32_t)(uint16_t)(int16_t)raw;
    } else {
        bits = (uint32_t)raw;
    }
    if (bits == na) {
        commit(e, d, CN_Q_NA, source, rx_ms, na);
        return CN_CODEC_OK;
    }
    uint8_t state = CN_Q_VALID;
    if (raw < d->min_raw || raw > d->max_raw) {
        state = CN_Q_INVALID;
    } else if ((d->flags & CN_SIGF_MONOTONIC) != 0u) {
        if (e->have_mono && raw < e->mono_max) {
            state = CN_Q_INVALID;                              /* counter went backwards */
        } else {
            e->have_mono = true;
            e->mono_max = raw;
        }
    }
    commit(e, d, state, source, rx_ms, bits);
    return CN_CODEC_OK;
}

/* 2026-12-10l: like cn_sigstore_update, but a value that would be judged INVALID (out of range, counter backwards, not representable) is
 * NOT stored: the previous entry stays untouched (it ages to STALE by itself) or, when there is none, the signal stays "no data".
 * Returns CN_CODEC_OK, or what cn_sigstore_update returned; *kept (optional) says the reading was rejected. */
int cn_sigstore_update_keep(cn_sigstore_t *s, uint8_t id, int64_t raw, uint8_t source, uint32_t rx_ms, bool *kept)
{
    if (kept != NULL) {
        *kept = false;
    }
    if (s == NULL || cn_sig_find(id) == NULL) {
        return CN_CODEC_ERR_ID;
    }
    cn_sigentry_t prev = s->e[id];
    int r = cn_sigstore_update(s, id, raw, source, rx_ms);
    if (r == CN_CODEC_OK && s->e[id].state == CN_Q_INVALID) {
        s->e[id] = prev;
        if (kept != NULL) {
            *kept = true;
        }
    }
    return r;
}

int cn_sigstore_set_na(cn_sigstore_t *s, uint8_t id, uint8_t source, uint32_t rx_ms)
{
    const cn_sigdef_t *d = cn_sig_find(id);
    if (s == NULL || d == NULL) {
        return CN_CODEC_ERR_ID;
    }
    cn_sigentry_t *e = &s->e[id];
    int o = check_order(e, rx_ms);
    if (o != CN_CODEC_OK) {
        return o;
    }
    commit(e, d, CN_Q_NA, source, rx_ms, cn_sig_na_raw(d->type));
    return CN_CODEC_OK;
}

int cn_sigstore_mark_invalid(cn_sigstore_t *s, uint8_t id, uint32_t rx_ms)
{
    const cn_sigdef_t *d = cn_sig_find(id);
    if (s == NULL || d == NULL) {
        return CN_CODEC_ERR_ID;
    }
    cn_sigentry_t *e = &s->e[id];
    if (!e->seen) {
        return CN_CODEC_ERR_ARG;
    }
    int o = check_order(e, rx_ms);
    if (o != CN_CODEC_OK) {
        return o;
    }
    e->state = CN_Q_INVALID;           /* keeps val and the original rx time (age does not restart) */
    return CN_CODEC_OK;
}

/* ---------------- age and effective state ---------------- */

uint16_t cn_age_100ms(bool seen, uint32_t now_ms, uint32_t rx_ms)
{
    if (!seen) {
        return CN_AGE_UNKNOWN;
    }
    int32_t d = (int32_t)(now_ms - rx_ms);
    if (d < 0) {
        return CN_AGE_UNKNOWN;           /* the value claims to be from the future: say "unknown", not "fresh" */
    }
    uint32_t units = ((uint32_t)d + 99u) / 100u;     /* round up: never fresher than reality */
    return units >= 0xFFFFu ? (uint16_t)CN_AGE_UNKNOWN : (uint16_t)units;
}

uint8_t cn_effective_state(const cn_sigdef_t *d, const cn_sigentry_t *e, uint16_t age, uint8_t profile, bool force_stale)
{
    if (!e->seen) {
        return CN_Q_NA;
    }
    if (e->state != CN_Q_VALID) {
        return e->state;                 /* INVALID / NOT_AVAILABLE stay as judged on receipt */
    }
    if (force_stale || age == CN_AGE_UNKNOWN) {
        return CN_Q_STALE;
    }
    (void)profile;
    uint32_t limit = cn_sig_stale_after_ms(d);
    if (limit != 0u) {
        uint64_t age_ms = (uint64_t)age * 100u;
        if (age_ms > (uint64_t)limit) {
            return CN_Q_STALE;
        }
    }
    return CN_Q_VALID;
}

uint32_t cn_sig_stale_after_ms(const cn_sigdef_t *d)
{
    if (d == NULL || (d->flags & CN_SIGF_ONCE) != 0u || d->interval_ms == 0u) {
        return 0u;
    }
    uint32_t v = CN_STALE_FACTOR * d->interval_ms;
    return v < CN_STALE_MIN_MS ? CN_STALE_MIN_MS : v;
}

/* ---------------- Vehicle Data builder ---------------- */

void cn_vdata_begin(cn_vdata_iter_t *it, const cn_sigstore_t *st, uint32_t now_ms, uint8_t profile,
                    bool snapshot, bool force_stale, bool mock, uint16_t *seq)
{
    memset(it, 0, sizeof *it);
    it->st = st;
    it->now_ms = now_ms;
    it->profile = profile > 3u ? 0u : profile;
    it->snapshot = snapshot;
    it->force_stale = force_stale;
    it->mock = mock;
    it->seq = seq;
    it->next_id = 1;
}

/* a signal that is not in the current profile is not sent (absence is not zero) */
static bool selected(const cn_vdata_iter_t *it, uint8_t id)
{
    if (it->snapshot) {
        return true;
    }
    if (it->profile == 0u) {                     /* OFF: passive data only, only what was really received */
        const cn_sigentry_t *e = &it->st->e[id];
        return e->seen && e->source == CN_SRC_PASSIVE;
    }
    return true;
}

static uint8_t next_selected(const cn_vdata_iter_t *it, uint8_t from)
{
    for (uint8_t id = from; id <= CN_SIG_ID_MAX; id++) {
        if (selected(it, id)) {
            return id;
        }
    }
    return 0;
}

int cn_vdata_next(cn_vdata_iter_t *it, uint8_t *out, size_t cap, bool *more)
{
    if (it == NULL || it->st == NULL || out == NULL || it->seq == NULL || more == NULL) {
        return CN_CODEC_ERR_ARG;
    }
    *more = false;
    uint8_t id = next_selected(it, it->next_id);
    if (id == 0u) {
        return 0;
    }
    if (cap < CN_VDATA_MIN_CAP) {
        return CN_CODEC_ERR_SPACE;
    }
    size_t pos = CN_VDATA_HDR_LEN;
    uint8_t flags = 0;
    if (it->snapshot) {
        flags |= CN_VF_SNAPSHOT;
    }
    if (it->mock) {
        flags |= CN_VF_MOCK;
    }
    while (id != 0u) {
        const cn_sigdef_t *d = cn_sig_find(id);
        const cn_sigentry_t *e = &it->st->e[id];
        size_t need = CN_VDATA_REC_HDR + d->len;
        if (pos + need > cap) {
            break;
        }
        uint16_t age = cn_age_100ms(e->seen, it->now_ms, e->rx_ms);
        uint8_t state = cn_effective_state(d, e, age, it->profile, it->force_stale);
        uint8_t src = it->mock ? (uint8_t)CN_SRC_MOCK : e->source;
        if (src == CN_SRC_MOCK) {
            flags |= CN_VF_MOCK;
        }
        uint8_t val[4];
        if (e->seen) {
            memcpy(val, e->val, 4);
        } else {
            put_raw(d, val, cn_sig_na_raw(d->type));
        }
        out[pos + 0] = id;
        out[pos + 1] = d->len;
        out[pos + 2] = cn_quality(state, src);
        cn_put_u16(&out[pos + 3], age);
        memcpy(&out[pos + 5], val, d->len);
        pos += need;
        id = next_selected(it, (uint8_t)(id + 1u));
        if (id == 0u) {
            it->next_id = (uint8_t)(CN_SIG_ID_MAX + 1u);
        } else {
            it->next_id = id;
        }
    }
    if (pos == CN_VDATA_HDR_LEN) {
        return CN_CODEC_ERR_SPACE;       /* cannot happen with cap >= MIN_CAP */
    }
    *more = (id != 0u);
    if (*more) {
        flags |= CN_VF_MORE;
    }
    out[0] = (uint8_t)CN_PROTO_MAJOR;
    out[1] = flags;
    cn_put_u16(&out[2], *it->seq);
    cn_put_u32(&out[4], it->now_ms);
    *it->seq = (uint16_t)(*it->seq + 1u);
    return (int)pos;
}
