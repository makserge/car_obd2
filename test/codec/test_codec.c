/* SPDX-License-Identifier: Apache-2.0
 * Host tests of components/cn_codec: golden vectors from the spec, INV-12 (value never fresher than it
 * is), INV-11 (Control can only yield safe requests), property tests with random inputs.
 * Built by `make test-codec` / scripts/test_codec.sh with ONLY cn_codec + cn_test.c: no safety_core, no
 * mock_can, no HAL. That the binary links proves the codec has no path to can_tx. */
#include <string.h>

#include "cn_codec.h"
#include "cn_test.h"

/* ---------- deterministic PRNG (xorshift32) ---------- */
static uint32_t g_rng = 0x1234ABCDu;
static void seed(uint32_t s) { g_rng = s != 0u ? s : 1u; }
static uint32_t rnd(void)
{
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return x;
}
static uint32_t rnd_n(uint32_t n) { return n == 0u ? 0u : rnd() % n; }

#define PROP_ITERS 4000

/* ---------- little endian ---------- */
static void le_helpers(void)
{
    uint8_t b[4];
    cn_put_u16(b, 0x1234u);
    CN_ASSERT_EQ(b[0], 0x34);
    CN_ASSERT_EQ(b[1], 0x12);
    CN_ASSERT_EQ(cn_get_u16(b), 0x1234);
    cn_put_u32(b, 0xA1B2C3D4u);
    CN_ASSERT_EQ(b[0], 0xD4);
    CN_ASSERT_EQ(b[3], 0xA1);
    CN_ASSERT(cn_get_u32(b) == 0xA1B2C3D4u);
}

/* ---------- Device Info ---------- */
static void devinfo_golden(void)
{
    cn_devinfo_t d;
    memset(&d, 0, sizeof d);
    d.min_app_proto_minor = 0;
    d.fw_major = 0; d.fw_minor = 3; d.fw_patch = 7;
    d.fw_build = 0x0102;
    const uint8_t id[6] = { 0xA0, 0xB1, 0xC2, 0xD3, 0xE4, 0xF5 };
    memcpy(d.hw_id, id, 6);
    d.hw_rev = 2;
    d.mock = true;
    d.capabilities = 0xFFFFFFFFu;
    uint8_t o[CN_DEVINFO_LEN];
    CN_ASSERT_EQ(cn_devinfo_encode(&d, o), 20);
    static const uint8_t exp[20] = { 1, 1, 0, 0, 3, 7, 0x02, 0x01, 0xA0, 0xB1, 0xC2, 0xD3, 0xE4, 0xF5, 2, 1, 0xFF, 0, 0, 0 };
    CN_ASSERT(memcmp(o, exp, 20) == 0);     /* protocol minor 1 (2026-12-09d); capability bits 0..7 are all defined now (0x80 = WEB_SWITCH), the upper 24 bits are sent as 0 */
    d.mock = false;
    d.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_V12;
    (void)cn_devinfo_encode(&d, o);
    CN_ASSERT_EQ(o[15], 0);
    CN_ASSERT_EQ(o[16], 0x09);
    CN_ASSERT_EQ(cn_devinfo_encode(NULL, o), CN_CODEC_ERR_ARG);
}

/* ---------- Status ---------- */
static void status_golden(void)
{
    cn_wire_status_t s;
    memset(&s, 0, sizeof s);
    s.adapter_state = 3; s.can_link = 3; s.car_state = 3; s.flags = 0x21;
    s.v12_mv = 14200; s.uptime_s = 0x01020304u; s.last_error = 0x0040; s.poll_profile = 2; s.qualify_s = 255;
    uint8_t o[CN_STATUS_LEN];
    bool cl = true;
    CN_ASSERT_EQ(cn_status_encode(&s, o, &cl), 16);
    CN_ASSERT(!cl);
    static const uint8_t exp[16] = { 3, 3, 3, 0x21, 0x78, 0x37, 0x04, 0x03, 0x02, 0x01, 0x40, 0x00, 2, 255, 0, 0 };
    CN_ASSERT(memcmp(o, exp, 16) == 0);
}

static void status_clamp(void)
{
    cn_wire_status_t s;
    memset(&s, 0, sizeof s);
    s.adapter_state = 9; s.can_link = 200; s.car_state = 7; s.flags = 0xFF; s.poll_profile = 4; s.v12_mv = CN_V12_NA;
    uint8_t o[CN_STATUS_LEN];
    bool cl = false;
    (void)cn_status_encode(&s, o, &cl);
    CN_ASSERT(cl);
    CN_ASSERT_EQ(o[0], 6);          /* unknown adapter state -> FAULT */
    CN_ASSERT_EQ(o[1], 0);
    CN_ASSERT_EQ(o[2], 0);
    CN_ASSERT_EQ(o[3], 0xFF);              /* flags: all 8 bits are defined since 2026-12-09d (0x40 WEB_OFF, 0x80 WEB_AP_UP) */
    CN_ASSERT_EQ(o[12], 0);
    CN_ASSERT_EQ(cn_get_u16(&o[4]), 0xFFFF);     /* ADC failure stays "not available" */
    CN_ASSERT_EQ(cn_status_encode(&s, NULL, NULL), CN_CODEC_ERR_ARG);
}

static void status_property(void)
{
    seed(77);
    for (int i = 0; i < PROP_ITERS; i++) {
        cn_wire_status_t s;
        s.adapter_state = (uint8_t)rnd(); s.can_link = (uint8_t)rnd(); s.car_state = (uint8_t)rnd();
        s.flags = (uint8_t)rnd(); s.v12_mv = (uint16_t)rnd(); s.uptime_s = rnd(); s.last_error = (uint16_t)rnd();
        s.poll_profile = (uint8_t)rnd(); s.qualify_s = (uint8_t)rnd(); s.lock_gate = (uint8_t)rnd();
        uint8_t o[CN_STATUS_LEN];
        memset(o, 0xEE, sizeof o);
        bool cl;
        CN_ASSERT_EQ(cn_status_encode(&s, o, &cl), 16);
        CN_ASSERT(o[0] <= 6 && o[1] <= 6 && o[2] <= 6 && o[12] <= 3);
        CN_ASSERT_EQ(o[3], s.flags);                    /* all 8 flag bits are defined since 2026-12-09d */
        CN_ASSERT_EQ(o[14], s.lock_gate > 3u ? 3u : s.lock_gate);      /* 10r: byte 14 = lock gate reason (0 open .. 3 no reading); byte 15 stays reserved 0 */
        CN_ASSERT_EQ(o[15], 0);
        CN_ASSERT_EQ(cn_get_u16(&o[4]), s.v12_mv);
        CN_ASSERT(cn_get_u32(&o[6]) == s.uptime_s);
        CN_ASSERT_EQ(cn_get_u16(&o[10]), s.last_error);
        CN_ASSERT_EQ(o[13], s.qualify_s);
        bool ok_in = s.adapter_state <= 6 && s.can_link <= 6 && s.car_state <= 6 && s.poll_profile <= 3;
        CN_ASSERT(cl == !ok_in);
    }
}

/* ---------- catalogue integrity ---------- */
static void catalogue_integrity(void)
{
    CN_ASSERT_EQ(cn_sig_catalogue_n, CN_SIG_ID_MAX);
    for (size_t i = 0; i < cn_sig_catalogue_n; i++) {
        const cn_sigdef_t *d = &cn_sig_catalogue[i];
        CN_ASSERT_EQ(d->id, i + 1u);
        CN_ASSERT(cn_sig_find(d->id) == d);
        CN_ASSERT(cn_sig_find_by_name(d->name) == d);
        uint8_t want = d->type == CN_TY_U8 ? 1u : (d->type == CN_TY_U32 ? 4u : 2u);
        CN_ASSERT_EQ(d->len, want);
        CN_ASSERT(d->min_raw <= d->max_raw);
        /* the "not available" sentinel must be outside the valid range of its own type */
        CN_ASSERT(!(d->type == CN_TY_U8 && d->max_raw >= 0xFF && d->id != 0x13u));
        CN_ASSERT(!(d->type == CN_TY_U16 && d->max_raw >= 0xFFFF));
        CN_ASSERT(!(d->type == CN_TY_S16 && d->max_raw >= 0x7FFF));
        CN_ASSERT(!(d->type == CN_TY_U32 && d->max_raw >= 0xFFFFFFFFLL));
        CN_ASSERT(d->raw_per_unit >= 1u);
        CN_ASSERT((d->flags & CN_SIGF_ONCE) != 0u || d->interval_ms != 0u);
        for (size_t j = i + 1u; j < cn_sig_catalogue_n; j++) {
            CN_ASSERT(strcmp(d->name, cn_sig_catalogue[j].name) != 0);
        }
    }
    CN_ASSERT(cn_sig_find(0) == NULL);
    CN_ASSERT(cn_sig_find(CN_SIG_ID_MAX + 1u) == NULL);          /* 0x27..0x2B are reserved names, not built */
    CN_ASSERT(cn_sig_find(0x27) == NULL);
    for (unsigned id = 0xF0; id <= 0xFF; id++) {
        CN_ASSERT(cn_sig_find((uint8_t)id) == NULL);
    }
    CN_ASSERT(cn_sig_find_by_name("NOPE") == NULL);
    CN_ASSERT(cn_sig_find_by_name(NULL) == NULL);
    /* spec scale spot checks: SOC 81.4 % -> 814, speed 50 km/h -> 5000, V12 14.2 V -> 14200 */
    CN_ASSERT(cn_sig_from_milli(cn_sig_find(0x01), 81400) == 814);
    CN_ASSERT(cn_sig_from_milli(cn_sig_find(0x11), 50000) == 5000);
    CN_ASSERT(cn_sig_from_milli(cn_sig_find(0x0F), 14200) == 14200);
    CN_ASSERT(cn_sig_from_milli(cn_sig_find(0x04), -12340) == -123);
}

/* ---------- test decoder (independent of the builder, written from the spec) ---------- */
typedef struct {
    uint8_t id, len, quality;
    uint16_t age;
    uint8_t val[4];
} drec_t;
typedef struct {
    uint8_t major, flags;
    uint16_t seq;
    uint32_t t_ms;
    uint8_t n;
    drec_t rec[CN_SIG_ID_MAX + 1u];
    bool ok;
} dframe_t;

static void decode(const uint8_t *f, size_t n, dframe_t *o)
{
    memset(o, 0, sizeof *o);
    if (n < CN_VDATA_HDR_LEN) {
        return;
    }
    o->major = f[0]; o->flags = f[1]; o->seq = cn_get_u16(&f[2]); o->t_ms = cn_get_u32(&f[4]);
    size_t p = CN_VDATA_HDR_LEN;
    while (p < n) {
        if (n - p < CN_VDATA_REC_HDR) {
            return;
        }
        drec_t *r = &o->rec[o->n];
        r->id = f[p]; r->len = f[p + 1]; r->quality = f[p + 2]; r->age = cn_get_u16(&f[p + 3]);
        if (r->len > 4u || p + CN_VDATA_REC_HDR + r->len > n) {
            return;
        }
        memcpy(r->val, &f[p + CN_VDATA_REC_HDR], r->len);
        p += CN_VDATA_REC_HDR + r->len;
        o->n++;
    }
    o->ok = true;
}

/* ---------- golden vector from spec 1.5 ---------- */
static void vdata_golden_spec_example(void)
{
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    /* SOC display 81.4 %, valid, UDS, received 0.3 s ago */
    CN_ASSERT_EQ(cn_sigstore_update(&st, 0x01, 814, CN_SRC_UDS, 10000), 0);
    uint16_t seq = 0x0102;
    cn_vdata_iter_t it;
    cn_vdata_begin(&it, &st, 10300, 1, false, false, false, &seq);
    uint8_t buf[244];
    bool more = true;
    int n = cn_vdata_next(&it, buf, sizeof buf, &more);
    CN_ASSERT(n > 0);
    CN_ASSERT(more);                                  /* 2026-12-08: 38 ids = 274 bytes, so the 244 byte frame is followed by a second one */
    CN_ASSERT_EQ(buf[0], 1);
    CN_ASSERT_EQ(buf[1], CN_VF_MORE);
    CN_ASSERT_EQ(cn_get_u16(&buf[2]), 0x0102);
    CN_ASSERT(cn_get_u32(&buf[4]) == 10300u);
    static const uint8_t rec[7] = { 0x01, 0x02, 0x04, 0x03, 0x00, 0x2E, 0x03 };
    CN_ASSERT(memcmp(&buf[8], rec, 7) == 0);
    CN_ASSERT_EQ(seq, 0x0103);
    n = cn_vdata_next(&it, buf, sizeof buf, &more);   /* the rest of the catalogue */
    CN_ASSERT(n > 0 && !more);
    CN_ASSERT_EQ(buf[1], 0);
    CN_ASSERT_EQ(seq, 0x0104);
    /* mock: source forced to 3, frame flag b2 */
    seq = 0;
    cn_vdata_begin(&it, &st, 10300, 1, false, false, true, &seq);
    n = cn_vdata_next(&it, buf, sizeof buf, &more);
    CN_ASSERT(n > 0);
    CN_ASSERT_EQ(buf[1] & CN_VF_MOCK, CN_VF_MOCK);
    CN_ASSERT_EQ(buf[8 + 2], 0x0C);
}

/* ---------- INV-12 ---------- */
static uint8_t state_of(const dframe_t *f, uint8_t id, uint16_t *age)
{
    for (uint8_t i = 0; i < f->n; i++) {
        if (f->rec[i].id == id) {
            if (age != NULL) {
                *age = f->rec[i].age;
            }
            return (uint8_t)(f->rec[i].quality & 3u);
        }
    }
    return 0xFF;
}

static void build_one(const cn_sigstore_t *st, uint32_t now, uint8_t profile, bool snap, bool stale, dframe_t *out)
{
    /* 2026-12-08: with 38 ids the catalogue needs two 244 byte frames; the records of every frame are merged into one view (flags of the first) */
    uint16_t seq = 0;
    cn_vdata_iter_t it;
    cn_vdata_begin(&it, st, now, profile, snap, stale, false, &seq);
    memset(out, 0, sizeof *out);
    bool more = true;
    int frames = 0;
    while (more) {
        uint8_t buf[244];
        int n = cn_vdata_next(&it, buf, sizeof buf, &more);
        CN_ASSERT(n > 0 || frames > 0);
        if (n <= 0) {
            break;
        }
        dframe_t one;
        decode(buf, (size_t)n, &one);
        CN_ASSERT(one.ok);
        if (frames == 0) {
            out->major = one.major; out->flags = one.flags; out->seq = one.seq; out->t_ms = one.t_ms;
        }
        for (uint8_t k = 0; k < one.n; k++) {
            CN_ASSERT(out->n <= CN_SIG_ID_MAX);
            out->rec[out->n++] = one.rec[k];
        }
        frames++;
        CN_ASSERT(frames <= 4);
    }
    out->ok = true;
}

static void inv12_age_from_bus_receive_time(void)
{
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    (void)cn_sigstore_update(&st, 0x03, 3800, CN_SRC_UDS, 5000);       /* HV voltage, interval 5 s */
    dframe_t f;
    uint16_t age;
    build_one(&st, 5000, 2, false, false, &f);
    CN_ASSERT_EQ(state_of(&f, 0x03, &age), CN_Q_VALID);
    CN_ASSERT_EQ(age, 0);
    /* NOTHING is re-stamped by building a frame: later frames show a larger age for the same sample */
    build_one(&st, 5001, 2, false, false, &f);
    (void)state_of(&f, 0x03, &age);
    CN_ASSERT_EQ(age, 1);                      /* 1 ms old -> rounds UP to 100 ms, never "0 = fresh" */
    build_one(&st, 5100, 2, false, false, &f);
    (void)state_of(&f, 0x03, &age);
    CN_ASSERT_EQ(age, 1);
    build_one(&st, 5101, 2, false, false, &f);
    (void)state_of(&f, 0x03, &age);
    CN_ASSERT_EQ(age, 2);
    /* stale boundary: HV_VOLTAGE interval 5 s, max(3 x 5 s, 12 s) = 15.0 s. age 150 (units) is still VALID, 151 is STALE */
    build_one(&st, 5000 + 15000, 2, false, false, &f);
    CN_ASSERT_EQ(state_of(&f, 0x03, &age), CN_Q_VALID);
    CN_ASSERT_EQ(age, 150);
    build_one(&st, 5000 + 15001, 2, false, false, &f);
    CN_ASSERT_EQ(state_of(&f, 0x03, &age), CN_Q_STALE);
    CN_ASSERT_EQ(age, 151);
    /* the limit is the same in the CHARGING profile (no separate charging interval any more) */
    build_one(&st, 5000 + 15000, 3, false, false, &f);
    CN_ASSERT_EQ(state_of(&f, 0x03, &age), CN_Q_VALID);
    build_one(&st, 5000 + 15001, 3, false, false, &f);
    CN_ASSERT_EQ(state_of(&f, 0x03, &age), CN_Q_STALE);
    /* the floor: V12_ADAPTER has a 1 s interval, 3 x = 3 s, but it is stale only after 12 s */
    CN_ASSERT_EQ(cn_sig_stale_after_ms(cn_sig_find(0x0F)), 12000u);
    CN_ASSERT_EQ(cn_sig_stale_after_ms(cn_sig_find(0x01)), 30000u);
    CN_ASSERT_EQ(cn_sig_stale_after_ms(cn_sig_find(0x06)), 180000u);
    CN_ASSERT_EQ(cn_sig_stale_after_ms(cn_sig_find(0x19)), 0u);
}

static void inv12_snapshot_while_asleep_is_stale(void)
{
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    (void)cn_sigstore_update(&st, 0x01, 640, CN_SRC_UDS, 1000);
    (void)cn_sigstore_update(&st, 0x0E, 80, CN_SRC_UDS, 1000);
    (void)cn_sigstore_update(&st, 0x01 + 0x0F, 12450, CN_SRC_PASSIVE, 1000);       /* V12_ADAPTER, measured just now */
    (void)cn_sigstore_update(&st, 0x04, 9999, CN_SRC_UDS, 1000);                   /* out of range -> INVALID */
    dframe_t f;
    uint16_t age;
    /* even 0 ms old: asleep means STALE */
    build_one(&st, 1000, 1, true, true, &f);
    CN_ASSERT((f.flags & CN_VF_SNAPSHOT) != 0u);
    CN_ASSERT_EQ(state_of(&f, 0x01, &age), CN_Q_STALE);
    CN_ASSERT_EQ(state_of(&f, 0x0E, NULL), CN_Q_STALE);
    CN_ASSERT_EQ(state_of(&f, 0x10, NULL), CN_Q_STALE);
    CN_ASSERT_EQ(state_of(&f, 0x04, NULL), CN_Q_INVALID);      /* INVALID is not upgraded or downgraded */
    CN_ASSERT_EQ(state_of(&f, 0x02, &age), CN_Q_NA);           /* never received: not available, age unknown */
    CN_ASSERT_EQ(age, 0xFFFF);
    /* whole catalogue is present in a snapshot, even the ones never received */
    uint8_t seen = 0;
    for (uint8_t i = 0; i < f.n; i++) {
        seen++;
    }
    CN_ASSERT_EQ(seen, CN_SIG_ID_MAX);
    /* awake: the same sample is VALID again */
    build_one(&st, 1000, 1, true, false, &f);
    CN_ASSERT_EQ(state_of(&f, 0x01, NULL), CN_Q_VALID);
}

static void inv12_clock_and_order_edge_cases(void)
{
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    (void)cn_sigstore_update(&st, 0x11, 5000, CN_SRC_UDS, 100000);
    /* an older sample cannot replace a newer one (it would make the value look older, but also an
     * out-of-order timestamp must never be able to refresh) */
    CN_ASSERT_EQ(cn_sigstore_update(&st, 0x11, 1, CN_SRC_UDS, 99999), CN_CODEC_ERR_ORDER);
    CN_ASSERT_EQ(cn_get_u16(st.e[0x11].val), 5000);
    CN_ASSERT(st.e[0x11].rx_ms == 100000u);
    /* same timestamp is allowed (replacement) */
    CN_ASSERT_EQ(cn_sigstore_update(&st, 0x11, 5100, CN_SRC_UDS, 100000), 0);
    /* a sample "from the future" (clock went backwards): unknown age, STALE, never fresh */
    dframe_t f;
    uint16_t age;
    build_one(&st, 99000, 2, false, false, &f);
    CN_ASSERT_EQ(state_of(&f, 0x11, &age), CN_Q_STALE);
    CN_ASSERT_EQ(age, 0xFFFF);
    /* > 109 min saturates to 0xFFFF and is STALE */
    build_one(&st, 100000u + 6553500u + 100u, 2, false, false, &f);
    CN_ASSERT_EQ(state_of(&f, 0x11, &age), CN_Q_STALE);
    CN_ASSERT_EQ(age, 0xFFFF);
    /* uptime wraps after 49 days: differences still work */
    cn_sigstore_init(&st);
    (void)cn_sigstore_update(&st, 0x11, 5000, CN_SRC_UDS, 0xFFFFFF00u);
    build_one(&st, 0x00000064u, 2, false, false, &f);        /* 356 ms later */
    CN_ASSERT_EQ(state_of(&f, 0x11, &age), CN_Q_VALID);
    CN_ASSERT_EQ(age, 4);
    /* cn_age_100ms direct */
    CN_ASSERT_EQ(cn_age_100ms(false, 5, 5), 0xFFFF);
    CN_ASSERT_EQ(cn_age_100ms(true, 5, 5), 0);
    CN_ASSERT_EQ(cn_age_100ms(true, 105, 5), 1);
    CN_ASSERT_EQ(cn_age_100ms(true, 106, 5), 2);
    CN_ASSERT_EQ(cn_age_100ms(true, 5 + 6553400u, 5), 65534);
    CN_ASSERT_EQ(cn_age_100ms(true, 5 + 6553401u, 5), 0xFFFF);
}

static void inv12_cached_value_never_restamped(void)
{
    /* a poller that keeps re-delivering the SAME cached number with a fresh timestamp is a bug of the poller;
     * the codec's contract is: whatever rx time is stored is what the age counts from. Proof: update at t=0,
     * run a "send loop" of 1000 frames, the reported age grows monotonically with the frame time. */
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    (void)cn_sigstore_update(&st, 0x01, 500, CN_SRC_UDS, 0);
    uint16_t last = 0;
    for (uint32_t t = 0; t < 120000u; t += 137u) {
        dframe_t f;
        uint16_t age;
        build_one(&st, t, 1, false, false, &f);
        uint8_t q = state_of(&f, 0x01, &age);
        CN_ASSERT(age >= last);
        CN_ASSERT((uint32_t)age * 100u >= t);
        if ((uint32_t)age * 100u > 30000u) {      /* SOC_DISPLAY: 10 s interval, 3 x = 30 s */
            CN_ASSERT_EQ(q, CN_Q_STALE);
        }
        last = age;
    }
}

/* 2026-12-09: HV_VOLTAGE accepts 250.0 .. 500.0 V (a pack at 95 % SOC is 451.75 V; the old limit of 450 V made it INVALID) */
static void hv_voltage_range(void)
{
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    const uint16_t ok[] = { 2500, 4517, 4590, 5000 };
    for (size_t i = 0; i < sizeof ok / sizeof ok[0]; i++) {
        (void)cn_sigstore_update(&st, 0x03, ok[i], CN_SRC_UDS, 10u + (uint32_t)i);
        CN_ASSERT_EQ(st.e[3].state, CN_Q_VALID);
        CN_ASSERT_EQ(cn_get_u16(st.e[3].val), ok[i]);
    }
    (void)cn_sigstore_update(&st, 0x03, 5001, CN_SRC_UDS, 20);
    CN_ASSERT_EQ(st.e[3].state, CN_Q_INVALID);
    (void)cn_sigstore_update(&st, 0x03, 4590, CN_SRC_UDS, 21);
    CN_ASSERT_EQ(st.e[3].state, CN_Q_VALID);
    (void)cn_sigstore_update(&st, 0x03, 2499, CN_SRC_UDS, 22);
    CN_ASSERT_EQ(st.e[3].state, CN_Q_INVALID);
}

/* ---------- store rules ---------- */
static void store_validity_rules(void)
{
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    CN_ASSERT_EQ(cn_sigstore_update(&st, 0, 1, 0, 0), CN_CODEC_ERR_ID);
    CN_ASSERT_EQ(cn_sigstore_update(&st, 0xF0, 1, 0, 0), CN_CODEC_ERR_ID);
    CN_ASSERT_EQ(cn_sigstore_update(&st, 0x27, 1, 0, 0), CN_CODEC_ERR_ID);
    CN_ASSERT_EQ(cn_sigstore_update(NULL, 1, 1, 0, 0), CN_CODEC_ERR_ID);
    /* range */
    (void)cn_sigstore_update(&st, 0x01, 1010, CN_SRC_UDS, 1);          /* SOC_DISPLAY max is 101.0 % since 2026-12-08 */
    CN_ASSERT_EQ(st.e[1].state, CN_Q_VALID);
    (void)cn_sigstore_update(&st, 0x01, 1011, CN_SRC_UDS, 2);
    CN_ASSERT_EQ(st.e[1].state, CN_Q_INVALID);
    CN_ASSERT_EQ(cn_get_u16(st.e[1].val), 1011);               /* INVALID keeps the raw value */
    /* NA sentinels */
    (void)cn_sigstore_update(&st, 0x01, 0xFFFF, CN_SRC_UDS, 3);
    CN_ASSERT_EQ(st.e[1].state, CN_Q_NA);
    (void)cn_sigstore_update(&st, 0x04, 0x7FFF, CN_SRC_UDS, 3);
    CN_ASSERT_EQ(st.e[4].state, CN_Q_NA);
    (void)cn_sigstore_update(&st, 0x04, -8000, CN_SRC_UDS, 4);
    CN_ASSERT_EQ(st.e[4].state, CN_Q_VALID);
    CN_ASSERT_EQ(cn_get_u16(st.e[4].val), 0xE0C0);             /* two's complement */
    (void)cn_sigstore_update(&st, 0x04, -8001, CN_SRC_UDS, 5);
    CN_ASSERT_EQ(st.e[4].state, CN_Q_INVALID);
    (void)cn_sigstore_update(&st, 0x04, 70000, CN_SRC_UDS, 6);   /* cannot be carried in an s16 */
    CN_ASSERT_EQ(st.e[4].state, CN_Q_INVALID);
    CN_ASSERT_EQ(cn_get_u16(st.e[4].val), 0x7FFF);
    /* monotonic odometer: a decrease is INVALID, recovery when it is >= the max again */
    (void)cn_sigstore_update(&st, 0x10, 1000, CN_SRC_UDS, 10);
    CN_ASSERT_EQ(st.e[0x10].state, CN_Q_VALID);
    (void)cn_sigstore_update(&st, 0x10, 999, CN_SRC_UDS, 11);
    CN_ASSERT_EQ(st.e[0x10].state, CN_Q_INVALID);
    (void)cn_sigstore_update(&st, 0x10, 1001, CN_SRC_UDS, 12);
    CN_ASSERT_EQ(st.e[0x10].state, CN_Q_VALID);
    /* mark invalid keeps raw and the original age base */
    CN_ASSERT_EQ(cn_sigstore_mark_invalid(&st, 0x10, 13), 0);
    CN_ASSERT_EQ(st.e[0x10].state, CN_Q_INVALID);
    CN_ASSERT(st.e[0x10].rx_ms == 12u);
    CN_ASSERT_EQ(cn_sigstore_mark_invalid(&st, 0x03, 13), CN_CODEC_ERR_ARG);   /* never received */
    CN_ASSERT_EQ(cn_sigstore_set_na(&st, 0x0F, CN_SRC_PASSIVE, 20), 0);
    CN_ASSERT_EQ(st.e[0x0F].state, CN_Q_NA);
}

/* ---------- Vehicle Data property test ---------- */
static void fill_random_store(cn_sigstore_t *st, uint32_t now)
{
    cn_sigstore_init(st);
    for (uint8_t id = 1; id <= CN_SIG_ID_MAX; id++) {
        uint32_t c = rnd_n(10);
        if (c < 3u) {
            continue;                                   /* never received */
        }
        const cn_sigdef_t *d = cn_sig_find(id);
        uint32_t age_ms = rnd_n(4u) == 0u ? rnd_n(8000000u) : rnd_n(60000u);
        uint32_t rx = now - age_ms;
        if (rnd_n(40) == 0u) {
            rx = now + rnd_n(5000);                     /* from the future */
        }
        int64_t raw;
        switch (rnd_n(6)) {
        case 0: raw = (int64_t)rnd() - (int64_t)(rnd() >> 1); break;       /* anything */
        case 1: raw = cn_sig_na_raw(d->type); break;
        default: raw = d->min_raw + (int64_t)rnd_n((uint32_t)((d->max_raw - d->min_raw) > 1000000 ? 1000000 : (d->max_raw - d->min_raw) + 1)); break;
        }
        uint8_t src = (uint8_t)rnd_n(4);
        (void)cn_sigstore_update(st, id, raw, src, rx);
        if (rnd_n(15) == 0u) {
            (void)cn_sigstore_set_na(st, id, src, rx);
        }
    }
}

static void vdata_property(void)
{
    seed(2026);
    for (int iter = 0; iter < PROP_ITERS; iter++) {
        uint32_t now = rnd();
        cn_sigstore_t st;
        fill_random_store(&st, now);
        uint8_t profile = (uint8_t)rnd_n(5);                 /* 4 = invalid -> treated as OFF */
        bool snap = rnd_n(4) == 0u;
        bool stale = rnd_n(5) == 0u;
        bool mock = rnd_n(5) == 0u;
        size_t cap = CN_VDATA_MIN_CAP + rnd_n(260u - CN_VDATA_MIN_CAP);
        uint16_t seq = (uint16_t)rnd();
        uint16_t seq0 = seq;
        cn_vdata_iter_t it;
        cn_vdata_begin(&it, &st, now, profile, snap, stale, mock, &seq);
        uint8_t eff_profile = profile > 3u ? 0u : profile;
        bool seen_id[CN_SIG_ID_MAX + 1u];
        memset(seen_id, 0, sizeof seen_id);
        uint8_t last_id = 0;
        int frames = 0;
        bool more = true;
        while (more) {
            uint8_t buf[300];
            int n = cn_vdata_next(&it, buf, cap, &more);
            if (n == 0) {
                CN_ASSERT(frames == 0 || !more);
                break;
            }
            CN_ASSERT(n >= (int)(CN_VDATA_HDR_LEN + CN_VDATA_REC_HDR + 1u));
            CN_ASSERT((size_t)n <= cap);
            dframe_t f;
            decode(buf, (size_t)n, &f);
            CN_ASSERT(f.ok);                                  /* every frame decodes on its own */
            CN_ASSERT_EQ(f.major, 1);
            CN_ASSERT_EQ(f.seq, (uint16_t)(seq0 + frames));   /* +1 per frame */
            CN_ASSERT(f.t_ms == now);
            CN_ASSERT_EQ((f.flags & CN_VF_MORE) != 0u, more ? 1 : 0);
            CN_ASSERT_EQ((f.flags & CN_VF_SNAPSHOT) != 0u, snap ? 1 : 0);
            CN_ASSERT_EQ(f.flags & 0xF8u, 0);                 /* reserved bits are 0 */
            if (mock) {
                CN_ASSERT((f.flags & CN_VF_MOCK) != 0u);
            }
            bool any_mock = false;
            for (uint8_t i = 0; i < f.n; i++) {
                const drec_t *r = &f.rec[i];
                const cn_sigdef_t *d = cn_sig_find(r->id);
                CN_ASSERT(d != NULL);
                if (d == NULL) {
                    continue;
                }
                CN_ASSERT_EQ(r->len, d->len);
                CN_ASSERT(r->id > last_id);                   /* ascending, never duplicated across the batch */
                last_id = r->id;
                CN_ASSERT(!seen_id[r->id]);
                seen_id[r->id] = true;
                CN_ASSERT_EQ(r->quality & 0xF0u, 0);          /* reserved quality bits */
                uint8_t state = (uint8_t)(r->quality & 3u);
                uint8_t src = (uint8_t)((r->quality >> 2) & 3u);
                const cn_sigentry_t *e = &st.e[r->id];
                if (src == CN_SRC_MOCK) {
                    any_mock = true;
                }
                if (mock) {
                    CN_ASSERT_EQ(src, CN_SRC_MOCK);
                }
                if (!e->seen) {
                    CN_ASSERT_EQ(state, CN_Q_NA);
                    CN_ASSERT_EQ(r->age, 0xFFFF);
                    uint32_t na = cn_sig_na_raw(d->type);
                    uint32_t got = d->len == 1u ? r->val[0] : (d->len == 2u ? cn_get_u16(r->val) : cn_get_u32(r->val));
                    CN_ASSERT(got == na);
                    continue;
                }
                /* ---- INV-12 ---- */
                int32_t true_age = (int32_t)(now - e->rx_ms);
                if (true_age >= 0 && r->age != 0xFFFF) {
                    CN_ASSERT((int64_t)r->age * 100 >= (int64_t)true_age);           /* never fresher */
                    CN_ASSERT((int64_t)r->age * 100 < (int64_t)true_age + 100);      /* and not absurdly older */
                } else {
                    CN_ASSERT(true_age < 0 || true_age >= 6553401);
                    CN_ASSERT_EQ(r->age, 0xFFFF);
                }
                if (state == CN_Q_VALID) {
                    CN_ASSERT(!stale);
                    CN_ASSERT(e->state == CN_Q_VALID);
                    CN_ASSERT(r->age != 0xFFFF);
                    uint32_t limit = cn_sig_stale_after_ms(d);
                    if (limit != 0u) {
                        CN_ASSERT((uint64_t)r->age * 100u <= (uint64_t)limit);
                    }
                }
                if (e->state == CN_Q_VALID && (stale || r->age == 0xFFFF)) {
                    CN_ASSERT_EQ(state, CN_Q_STALE);
                }
                if (e->state == CN_Q_INVALID || e->state == CN_Q_NA) {
                    CN_ASSERT_EQ(state, e->state);
                }
                CN_ASSERT(memcmp(r->val, e->val, d->len) == 0);                      /* raw value passes through */
                if (!mock) {
                    CN_ASSERT_EQ(src, e->source);
                }
            }
            if (any_mock) {
                CN_ASSERT((f.flags & CN_VF_MOCK) != 0u);      /* mock data is never sent unflagged */
            }
            frames++;
            CN_ASSERT(frames <= 40);
        }
        /* selection: exactly the expected ids were sent */
        for (uint8_t id = 1; id <= CN_SIG_ID_MAX; id++) {
            bool want;
            if (snap) {
                want = true;
            } else if (eff_profile == 0u) {
                want = st.e[id].seen && st.e[id].source == CN_SRC_PASSIVE;
            } else {
                want = true;
            }
            CN_ASSERT_EQ(seen_id[id], want);
        }
        CN_ASSERT_EQ((uint16_t)(seq - seq0), frames);
    }
}

static void vdata_small_cap_and_args(void)
{
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    uint16_t seq = 0;
    cn_vdata_iter_t it;
    uint8_t buf[256];
    bool more;
    cn_vdata_begin(&it, &st, 1000, 1, true, false, false, &seq);
    CN_ASSERT_EQ(cn_vdata_next(&it, buf, CN_VDATA_MIN_CAP - 1u, &more), CN_CODEC_ERR_SPACE);
    CN_ASSERT_EQ(seq, 0);                                      /* a failed build consumes no sequence number */
    CN_ASSERT_EQ(cn_vdata_next(&it, NULL, 64, &more), CN_CODEC_ERR_ARG);
    CN_ASSERT_EQ(cn_vdata_next(&it, buf, 64, NULL), CN_CODEC_ERR_ARG);
    /* MTU 43 -> 40 bytes: the whole catalogue (never received -> NA) splits into several frames, each decodable */
    cn_vdata_begin(&it, &st, 1000, 1, true, false, false, &seq);
    int frames = 0;
    more = true;
    int ids = 0;
    while (more) {
        int n = cn_vdata_next(&it, buf, 40, &more);
        CN_ASSERT(n > 0);
        dframe_t f;
        decode(buf, (size_t)n, &f);
        CN_ASSERT(f.ok);
        ids += f.n;
        frames++;
    }
    CN_ASSERT_EQ(ids, CN_SIG_ID_MAX);
    CN_ASSERT(frames > 1);
    /* profile OFF with an empty store: nothing to send, no frame, no sequence number used */
    seq = 5;
    cn_vdata_begin(&it, &st, 1000, 0, false, false, false, &seq);
    CN_ASSERT_EQ(cn_vdata_next(&it, buf, 64, &more), 0);
    CN_ASSERT_EQ(seq, 5);
    /* seq wraps */
    seq = 0xFFFF;
    cn_vdata_begin(&it, &st, 1000, 1, false, false, false, &seq);
    (void)cn_vdata_next(&it, buf, 244, &more);
    CN_ASSERT_EQ(cn_get_u16(&buf[2]), 0xFFFF);
    CN_ASSERT_EQ(seq, 0);
}

/* ---------- 2026-12-08: the catalogue rows 0x1A..0x26 (change spec B.1), pinned one by one ---------- */
static void catalogue_rows_of_2026_12_08(void)
{
    static const struct { uint8_t id; const char *name; uint8_t type; uint16_t rpu; int64_t lo, hi; uint32_t iv_s; } k[] = {
        { 0x1A, "ENERGY_NOW", CN_TY_U16, 100, 0, 9000, 10 },
        { 0x1B, "CHG_LIMIT_A", CN_TY_U16, 10, 0, 3000, 10 },
        { 0x1C, "V12_CURRENT", CN_TY_S16, 100, -30000, 30000, 30 },
        { 0x1D, "CELL_SOC_MAX", CN_TY_U16, 100, 0, 11000, 600 },
        { 0x1E, "CELL_SOC_MIN", CN_TY_U16, 100, 0, 11000, 600 },
        { 0x1F, "ENERGY_MAX", CN_TY_U16, 100, 2000, 9000, 600 },
        { 0x20, "V12_TEMP", CN_TY_S16, 10, -400, 850, 30 },
        { 0x21, "CELL_V_MIN_NO", CN_TY_U8, 1, 1, 108, 10 },
        { 0x22, "CELL_V_MAX_NO", CN_TY_U8, 1, 1, 108, 10 },
        { 0x23, "SOCKET_TEMP", CN_TY_S16, 10, -400, 1500, 30 },
        { 0x24, "CABLE_PROX", CN_TY_U16, 1, 0, 6000, 30 },
        { 0x25, "OBC_DC_CURRENT", CN_TY_U16, 10, 0, 1000, 30 },
        { 0x26, "OBC_OUT_VOLTAGE", CN_TY_U16, 10, 0, 5000, 30 },
    };
    CN_ASSERT_EQ(CN_SIG_ID_MAX, 0x26);
    CN_ASSERT_EQ(cn_sig_catalogue_n, 38);
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        const cn_sigdef_t *d = cn_sig_find(k[i].id);
        CN_ASSERT(d != NULL);
        CN_ASSERT(strcmp(d->name, k[i].name) == 0);
        CN_ASSERT_EQ(d->type, k[i].type);
        CN_ASSERT_EQ(d->raw_per_unit, k[i].rpu);
        CN_ASSERT(d->min_raw == k[i].lo && d->max_raw == k[i].hi);
        CN_ASSERT_EQ(d->interval_ms, k[i].iv_s * 1000u);
        CN_ASSERT_EQ(d->flags, 0);
        /* stale after max(3 x interval, 12 s): 30 s -> 90 s, 10 s -> 30 s, 600 s -> 30 min */
        CN_ASSERT_EQ(cn_sig_stale_after_ms(d), 3u * k[i].iv_s * 1000u);
    }
    /* the old ids are untouched (a spot check; the integrity test walks all of them) */
    CN_ASSERT(strcmp(cn_sig_find(0x14)->name, "CHARGE_POWER") == 0);
    CN_ASSERT(strcmp(cn_sig_find(0x19)->name, "CELL_COUNT") == 0);
    /* a cell number above 255 does not fit U8; 0 and > 108 are outside the rule: never a valid number */
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    (void)cn_sigstore_update(&st, 0x21, 34, CN_SRC_UDS, 10);
    CN_ASSERT_EQ(st.e[0x21].state, CN_Q_VALID);
    (void)cn_sigstore_update(&st, 0x21, 109, CN_SRC_UDS, 11);
    CN_ASSERT_EQ(st.e[0x21].state, CN_Q_INVALID);
    (void)cn_sigstore_update(&st, 0x22, 0, CN_SRC_UDS, 10);
    CN_ASSERT_EQ(st.e[0x22].state, CN_Q_INVALID);
    (void)cn_sigstore_update(&st, 0x22, 300, CN_SRC_UDS, 10);
    CN_ASSERT_EQ(st.e[0x22].state, CN_Q_INVALID);
    (void)cn_sigstore_update(&st, 0x1C, -923, CN_SRC_UDS, 10);                 /* S16: the 12 V current can be negative */
    CN_ASSERT_EQ(st.e[0x1C].state, CN_Q_VALID);
    CN_ASSERT_EQ((int16_t)cn_get_u16(st.e[0x1C].val), -923);
    (void)cn_sigstore_update(&st, 0x1C, 30001, CN_SRC_UDS, 11);
    CN_ASSERT_EQ(st.e[0x1C].state, CN_Q_INVALID);
    (void)cn_sigstore_update(&st, 0x1F, 1999, CN_SRC_UDS, 10);                 /* ENERGY_MAX has a floor of 20 kWh */
    CN_ASSERT_EQ(st.e[0x1F].state, CN_Q_INVALID);
    (void)cn_sigstore_update(&st, 0x1F, 5275, CN_SRC_UDS, 11);
    CN_ASSERT_EQ(st.e[0x1F].state, CN_Q_VALID);
}

/* 38 ids are 274 bytes: at MTU 247 (244 byte payload) the catalogue goes out as two frames, MORE on the first only (change spec B.1, B.8) */
static void vdata_38_ids_split_into_two_frames_with_more_at_mtu_247(void)
{
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    for (uint8_t id = 1; id <= CN_SIG_ID_MAX; id++) {
        (void)cn_sigstore_update(&st, id, 0, CN_SRC_UDS, 1000);
    }
    uint16_t seq = 7;
    cn_vdata_iter_t it;
    cn_vdata_begin(&it, &st, 1000, 1, false, false, false, &seq);
    uint8_t b1[244], b2[244], b3[244];
    bool more1 = false, more2 = true, more3 = true;
    int n1 = cn_vdata_next(&it, b1, sizeof b1, &more1);
    int n2 = cn_vdata_next(&it, b2, sizeof b2, &more2);
    int n3 = cn_vdata_next(&it, b3, sizeof b3, &more3);
    CN_ASSERT(n1 > 0 && n1 <= 244 && more1);
    CN_ASSERT((b1[1] & CN_VF_MORE) != 0u);
    CN_ASSERT(n2 > 0 && n2 <= 244 && !more2);
    CN_ASSERT((b2[1] & CN_VF_MORE) == 0u);
    CN_ASSERT_EQ(n3, 0);                                        /* nothing after the second frame */
    CN_ASSERT_EQ(n1 + n2 - 2 * (int)CN_VDATA_HDR_LEN, 266);       /* 38 records: 25 old (177 bytes) + 13 new (89 bytes) */
    CN_ASSERT_EQ(seq, 9);
    CN_ASSERT_EQ(cn_get_u16(&b1[2]), 7);
    CN_ASSERT_EQ(cn_get_u16(&b2[2]), 8);
    dframe_t f1, f2;
    decode(b1, (size_t)n1, &f1);
    decode(b2, (size_t)n2, &f2);
    CN_ASSERT(f1.ok && f2.ok);
    CN_ASSERT_EQ(f1.n + f2.n, 38);
    CN_ASSERT_EQ(f1.rec[0].id, 1);                              /* ids in order, no id twice, none lost */
    CN_ASSERT_EQ(f2.rec[f2.n - 1].id, 0x26);
    CN_ASSERT_EQ(f2.rec[0].id, f1.rec[f1.n - 1].id + 1);
}

/* ---------- Cell Block ---------- */
static void cell_golden(void)
{
    cn_cellpager_t p;
    cn_cellpager_init(&p);
    uint16_t cells[96];
    for (int i = 0; i < 96; i++) {
        cells[i] = (uint16_t)(3600 + i);
    }
    cells[17] = 0xFFFF;         /* not read stays 0xFFFF */
    cells[40] = 100;            /* implausible -> not read */
    CN_ASSERT_EQ(cn_cellpager_begin(&p, cells, 96, 0x01020304u), 0);
    uint8_t b[40];
    int pages = 0;
    while (cn_cellpager_active(&p)) {
        int n = cn_cellpager_next(&p, b, sizeof b);
        CN_ASSERT_EQ(n, 40);
        CN_ASSERT_EQ(b[0], 1);
        CN_ASSERT_EQ(b[1], pages);
        CN_ASSERT_EQ(b[2], 6);
        CN_ASSERT_EQ(b[3], 96);
        CN_ASSERT(cn_get_u32(&b[4]) == 0x01020304u);
        for (int i = 0; i < 16; i++) {
            int idx = pages * 16 + i;
            uint16_t want = (idx == 17 || idx == 40) ? 0xFFFFu : (uint16_t)(3600 + idx);
            CN_ASSERT_EQ(cn_get_u16(&b[8 + 2 * i]), want);
        }
        pages++;
    }
    CN_ASSERT_EQ(pages, 6);
    CN_ASSERT_EQ(cn_cellpager_next(&p, b, sizeof b), 0);       /* no seventh page */
}

static void cell_edge_and_property(void)
{
    cn_cellpager_t p;
    cn_cellpager_init(&p);
    uint16_t cells[CN_CELL_MAX + 8u];
    memset(cells, 0, sizeof cells);
    uint8_t b[64];
    CN_ASSERT_EQ(cn_cellpager_begin(&p, cells, 0, 0), CN_CODEC_ERR_ARG);
    CN_ASSERT_EQ(cn_cellpager_begin(&p, cells, 113, 0), CN_CODEC_ERR_ARG);        /* 2026-12-08: the limit is 112 cells (7 pages), 113 is refused */
    CN_ASSERT_EQ(cn_cellpager_begin(&p, cells, 112, 0), 0);
    cn_cellpager_init(&p);
    CN_ASSERT_EQ(cn_cellpager_begin(&p, cells, 255, 0), CN_CODEC_ERR_ARG);
    CN_ASSERT_EQ(cn_cellpager_begin(&p, NULL, 5, 0), CN_CODEC_ERR_ARG);
    CN_ASSERT(!cn_cellpager_active(&p));
    CN_ASSERT_EQ(cn_cellpager_next(&p, b, sizeof b), 0);        /* nothing requested: nothing sent */
    seed(99);
    for (int iter = 0; iter < PROP_ITERS; iter++) {
        uint8_t count = (uint8_t)(1u + rnd_n(CN_CELL_MAX));
        for (int i = 0; i < (int)CN_CELL_MAX; i++) {
            cells[i] = (uint16_t)rnd();
        }
        uint32_t t = rnd();
        CN_ASSERT_EQ(cn_cellpager_begin(&p, cells, count, t), 0);
        uint8_t want_pages = (uint8_t)((count + 15u) / 16u);
        CN_ASSERT(want_pages <= 7);
        CN_ASSERT_EQ(cn_cellpager_next(&p, b, 39), CN_CODEC_ERR_SPACE);   /* too small buffer: no page lost */
        for (uint8_t pg = 0; pg < want_pages; pg++) {
            CN_ASSERT(cn_cellpager_active(&p));
            CN_ASSERT_EQ(cn_cellpager_next(&p, b, sizeof b), 40);
            CN_ASSERT_EQ(b[1], pg);
            CN_ASSERT_EQ(b[2], want_pages);
            CN_ASSERT_EQ(b[3], count);
            CN_ASSERT(cn_get_u32(&b[4]) == t);
            for (unsigned i = 0; i < 16u; i++) {
                unsigned idx = (unsigned)pg * 16u + i;
                uint16_t got = cn_get_u16(&b[8 + 2u * i]);
                if (idx >= count) {
                    CN_ASSERT_EQ(got, 0xFFFF);
                } else if (cells[idx] >= 2500u && cells[idx] <= 4300u) {
                    CN_ASSERT_EQ(got, cells[idx]);
                } else {
                    CN_ASSERT_EQ(got, 0xFFFF);                 /* implausible is never presented as a number */
                }
            }
        }
        CN_ASSERT_EQ(cn_cellpager_next(&p, b, sizeof b), 0);
        CN_ASSERT(!cn_cellpager_active(&p));
    }
}

/* 2026-12-08: 108 cells of the car = 7 pages (the last one has 12 cells and 4 x 0xFFFF), limit 112 cells, the progress trailer */
static void cell_108_cells_in_7_pages_and_the_chunk_trailer(void)
{
    cn_cellpager_t p;
    cn_cellpager_init(&p);
    uint16_t cells[108];
    for (int i = 0; i < 108; i++) {
        cells[i] = (uint16_t)(3800 + i);
    }
    cells[33] = 3844;                                      /* the lowest cell of the capture: DID 1E61, cell 34 */
    cells[100] = 0xFFFF;                                   /* not read */
    uint8_t b[64];
    /* without the trailer: 40 byte pages, as before */
    CN_ASSERT_EQ(cn_cellpager_begin(&p, cells, 108, 77), 0);
    CN_ASSERT_EQ(cn_cellpager_page_len(&p), 40);
    for (int pg = 0; pg < 7; pg++) {
        memset(b, 0xEE, sizeof b);
        CN_ASSERT_EQ(cn_cellpager_next(&p, b, sizeof b), 40);
        CN_ASSERT_EQ(b[1], pg);
        CN_ASSERT_EQ(b[2], 7);
        CN_ASSERT_EQ(b[3], 108);
        CN_ASSERT_EQ(b[40], 0xEE);                         /* nothing written past byte 39 */
        for (int i = 0; i < 16; i++) {
            int idx = pg * 16 + i;
            uint16_t want = idx >= 108 || idx == 100 ? 0xFFFFu : cells[idx];
            CN_ASSERT_EQ(cn_get_u16(&b[8 + 2 * i]), want);
        }
    }
    CN_ASSERT_EQ(cn_cellpager_next(&p, b, sizeof b), 0);   /* no eighth page */
    /* with the trailer: 42 byte pages, byte 40 = cells attempted in the pass, byte 41 bit 0 = pass complete, on EVERY page */
    for (int variant = 0; variant < 4; variant++) {
        uint8_t attempted = variant == 0 ? 0u : variant == 1 ? 20u : variant == 2 ? 108u : 200u;      /* 200: clamped to the count */
        bool complete = variant >= 2;
        CN_ASSERT_EQ(cn_cellpager_begin_ex(&p, cells, 108, 77, true, attempted, complete), 0);
        CN_ASSERT_EQ(cn_cellpager_page_len(&p), 42);
        CN_ASSERT_EQ(cn_cellpager_next(&p, b, 41), CN_CODEC_ERR_SPACE);          /* a 41 byte buffer is too small: no page lost */
        for (int pg = 0; pg < 7; pg++) {
            memset(b, 0xEE, sizeof b);
            CN_ASSERT_EQ(cn_cellpager_next(&p, b, sizeof b), 42);
            CN_ASSERT_EQ(b[0], 1);
            CN_ASSERT_EQ(b[1], pg);
            CN_ASSERT_EQ(b[2], 7);
            CN_ASSERT_EQ(b[3], 108);
            CN_ASSERT(cn_get_u32(&b[4]) == 77u);
            CN_ASSERT_EQ(b[40], variant == 3 ? 108 : attempted);
            CN_ASSERT_EQ(b[41], complete ? 1 : 0);
            CN_ASSERT_EQ(b[42], 0xEE);
            if (pg == 2) {
                CN_ASSERT_EQ(cn_get_u16(&b[8 + 2 * 1]), 3844);                   /* cell 34 = page 2, slot 1 */
            }
        }
        CN_ASSERT_EQ(cn_cellpager_next(&p, b, sizeof b), 0);
    }
    /* a later begin without the trailer drops it again */
    CN_ASSERT_EQ(cn_cellpager_begin(&p, cells, 108, 1), 0);
    CN_ASSERT_EQ(cn_cellpager_next(&p, b, sizeof b), 40);
    /* the limit: 112 cells = 7 full pages, 113 is refused, 0 is refused */
    uint16_t big[113];
    for (int i = 0; i < 113; i++) {
        big[i] = 3700;
    }
    CN_ASSERT_EQ(CN_CELL_MAX, 112);
    CN_ASSERT_EQ(cn_cellpager_begin_ex(&p, big, 112, 1, true, 112, true), 0);
    int pages = 0;
    while (cn_cellpager_active(&p)) {
        CN_ASSERT_EQ(cn_cellpager_next(&p, b, sizeof b), 42);
        pages++;
    }
    CN_ASSERT_EQ(pages, 7);
    CN_ASSERT_EQ(cn_cellpager_begin_ex(&p, big, 113, 1, true, 113, true), CN_CODEC_ERR_ARG);
    CN_ASSERT_EQ(cn_cellpager_begin_ex(&p, big, 0, 1, true, 0, false), CN_CODEC_ERR_ARG);
    CN_ASSERT_EQ(cn_cellpager_begin_ex(NULL, big, 5, 1, true, 0, false), CN_CODEC_ERR_ARG);
}

/* ---------- Control ---------- */
static cn_ctl_ctx_t ctx_def(void)
{
    cn_ctl_ctx_t c;
    c.adapter_state = 3;
    c.car_state = 3;
    c.mock = true;
    c.capabilities = CN_CAP_CELL_BLOCK;
    c.web_busy = false;
    c.dtc_job_active = false;
    c.dtc_awake_evidence = false;
    c.car_locked = false;
    return c;
}

static cn_ctl_result_t wr(cn_ctl_limiter_t *l, const cn_ctl_ctx_t *c, uint32_t t, const uint8_t *d, size_t n)
{
    return cn_ctl_parse(l, c, d, n, t);
}

static void control_opcodes(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    uint32_t t = 100000;
    cn_ctl_result_t r;
    const uint8_t prof2[2] = { 0x01, 2 };
    r = wr(&l, &c, t, prof2, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.op, CN_CTL_OP_SET_POLL_PROFILE);
    CN_ASSERT_EQ(r.req.arg0, 2);
    t += 1000;
    const uint8_t prof4[2] = { 0x01, 4 };
    r = wr(&l, &c, t, prof4, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_BAD_ARG);
    CN_ASSERT_EQ(r.req.op, 0);
    const uint8_t snap[1] = { 0x02 };
    t += 2000;
    r = wr(&l, &c, t, snap, 1);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.op, CN_CTL_OP_REQUEST_SNAPSHOT);
    const uint8_t cell[1] = { 0x03 };
    t += 2000;
    r = wr(&l, &c, t, cell, 1);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.op, CN_CTL_OP_REQUEST_CELL_BLOCK);
    const uint8_t mock[3] = { 0x10, 4, 8 };
    t += 2000;
    r = wr(&l, &c, t, mock, 3);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.arg0, 4);
    CN_ASSERT_EQ(r.req.arg1, 8);
    const uint8_t disc[1] = { 0x20 };
    t += 2000;
    r = wr(&l, &c, t, disc, 1);
    CN_ASSERT_EQ(r.req.op, CN_CTL_OP_REQUEST_DISCONNECT);
    const uint8_t slp[1] = { 0x21 };
    t += 2000;
    r = wr(&l, &c, t, slp, 1);                      /* car_state 3 (ready/driving): not allowed */
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_STATE);
    c.car_state = 1;
    t += 2000;
    r = wr(&l, &c, t, slp, 1);
    CN_ASSERT_EQ(r.req.op, CN_CTL_OP_REQUEST_ADAPTER_SLEEP);
    c.car_state = 0;
    t += 2000;
    r = wr(&l, &c, t, slp, 1);                      /* unknown is allowed */
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    const uint8_t clr[1] = { 0x22 };
    t += 2000;
    r = wr(&l, &c, t, clr, 1);                      /* adapter_state 3: not in FAULT */
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_STATE);
    c.adapter_state = 6;
    t += 2000;
    r = wr(&l, &c, t, clr, 1);
    CN_ASSERT_EQ(r.req.op, CN_CTL_OP_CLEAR_FAULT);
}

/* 10r: the car_locked_or_sleeping gate: 0x01 with a profile, 0x03 and 0x04 get 0x84 (ATT_ERR_STATE) and move no timer; OFF, STOP_JOB and the snapshot pass */
static void control_lock_gate_refuses_requests_with_0x84(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    c.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_DTC_READ;
    c.car_locked = true;
    uint32_t t = 100000;
    cn_ctl_result_t r;
    for (uint8_t p = 1; p <= 3; p++) {                                    /* every profile that asks for a batch */
        const uint8_t prof[2] = { 0x01, p };
        r = wr(&l, &c, t, prof, 2);
        CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_STATE);
        CN_ASSERT_EQ(r.req.op, 0);
        t += 1000;
    }
    const uint8_t cell[1] = { 0x03 };
    r = wr(&l, &c, t, cell, 1);                                           /* adapter state 3: only the gate refuses it */
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_STATE);
    t += 2000;
    const uint8_t dtc[2] = { 0x04, 1 };
    r = wr(&l, &c, t, dtc, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_STATE);
    c.dtc_job_active = true;                                              /* a 0x04 that would SUPERSEDE a running read is refused too */
    t += 5000;
    r = wr(&l, &c, t, dtc, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_STATE);
    c.dtc_job_active = false;
    const uint8_t off[2] = { 0x01, 0x00 };
    t += 1000;
    r = wr(&l, &c, t, off, 2);                                            /* OFF always passes */
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.op, CN_CTL_OP_SET_POLL_PROFILE);
    const uint8_t stop[1] = { 0x05 };
    t += 1000;
    r = wr(&l, &c, t, stop, 1);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    const uint8_t snap[1] = { 0x02 };                                     /* the snapshot is the cache: no CAN request */
    t += 2000;
    r = wr(&l, &c, t, snap, 1);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    /* no timer moved by the refusals: the first accepted requests are not rate-limited by them */
    c.car_locked = false;
    t += 100;
    const uint8_t prof1[2] = { 0x01, 1 };
    r = wr(&l, &c, t, prof1, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    t += 2000;
    r = wr(&l, &c, t, cell, 1);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    t += 5000;
    r = wr(&l, &c, t, dtc, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
}

static void control_state_and_mock_rules(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    uint32_t t = 5000;
    const uint8_t cell[1] = { 0x03 };
    for (uint8_t st = 0; st <= 6; st++) {
        c.adapter_state = st;
        t += 31000;
        cn_ctl_result_t r = wr(&l, &c, t, cell, 1);
        if (st == 3 || st == 4) {
            CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
        } else {
            CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_STATE);
        }
    }
    c.adapter_state = 3;
    c.capabilities = 0;                              /* capability b0 absent: the opcode is unknown */
    t += 31000;
    CN_ASSERT_EQ(wr(&l, &c, t, cell, 1).att_err, CN_ATT_ERR_UNKNOWN);
    c.capabilities = CN_CAP_CELL_BLOCK;
    c.mock = false;
    const uint8_t mock[3] = { 0x10, 1, 1 };
    t += 2000;
    CN_ASSERT_EQ(wr(&l, &c, t, mock, 3).att_err, CN_ATT_ERR_NOT_MOCK);
    c.mock = true;
    const uint8_t bad_speed[3] = { 0x10, 1, 3 };
    const uint8_t bad_scn[3] = { 0x10, 12, 1 };
    const uint8_t ok_scn0[3] = { 0x10, 0, 2 };
    t += 2000;
    CN_ASSERT_EQ(wr(&l, &c, t, bad_speed, 3).att_err, CN_ATT_ERR_BAD_ARG);
    t += 2000;
    CN_ASSERT_EQ(wr(&l, &c, t, bad_scn, 3).att_err, CN_ATT_ERR_BAD_ARG);
    t += 2000;
    CN_ASSERT_EQ(wr(&l, &c, t, ok_scn0, 3).att_err, CN_ATT_OK);
}


/* 10p: OFF ([0x01, 0x00]) is ALWAYS accepted: no 1 s spacing (never 0x83 for it), no state refusal, it does not move the spacing timer of a batch request.
 * It still counts to the generic 5 writes per second and, refused there, to the ten-rejects rule. A batch request stays limited. */
static void control_off_is_always_accepted(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    const uint8_t on[2] = { 0x01, 1 }, off[2] = { 0x01, 0 };
    uint32_t t = 100000;
    cn_ctl_result_t r = wr(&l, &c, t, on, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.arg0, 1);
    r = wr(&l, &c, t + 100u, off, 2);                           /* 100 ms after the request: accepted */
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.op, CN_CTL_OP_SET_POLL_PROFILE);
    CN_ASSERT_EQ(r.req.arg0, 0);
    r = wr(&l, &c, t + 300u, on, 2);                            /* a request is still limited (spacing from the request, the OFF did not move it) */
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_RATE);
    r = wr(&l, &c, t + 400u, off, 2);                           /* an OFF right after a refusal: accepted */
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    r = wr(&l, &c, t + 450u, off, 2);                           /* OFF twice in a row: accepted */
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    r = wr(&l, &c, t + 1100u, on, 2);                           /* 1.1 s after the request: accepted again */
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    /* no state refusal: every adapter / car state */
    for (uint8_t st = 0; st <= 7u; st++) {
        cn_ctl_limiter_t l2;
        cn_ctl_limiter_init(&l2);
        cn_ctl_ctx_t c2 = ctx_def();
        c2.adapter_state = st;
        c2.dtc_job_active = (st & 1u) != 0u;
        CN_ASSERT_EQ(wr(&l2, &c2, 5000, off, 2).att_err, CN_ATT_OK);
    }
    /* the generic limit still applies: the 6th write within 1 s is 0x83, also an OFF, and refused writes count to the ten-rejects rule */
    cn_ctl_limiter_t l3;
    cn_ctl_limiter_init(&l3);
    for (uint32_t i = 0; i < 5u; i++) {
        CN_ASSERT_EQ(wr(&l3, &c, 9000u + i * 10u, off, 2).att_err, CN_ATT_OK);
    }
    r = wr(&l3, &c, 9060, off, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(r.req.op, 0);
    bool disc = false;
    for (uint32_t i = 0; i < 12u && !disc; i++) {
        disc = wr(&l3, &c, 9070u + i * 10u, off, 2).disconnect;
    }
    CN_ASSERT(disc);
    /* the bad argument is still refused */
    const uint8_t bad[2] = { 0x01, 4 };
    cn_ctl_limiter_t l4;
    cn_ctl_limiter_init(&l4);
    CN_ASSERT_EQ(wr(&l4, &c, 100, bad, 2).att_err, CN_ATT_ERR_BAD_ARG);
}

/* 10n: STOP_JOB 0x05: length exactly 1, always accepted (any adapter / car state, no capability, no spacing), still counted by the 5 writes/s limit and the ten-rejects rule;
 * 0x04 is accepted in adapter state 2 (awake between two batches) as well as 3 and 4, and refused with 0x84 only in the real wrong states */
static void control_stop_job_and_dtc_state(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    c.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_DTC_READ;
    const uint8_t stop[1] = { 0x05 };
    uint32_t t = 1000;
    for (uint8_t st = 0; st <= 6; st++) {
        c.adapter_state = st;
        c.car_state = (uint8_t)(st & 3u);
        t += 250;                                                                  /* 4 per second: under the generic limit, and the per-opcode spacing does not apply */
        cn_ctl_result_t r = wr(&l, &c, t, stop, 1);
        CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
        CN_ASSERT_EQ(r.req.op, CN_CTL_OP_STOP_JOB);
    }
    c.capabilities = 0;                                                            /* no capability needed */
    t += 250;
    CN_ASSERT_EQ(wr(&l, &c, t, stop, 1).req.op, CN_CTL_OP_STOP_JOB);
    const uint8_t bad2[2] = { 0x05, 0x00 };
    t += 250;
    CN_ASSERT_EQ(wr(&l, &c, t, bad2, 2).att_err, CN_ATT_ERR_UNKNOWN);
    /* the generic limit: the 6th write inside one second is rate limited, also a STOP */
    cn_ctl_limiter_init(&l);
    t += 10000;
    for (unsigned i = 0; i < 5u; i++) {
        CN_ASSERT_EQ(wr(&l, &c, t + i * 10u, stop, 1).att_err, CN_ATT_OK);
    }
    CN_ASSERT_EQ(wr(&l, &c, t + 60u, stop, 1).att_err, CN_ATT_ERR_RATE);
    /* a STOP right after a 0x04 / 0x03 is never refused by their spacing */
    cn_ctl_limiter_init(&l);
    c.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_DTC_READ;
    c.adapter_state = 3;
    t += 10000;
    const uint8_t dtc[2] = { 0x04, 1 };
    const uint8_t cell[1] = { 0x03 };
    CN_ASSERT_EQ(wr(&l, &c, t, dtc, 2).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, t + 100, stop, 1).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, t + 200, dtc, 2).att_err, CN_ATT_ERR_RATE);            /* the 5 s spacing of 0x04 itself is unchanged */
    CN_ASSERT_EQ(wr(&l, &c, t + 300, cell, 1).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, t + 400, stop, 1).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, t + 500, cell, 1).att_err, CN_ATT_ERR_RATE);
    /* ten rejects within 10 s drop the link: a STOP is accepted, but rejects around it still count */
    cn_ctl_limiter_init(&l);
    t += 20000;
    bool dropped = false;
    for (unsigned i = 0; i < 12u && !dropped; i++) {
        t += 250;
        const uint8_t junk[1] = { 0x7F };
        dropped = wr(&l, &c, t, junk, 1).disconnect;
        t += 250;
        CN_ASSERT_EQ(wr(&l, &c, t, stop, 1).att_err == CN_ATT_OK || dropped, true);
    }
    CN_ASSERT(dropped);
    /* 0x04 per adapter state: 2, 3, 4 accepted; 0 boot, 1 asleep, 5 adapter sleep, 6 fault: 0x84 */
    cn_ctl_limiter_init(&l);
    t += 20000;
    for (uint8_t st = 0; st <= 6; st++) {
        c.adapter_state = st;
        t += 6000;
        cn_ctl_result_t r = wr(&l, &c, t, dtc, 2);
        if (st >= 2u && st <= 4u) {
            CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
            CN_ASSERT_EQ(r.req.arg0, 1);
        } else {
            CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_STATE);
        }
    }
}

/* ---- 10o: fast switching of the fault-code unit (car test 10n F2 / F3): the LAST selected unit always runs ---- */
/* F2 run 1, rapid 3-tap Gateway -> Cluster -> Battery as the 10n app wrote it: 0x04, 0x05, 0x04 (waited 5.3 s), 0x05... Every 0x04 that supersedes a read, or follows a STOP
 * of one, is accepted with no spacing (10n answered 0x83: the spacing ran from the cancelled read and the first write reached the adapter late on the slow link). */
static void control_dtc_rapid_three_taps_every_write_is_accepted(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    c.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_DTC_READ;
    const uint8_t gw[2] = { 0x04, 0 }, cl[2] = { 0x04, 1 }, bt[2] = { 0x04, 2 }, stop[1] = { 0x05 };
    uint32_t t = 10000;
    c.dtc_job_active = false;
    CN_ASSERT_EQ(wr(&l, &c, t, gw, 2).att_err, CN_ATT_OK);                  /* tap 1: nothing outstanding */
    c.dtc_job_active = true;                                                /* the Gateway read is queued / waiting / running */
    t += 300;
    CN_ASSERT_EQ(wr(&l, &c, t, stop, 1).req.op, CN_CTL_OP_STOP_JOB);        /* the 10n app: stop ... */
    c.dtc_job_active = false;                                               /* the stop cleared the job */
    t += 300;
    cn_ctl_result_t r = wr(&l, &c, t, cl, 2);                               /* ... then the next unit 0.6 s after the first: NOT 0x83 */
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.arg0, 1);
    c.dtc_job_active = true;
    t += 300;
    CN_ASSERT_EQ(wr(&l, &c, t, stop, 1).att_err, CN_ATT_OK);
    c.dtc_job_active = false;
    t += 300;
    r = wr(&l, &c, t, bt, 2);                                               /* tap 3 (1.2 s after tap 1): the last selection runs */
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.arg0, 2);
    /* the 10o app does not even send the stops: a 0x04 over an outstanding read supersedes it, at any distance in time */
    cn_ctl_limiter_init(&l);
    c.dtc_job_active = false;
    t += 20000;
    CN_ASSERT_EQ(wr(&l, &c, t, gw, 2).att_err, CN_ATT_OK);
    c.dtc_job_active = true;
    t += 250;
    CN_ASSERT_EQ(wr(&l, &c, t, cl, 2).att_err, CN_ATT_OK);
    t += 250;
    CN_ASSERT_EQ(wr(&l, &c, t, bt, 2).req.arg0, 2);
}

/* F3: Gateway, 1 s, Battery. With the read of the Gateway outstanding the Battery request supersedes it; in the rest state (1) of the silent-bus image, which the
 * 10n stop of a self-asked batch leaves behind within one tick, it is accepted too (10n: 0x84) */
static void control_dtc_one_second_switch_and_rest_state(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    c.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_DTC_READ;
    c.adapter_state = 3;
    const uint8_t gw[2] = { 0x04, 0 }, bt[2] = { 0x04, 2 }, stop[1] = { 0x05 };
    uint32_t t = 50000;
    CN_ASSERT_EQ(wr(&l, &c, t, gw, 2).att_err, CN_ATT_OK);
    c.dtc_job_active = true;
    t += 1000;
    CN_ASSERT_EQ(wr(&l, &c, t, bt, 2).att_err, CN_ATT_OK);                  /* superseded: no spacing */
    /* stop of a self-asked batch: the FSM is in state 1 (rest) a tick later; the with fresh UDS-awake evidence the 0x04 is taken there */
    cn_ctl_limiter_init(&l);
    t += 30000;
    c.adapter_state = 3;
    c.dtc_job_active = false;
    CN_ASSERT_EQ(wr(&l, &c, t, gw, 2).att_err, CN_ATT_OK);
    c.dtc_job_active = true;
    t += 1000;
    CN_ASSERT_EQ(wr(&l, &c, t, stop, 1).att_err, CN_ATT_OK);
    c.dtc_job_active = false;
    c.adapter_state = 1;
    c.dtc_awake_evidence = true;
    t += 1500;
    CN_ASSERT_EQ(wr(&l, &c, t, bt, 2).att_err, CN_ATT_OK);                  /* state 1 + fresh evidence: asks for its own batch */
    /* the same write without fresh evidence (a sleeping car): 0x84 */
    cn_ctl_limiter_init(&l);
    t += 30000;
    c.dtc_awake_evidence = false;
    c.dtc_job_active = false;
    CN_ASSERT_EQ(wr(&l, &c, t, bt, 2).att_err, CN_ATT_ERR_STATE);
    /* with a read outstanding the state 1 is accepted without evidence */
    c.dtc_job_active = true;
    t += 400;
    CN_ASSERT_EQ(wr(&l, &c, t, bt, 2).att_err, CN_ATT_OK);
    /* boot (0), adapter sleep (5), fault (6) are refused with 0x84 in every case, outstanding read or silent bus included */
    c.dtc_awake_evidence = true;
    const uint8_t bad_states[3] = { 0, 5, 6 };
    for (unsigned i = 0; i < 3u; i++) {
        cn_ctl_limiter_init(&l);
        t += 6000;
        c.adapter_state = bad_states[i];
        CN_ASSERT_EQ(wr(&l, &c, t, bt, 2).att_err, CN_ATT_ERR_STATE);
    }
}

/* 10o safety: adapter state 1 (rest between two batches / car asleep) takes a 0x04 ONLY with a read outstanding or fresh UDS-awake evidence (a positive answer within 60 s);
 * a car without evidence keeps the 0x84, so nothing asks for a batch on a sleeping car. States 0, 5, 6 are 0x84 whatever the evidence. */
static void control_dtc_state1_needs_fresh_awake_evidence_or_an_outstanding_read(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_ctx_t c = ctx_def();
    c.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_DTC_READ;
    c.adapter_state = 1;
    const uint8_t bt[2] = { 0x04, 2 };
    uint32_t t = 300000;
    cn_ctl_limiter_init(&l);
    c.dtc_awake_evidence = true;  c.dtc_job_active = false;                 /* fresh evidence */
    CN_ASSERT_EQ(wr(&l, &c, t, bt, 2).att_err, CN_ATT_OK);
    cn_ctl_limiter_init(&l);
    t += 10000;
    c.dtc_awake_evidence = false; c.dtc_job_active = false;                 /* stale / none: the car may sleep */
    CN_ASSERT_EQ(wr(&l, &c, t, bt, 2).att_err, CN_ATT_ERR_STATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 300, bt, 2).att_err, CN_ATT_ERR_STATE);     /* and stays refused, nothing is queued for the owner */
    cn_ctl_limiter_init(&l);
    t += 10000;
    c.dtc_awake_evidence = false; c.dtc_job_active = true;                  /* a read is outstanding: supersede */
    CN_ASSERT_EQ(wr(&l, &c, t, bt, 2).att_err, CN_ATT_OK);
    for (uint8_t st = 0; st <= 6; st++) {
        if (st == 1u) { continue; }
        c.dtc_awake_evidence = true; c.dtc_job_active = true;
        c.adapter_state = st;
        cn_ctl_limiter_init(&l);
        t += 10000;
        cn_ctl_result_t r = wr(&l, &c, t, bt, 2);
        CN_ASSERT_EQ(r.att_err == CN_ATT_OK, st >= 2u && st <= 4u);
        if (r.att_err != CN_ATT_OK) { CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_STATE); CN_ASSERT_EQ(r.req.op, 0); }
    }
}

/* 10t (investigation of the 0x84 'no session' of the 10s car test 2026-12-16, taps 5 s apart Gateway -> Cluster -> Battery, 12 V 14.7 V, charging 9.8 kW, gate OPEN):
 * every request is ONE batch; when the previous read was answered its batch ended and the core is in state 1 (rest) until a new batch is requested. A 0x04 that finds the
 * rest state with NO read outstanding is refused with 0x84 by the 10r rule (0v.3: no batch is ever started by a fault-code write; the UDS-awake evidence is no permit),
 * at every retry, however long the app waits (3.7 s, 9.5 s in the test). The lock gate is open all the time (car_locked false): it is the state rule, not the lock gate.
 * What works: the same write while a batch runs (state 3), with a read outstanding, or after the app's own [0x01, p] has opened a batch (state 2 / 3). */
static void control_dtc_0x84_in_the_rest_state_between_batches_with_an_open_gate(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    c.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_DTC_READ;
    c.car_locked = false;                                                   /* the gate is open for the whole sequence */
    c.dtc_awake_evidence = false;                                           /* 10r: the glue never sets it */
    const uint8_t gw[2] = { 0x04, 2 }, cl[2] = { 0x04, 1 }, bt[2] = { 0x04, 0 }, prof[2] = { 0x01, 1 };
    uint32_t t = 500000;
    c.adapter_state = 3;                                                    /* a batch runs: the Gateway read is accepted */
    CN_ASSERT_EQ(wr(&l, &c, t, gw, 2).att_err, CN_ATT_OK);
    c.dtc_job_active = true;
    t += 5000;
    c.dtc_job_active = false;                                               /* answered: the read is over, the batch ends, the core rests */
    c.adapter_state = 1;
    CN_ASSERT_EQ(wr(&l, &c, t, cl, 2).att_err, CN_ATT_ERR_STATE);           /* the Cluster tap in the rest phase: 0x84 (nothing is queued) */
    CN_ASSERT_EQ(wr(&l, &c, t + 3700, bt, 2).att_err, CN_ATT_ERR_STATE);    /* retry after 3.7 s: still the rest state */
    CN_ASSERT_EQ(wr(&l, &c, t + 9500, bt, 2).att_err, CN_ATT_ERR_STATE);    /* retry after 9.5 s: still */
    /* the app opens a batch itself: [0x01, 1] is taken (gate open), the core goes 1 -> 2 -> 3 within two ticks, then the 0x04 is accepted, no 0x83 (first 0x04 of this limiter state is
     * 15 s after the accepted one) */
    t += 15000;
    CN_ASSERT_EQ(wr(&l, &c, t, prof, 2).att_err, CN_ATT_OK);
    c.adapter_state = 3;
    CN_ASSERT_EQ(wr(&l, &c, t + 400, bt, 2).att_err, CN_ATT_OK);
    /* the same rest state with the lock gate closed is the 10r gate (also 0x84, a different cause): the 0x01 is refused as well */
    cn_ctl_limiter_init(&l);
    c.adapter_state = 1;
    c.car_locked = true;
    CN_ASSERT_EQ(wr(&l, &c, t + 20000, prof, 2).att_err, CN_ATT_ERR_STATE);
}

/* Battery -> Gateway: the Battery read ENDED (answer delivered, nothing outstanding) and the Gateway is asked before the 5 s are over: 0x83 is the adapter's rule, the
 * refused write does not move the timer, the retry 5 s after the accepted one is accepted. A STOP with nothing outstanding does not clear the spacing (no 0x04/0x05 loop). */
static void control_dtc_after_a_finished_read_keeps_the_spacing_and_retry_works(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    c.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_DTC_READ;
    c.dtc_awake_evidence = true;
    const uint8_t gw[2] = { 0x04, 0 }, bt[2] = { 0x04, 2 }, stop[1] = { 0x05 };
    uint32_t t = 100000;
    CN_ASSERT_EQ(wr(&l, &c, t, bt, 2).att_err, CN_ATT_OK);                  /* Battery accepted at t */
    c.dtc_job_active = false;                                               /* its answer came */
    CN_ASSERT_EQ(wr(&l, &c, t + 1400, gw, 2).att_err, CN_ATT_ERR_RATE);     /* Gateway 1.4 s later: the spacing */
    CN_ASSERT_EQ(wr(&l, &c, t + 2000, stop, 1).att_err, CN_ATT_OK);         /* a STOP with nothing outstanding forgets nothing */
    CN_ASSERT_EQ(wr(&l, &c, t + 3000, gw, 2).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 4900, gw, 2).att_err, CN_ATT_ERR_RATE);     /* a write that arrives 4.9 s after the first (slow link jitter) is early ... */
    CN_ASSERT_EQ(wr(&l, &c, t + 5000, gw, 2).att_err, CN_ATT_OK);           /* ... the retry at 5.0 s counts from the ACCEPTED write, refused ones moved nothing */
    /* after the accepted Gateway the next unit is spaced from the Gateway */
    CN_ASSERT_EQ(wr(&l, &c, t + 8000, bt, 2).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 10100, bt, 2).att_err, CN_ATT_OK);
}

/* the 5 writes/s limit is untouched by the supersede rule: a flood of 0x04 over an outstanding read is stopped by the generic limit */
static void control_dtc_supersede_is_still_bounded_by_the_generic_limits(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    c.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_DTC_READ;
    c.dtc_job_active = true;
    const uint8_t cl[2] = { 0x04, 1 };
    unsigned ok = 0, rate = 0;
    for (unsigned i = 0; i < 12u; i++) {
        cn_ctl_result_t r = wr(&l, &c, 200000u + i * 10u, cl, 2);
        if (r.att_err == CN_ATT_OK) { ok++; } else if (r.att_err == CN_ATT_ERR_RATE) { rate++; }
    }
    CN_ASSERT_EQ(ok, 5u);
    CN_ASSERT_EQ(rate, 7u);
}

static void control_lengths_and_unknown(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    uint32_t t = 1000;
    const uint8_t ops[8] = { 0x01, 0x02, 0x03, 0x10, 0x20, 0x21, 0x22, 0x05 };      /* 10n: 0x05 STOP_JOB, length 1 */
    const uint8_t want[8] = { 2, 1, 1, 3, 1, 1, 1, 1 };
    for (int o = 0; o < 8; o++) {
        for (unsigned n = 0; n <= 9; n++) {
            if (n == want[o]) {
                continue;
            }
            uint8_t b[9];
            memset(b, 0, sizeof b);
            b[0] = ops[o];
            t += 300;                                   /* below the 5/s limit, rejected writes count too */
            cn_ctl_result_t r = wr(&l, &c, t, b, n);
            CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_UNKNOWN);   /* wrong length OR extra byte: rejected */
            CN_ASSERT_EQ(r.req.op, 0);
        }
    }
    /* every other opcode with every length 1..8 */
    for (unsigned op = 0; op < 256; op++) {
        bool known = false;
        for (int o = 0; o < 8; o++) {
            known = known || ops[o] == op;
        }
        if (known) {
            continue;
        }
        for (unsigned n = 1; n <= 8; n++) {
            uint8_t b[8];
            memset(b, 0x5A, sizeof b);
            b[0] = (uint8_t)op;
            t += 300;
            cn_ctl_result_t r = wr(&l, &c, t, b, n);
            CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_UNKNOWN);
            CN_ASSERT_EQ(r.req.op, 0);
        }
    }
    /* empty / NULL / oversize */
    t += 300;
    CN_ASSERT_EQ(wr(&l, &c, t, NULL, 0).att_err, CN_ATT_ERR_UNKNOWN);
    t += 300;
    CN_ASSERT_EQ(wr(&l, &c, t, NULL, 1).att_err, CN_ATT_ERR_UNKNOWN);
    uint8_t big[300];
    memset(big, 0x01, sizeof big);
    t += 300;
    CN_ASSERT_EQ(wr(&l, &c, t, big, sizeof big).att_err, CN_ATT_ERR_UNKNOWN);
    /* the spec forbids CAN/UDS/DID/string commands in any form: first bytes of typical UDS / ISO-TP / OBD
     * payloads are all unknown opcodes (0x22 is CLEAR_FAULT here but only with len 1: a ReadDataByIdentifier
     * shaped write has len 3 and is rejected) */
    const uint8_t uds[3] = { 0x22, 0xF1, 0x90 };
    t += 300;
    CN_ASSERT_EQ(wr(&l, &c, t, uds, 3).att_err, CN_ATT_ERR_UNKNOWN);
    CN_ASSERT_EQ(cn_ctl_parse(NULL, &c, uds, 3, 0).req.op, 0);
}

static void control_rate_limits(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    const uint8_t prof[2] = { 0x01, 1 };
    const uint8_t snap[1] = { 0x02 };
    const uint8_t cell[1] = { 0x03 };
    uint32_t t = 50000;
    /* profile: 1 per second */
    CN_ASSERT_EQ(wr(&l, &c, t, prof, 2).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, t + 500, prof, 2).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 999, prof, 2).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 1000, prof, 2).att_err, CN_ATT_OK);   /* rejected writes did not push the timer */
    /* snapshot (the app's keep-alive): 1 per second (10s; was 2 s). A 2.0 s app timer with jitter (1.9 s) must pass; 0.5 s and 999 ms are refused; its own timer: a 0x03 / 0x04 does not move it */
    t += 10000;
    CN_ASSERT_EQ(wr(&l, &c, t, snap, 1).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, t + 500, snap, 1).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 999, snap, 1).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 1000, snap, 1).att_err, CN_ATT_OK);              /* rejected writes did not push the timer */
    CN_ASSERT_EQ(wr(&l, &c, t + 2900, snap, 1).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, t + 3000, cell, 1).att_err, CN_ATT_OK);              /* a cell chunk between two keep-alives: no refusal of either */
    CN_ASSERT_EQ(wr(&l, &c, t + 3900, snap, 1).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, t + 4900, snap, 1).att_err, CN_ATT_OK);
    t += 5000;
    /* cell block: 1 per 2 s (2026-12-08: one request per chunk of the cell check; was 30 s) */
    t += 20000;
    CN_ASSERT_EQ(wr(&l, &c, t, cell, 1).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, t + 1900, cell, 1).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 1999, cell, 1).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 2000, cell, 1).att_err, CN_ATT_OK);              /* rejected writes did not push the timer */
    CN_ASSERT_EQ(wr(&l, &c, t + 3999, cell, 1).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 4000, cell, 1).att_err, CN_ATT_OK);
    /* a state-rejected cell request does not start the 30 s timer */
    cn_ctl_limiter_init(&l);
    c.adapter_state = 2;
    t += 100000;
    CN_ASSERT_EQ(wr(&l, &c, t, cell, 1).att_err, CN_ATT_ERR_STATE);
    c.adapter_state = 3;
    CN_ASSERT_EQ(wr(&l, &c, t + 300, cell, 1).att_err, CN_ATT_OK);
    /* total: <= 5 writes per second, the 6th is limited even if it would be valid */
    cn_ctl_limiter_init(&l);
    const uint8_t disc[1] = { 0x20 };
    t += 100000;
    for (int i = 0; i < 5; i++) {
        CN_ASSERT_EQ(wr(&l, &c, t + (uint32_t)i * 10u, disc, 1).att_err, CN_ATT_OK);
    }
    CN_ASSERT_EQ(wr(&l, &c, t + 100, disc, 1).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 500, disc, 1).att_err, CN_ATT_ERR_RATE);
    /* the window counts all writes, accepted or not: flooding keeps it closed */
    CN_ASSERT_EQ(wr(&l, &c, t + 1005, disc, 1).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 2100, disc, 1).att_err, CN_ATT_OK);
    /* time wrap (49 days) */
    cn_ctl_limiter_init(&l);
    CN_ASSERT_EQ(wr(&l, &c, 0xFFFFFF00u, prof, 2).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, 0xFFFFFF00u + 500u, prof, 2).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, 0xFFFFFF00u + 1000u, prof, 2).att_err, CN_ATT_OK);
}

static void control_disconnect_on_rejects(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    const uint8_t junk[1] = { 0x77 };
    uint32_t t = 1000;
    for (int i = 0; i < 9; i++) {
        cn_ctl_result_t r = wr(&l, &c, t, junk, 1);
        CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_UNKNOWN);
        CN_ASSERT(!r.disconnect);
        t += 400;
    }
    cn_ctl_result_t r = wr(&l, &c, t, junk, 1);       /* 10th within 3.6 s */
    CN_ASSERT(r.disconnect);
    CN_ASSERT_EQ(r.req.op, 0);
    /* slow rejects (one per 2 s) never reach 10 within 10 s */
    cn_ctl_limiter_init(&l);
    t = 1000;
    for (int i = 0; i < 40; i++) {
        r = wr(&l, &c, t, junk, 1);
        CN_ASSERT(!r.disconnect);
        t += 2000;
    }
    /* a valid write is never a "reject" */
    cn_ctl_limiter_init(&l);
    const uint8_t disc[1] = { 0x20 };
    t = 1000;
    for (int i = 0; i < 20; i++) {
        r = wr(&l, &c, t, disc, 1);
        CN_ASSERT(!r.disconnect);
        t += 300;
    }
}

/* INV-11 (host half): fuzz Control with random opcodes, lengths, bytes and timing. The ONLY output type is
 * cn_ctl_request_t; assert it is always one of the fixed safe requests with in-range arguments, nothing is
 * produced for a rejected write, and the accepted-write rate never exceeds the limits. */
static void inv11_control_fuzz(void)
{
    seed(0xC0FFEEu);
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    uint32_t t = rnd();
    uint32_t n_acc = 0;
    uint32_t window[6];
    uint32_t wn = 0;
    for (int i = 0; i < 200000; i++) {
        cn_ctl_ctx_t c;
        memset(&c, 0, sizeof c);                      /* 10p: the context was partly uninitialised (dtc_* / web_busy read stack garbage) */
        c.adapter_state = (uint8_t)rnd_n(8);
        c.car_state = (uint8_t)rnd_n(8);
        c.mock = rnd_n(2) != 0u;
        c.capabilities = rnd();
        c.dtc_job_active = rnd_n(2) != 0u;
        c.dtc_awake_evidence = rnd_n(2) != 0u;
        uint8_t b[12];
        size_t n = rnd_n(12);
        for (size_t k = 0; k < sizeof b; k++) {
            b[k] = (uint8_t)rnd();
        }
        if (rnd_n(3) != 0u) {                         /* bias towards real opcodes so the accept paths run */
            static const uint8_t ops[8] = { 1, 2, 3, 0x10, 0x20, 0x21, 0x22, 0x24 };
            b[0] = ops[rnd_n(8)];
            if (rnd_n(2) != 0u) {
                static const uint8_t lens[8] = { 2, 1, 1, 3, 1, 1, 1, 2 };
                for (int o = 0; o < 8; o++) {
                    if (ops[o] == b[0]) {
                        n = lens[o];
                    }
                }
            }
            b[1] = (uint8_t)rnd_n(6);
            b[2] = (uint8_t)(1u << rnd_n(4));
        }
        t += rnd_n(3) == 0u ? rnd_n(5000) : rnd_n(300);
        cn_ctl_result_t r = cn_ctl_parse(&l, &c, b, n, t);
        if (r.att_err != CN_ATT_OK) {
            CN_ASSERT(r.att_err >= 0x80u && r.att_err <= 0x84u);
            CN_ASSERT_EQ(r.req.op, 0);
            CN_ASSERT_EQ(r.req.arg0, 0);
            CN_ASSERT_EQ(r.req.arg1, 0);
            continue;
        }
        n_acc++;
        CN_ASSERT(n > 0u);
        CN_ASSERT_EQ(r.req.op, b[0]);
        switch (r.req.op) {
        case CN_CTL_OP_SET_POLL_PROFILE: CN_ASSERT(n == 2u); CN_ASSERT(r.req.arg0 <= 3u); CN_ASSERT_EQ(r.req.arg0, b[1]); break;
        case CN_CTL_OP_REQUEST_SNAPSHOT: CN_ASSERT(n == 1u); break;
        case CN_CTL_OP_REQUEST_CELL_BLOCK:
            CN_ASSERT(n == 1u);
            CN_ASSERT((c.capabilities & CN_CAP_CELL_BLOCK) != 0u);
            CN_ASSERT(c.adapter_state == 3u || c.adapter_state == 4u);
            break;
        case CN_CTL_OP_REQUEST_DTC:
            CN_ASSERT(n == 2u);
            CN_ASSERT((c.capabilities & CN_CAP_DTC_READ) != 0u);
            CN_ASSERT(c.adapter_state == 2u || c.adapter_state == 3u || c.adapter_state == 4u ||
                      (c.adapter_state == 1u && (c.dtc_awake_evidence || c.dtc_job_active)));      /* 10o: state 1 with a read outstanding or fresh UDS evidence */
            CN_ASSERT_EQ(r.req.arg0, b[1]);
            break;
        case CN_CTL_OP_SET_MOCK_SCENARIO:
            CN_ASSERT(n == 3u);
            CN_ASSERT(c.mock);
            CN_ASSERT(r.req.arg0 <= CN_CTL_MAX_SCENARIO);
            CN_ASSERT(r.req.arg1 == 1u || r.req.arg1 == 2u || r.req.arg1 == 4u || r.req.arg1 == 8u);
            break;
        case CN_CTL_OP_REQUEST_DISCONNECT: CN_ASSERT(n == 1u); break;
        case CN_CTL_OP_STOP_JOB: CN_ASSERT(n == 1u); break;
        case CN_CTL_OP_REQUEST_ADAPTER_SLEEP: CN_ASSERT(n == 1u); CN_ASSERT(c.car_state <= 1u); break;
        case CN_CTL_OP_CLEAR_FAULT: CN_ASSERT(n == 1u); CN_ASSERT(c.adapter_state == 6u); break;
        case CN_CTL_OP_SET_WEB:
            CN_ASSERT(n == 2u);
            CN_ASSERT((c.capabilities & CN_CAP_WEB_SWITCH) != 0u);
            CN_ASSERT(r.req.arg0 <= CN_WEB_MODE_ONCE);
            CN_ASSERT_EQ(r.req.arg0, b[1]);
            CN_ASSERT(!(r.req.arg0 == CN_WEB_MODE_OFF && c.web_busy));
            break;
        case CN_CTL_OP_RELEASE_BOND: CN_ASSERT(n == 2u); CN_ASSERT_EQ(b[1], CN_CTL_RELEASE_CONFIRM); break;
        default: CN_ASSERT(false); break;           /* no other request exists */
        }
        /* at most 5 accepted writes inside any 1 s window */
        if (wn < 5u) {
            window[wn++] = t;
        } else {
            CN_ASSERT((uint32_t)(t - window[0]) >= 1000u);     /* the 6th accepted write is >= 1 s after the 1st of the previous five */
            for (uint32_t k = 0; k + 1u < 5u; k++) {
                window[k] = window[k + 1u];
            }
            window[4] = t;
        }
    }
    CN_ASSERT(n_acc > 1000u);                         /* the accept paths were really exercised */
}

/* the output type carries no frame-like data: size check as a tripwire for later edits */
static void inv11_request_type_is_tiny(void)
{
    CN_ASSERT(sizeof(cn_ctl_request_t) == 3u);
}

/* 2026-12-03: Device Info / control context capabilities of a real-polling build */
static void caps_real_poll(void)
{
    CN_ASSERT_EQ(cn_caps_real_poll(false, 0), 0);
    CN_ASSERT_EQ(cn_caps_real_poll(false, 96), 0);                       /* poller down: nothing, not even cells */
    CN_ASSERT_EQ(cn_caps_real_poll(true, 0), CN_CAP_UDS_POLL | CN_CAP_DTC_READ);
    CN_ASSERT_EQ(cn_caps_real_poll(true, 96), CN_CAP_UDS_POLL | CN_CAP_DTC_READ | CN_CAP_CELL_BLOCK);
    CN_ASSERT((cn_caps_real_poll(true, 1) & ~CN_CAP_ALL_DEFINED) == 0u);
    /* 2026-12-08: the chunk capability (0x40) only with a cell job that reads chunks, never without cells or without the poller */
    CN_ASSERT_EQ(CN_CAP_CELL_CHUNKS, 0x40);
    CN_ASSERT_EQ(CN_CAP_ALL_DEFINED, 0xFF);
    CN_ASSERT_EQ(CN_CAP_WEB_SWITCH, 0x80);
    CN_ASSERT_EQ(cn_caps_real_poll_ex(true, 108, true), CN_CAP_UDS_POLL | CN_CAP_DTC_READ | CN_CAP_CELL_BLOCK | CN_CAP_CELL_CHUNKS);
    CN_ASSERT_EQ(cn_caps_real_poll_ex(true, 108, false), cn_caps_real_poll(true, 108));
    CN_ASSERT_EQ(cn_caps_real_poll_ex(true, 0, true), CN_CAP_UDS_POLL | CN_CAP_DTC_READ);
    CN_ASSERT_EQ(cn_caps_real_poll_ex(false, 108, true), 0);
    CN_ASSERT((cn_caps_real_poll_ex(true, 108, true) & ~CN_CAP_ALL_DEFINED) == 0u);
    cn_devinfo_t d;
    memset(&d, 0, sizeof d);
    d.capabilities = 0xFFFFFFFFu;
    uint8_t o[CN_DEVINFO_LEN];
    CN_ASSERT_EQ(cn_devinfo_encode(&d, o), (int)CN_DEVINFO_LEN);
    CN_ASSERT(cn_get_u32(&o[16]) == 0xFFu);                                    /* undefined bits (8..31) are sent as 0, bits 0..7 are defined */
    d.capabilities = CN_CAP_CELL_BLOCK | CN_CAP_CELL_CHUNKS;
    CN_ASSERT_EQ(cn_devinfo_encode(&d, o), (int)CN_DEVINFO_LEN);
    CN_ASSERT(cn_get_u32(&o[16]) == 0x41u);
}

static void control_release_bond(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    const uint8_t rel[2] = { CN_CTL_OP_RELEASE_BOND, CN_CTL_RELEASE_CONFIRM };
    cn_ctl_result_t r = wr(&l, &c, 100000, rel, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_UNKNOWN);          /* without the capability bit the opcode does not exist */
    c.capabilities |= CN_CAP_BOND_RELEASE;
    r = wr(&l, &c, 101000, rel, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.op, CN_CTL_OP_RELEASE_BOND);
    const uint8_t wrong[2] = { CN_CTL_OP_RELEASE_BOND, 0x00 };
    r = wr(&l, &c, 102000, wrong, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_BAD_ARG);          /* the confirmation byte is mandatory */
    CN_ASSERT_EQ(r.req.op, 0);
    const uint8_t one[1] = { CN_CTL_OP_RELEASE_BOND };
    r = wr(&l, &c, 103000, one, 1);
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_UNKNOWN);          /* wrong length */
    const uint8_t three[3] = { CN_CTL_OP_RELEASE_BOND, CN_CTL_RELEASE_CONFIRM, 0 };
    r = wr(&l, &c, 104000, three, 3);
    CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_UNKNOWN);
    CN_ASSERT((CN_CAP_BOND_RELEASE & CN_CAP_ALL_DEFINED) == CN_CAP_BOND_RELEASE);
}

/* 2026-12-09d: Control opcode 0x24 [0x24, mode] (web switch) */
static void control_set_web(void)
{
    cn_ctl_limiter_t l;
    cn_ctl_limiter_init(&l);
    cn_ctl_ctx_t c = ctx_def();
    const uint8_t m0[2] = { CN_CTL_OP_SET_WEB, 0 }, m1[2] = { CN_CTL_OP_SET_WEB, 1 }, m2[2] = { CN_CTL_OP_SET_WEB, 2 }, m3[2] = { CN_CTL_OP_SET_WEB, 3 };
    const uint8_t l1[1] = { CN_CTL_OP_SET_WEB }, l3[3] = { CN_CTL_OP_SET_WEB, 1, 0 };
    uint32_t t = 100000;
    CN_ASSERT_EQ(CN_CTL_OP_SET_WEB, 0x24);
    CN_ASSERT_EQ(wr(&l, &c, t, m1, 2).att_err, CN_ATT_ERR_UNKNOWN);         /* no capability: the opcode does not exist */
    c.capabilities |= CN_CAP_WEB_SWITCH;
    t += 3000;
    cn_ctl_result_t r = wr(&l, &c, t, m0, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.op, CN_CTL_OP_SET_WEB);
    CN_ASSERT_EQ(r.req.arg0, 0);
    t += 2000;
    r = wr(&l, &c, t, m1, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.arg0, 1);
    t += 2000;
    r = wr(&l, &c, t, m2, 2);
    CN_ASSERT_EQ(r.att_err, CN_ATT_OK);
    CN_ASSERT_EQ(r.req.arg0, 2);
    t += 2000;
    CN_ASSERT_EQ(wr(&l, &c, t, m3, 2).att_err, CN_ATT_ERR_BAD_ARG);         /* mode > 2 */
    CN_ASSERT_EQ(wr(&l, &c, t + 10, l1, 1).att_err, CN_ATT_ERR_UNKNOWN);    /* length 1 and 3 */
    CN_ASSERT_EQ(wr(&l, &c, t + 20, l3, 3).att_err, CN_ATT_ERR_UNKNOWN);
    /* 1 per 2 s; rejected writes (bad arg, bad length) do not move the timer */
    t += 5000;
    CN_ASSERT_EQ(wr(&l, &c, t, m1, 2).att_err, CN_ATT_OK);
    CN_ASSERT_EQ(wr(&l, &c, t + 1000, m3, 2).att_err, CN_ATT_ERR_BAD_ARG);
    CN_ASSERT_EQ(wr(&l, &c, t + 1500, m2, 2).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 1999, m0, 2).att_err, CN_ATT_ERR_RATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 2000, m0, 2).att_err, CN_ATT_OK);
    /* web_busy (an upload / OTA session runs): OFF refused with 0x84 and the timer is not started; ON / ONCE stay allowed */
    t += 20000;
    c.web_busy = true;
    CN_ASSERT_EQ(wr(&l, &c, t, m0, 2).att_err, CN_ATT_ERR_STATE);
    CN_ASSERT_EQ(wr(&l, &c, t + 100, m1, 2).att_err, CN_ATT_OK);            /* the refused OFF did not start the 2 s timer */
    CN_ASSERT_EQ(wr(&l, &c, t + 2200, m2, 2).att_err, CN_ATT_OK);
    c.web_busy = false;
    /* the other opcodes are unchanged by the capability, and the web capability does not enable them */
    cn_ctl_limiter_init(&l);
    c.capabilities = CN_CAP_WEB_SWITCH;
    const uint8_t rel[2] = { CN_CTL_OP_RELEASE_BOND, CN_CTL_RELEASE_CONFIRM };
    CN_ASSERT_EQ(wr(&l, &c, t + 10000, rel, 2).att_err, CN_ATT_ERR_UNKNOWN);
    /* the request carries only op / arg: nothing a frame could be built from (INV-11) */
    CN_ASSERT(sizeof(cn_ctl_request_t) == 3u);
}

static void status_web_flags(void)
{
    cn_wire_status_t s;
    memset(&s, 0, sizeof s);
    s.adapter_state = 2; s.can_link = 2; s.car_state = 2;
    uint8_t o[CN_STATUS_LEN];
    bool cl = true;
    s.flags = CN_WIRE_FLAG_WEB_AP_UP;
    CN_ASSERT_EQ(cn_status_encode(&s, o, &cl), 16);
    CN_ASSERT(!cl);
    CN_ASSERT_EQ(o[3], 0x80);
    s.flags = CN_WIRE_FLAG_WEB_OFF;
    (void)cn_status_encode(&s, o, &cl);
    CN_ASSERT_EQ(o[3], 0x40);
    s.flags = (uint8_t)(CN_WIRE_FLAG_WEB_OFF | CN_WIRE_FLAG_WEB_AP_UP | 0x21u);
    (void)cn_status_encode(&s, o, &cl);
    CN_ASSERT_EQ(o[3], 0xE1);
    CN_ASSERT(!cl);
    CN_ASSERT_EQ(CN_PROTO_MINOR, 1);
    CN_ASSERT_EQ(CN_MIN_APP_PROTO_MINOR, 1);
}

const cn_test_case_t cn_suite_codec[] = {
    { "codec_control_set_web", control_set_web },
    { "codec_status_web_flags", status_web_flags },
    { "codec_control_release_bond", control_release_bond },
    { "codec_caps_real_poll", caps_real_poll },
    { "codec_le_helpers", le_helpers },
    { "codec_devinfo_golden", devinfo_golden },
    { "codec_status_golden", status_golden },
    { "codec_status_clamp", status_clamp },
    { "codec_status_property", status_property },
    { "codec_catalogue_integrity", catalogue_integrity },
    { "codec_vdata_golden_spec_example", vdata_golden_spec_example },
    { "inv12_age_from_bus_receive_time", inv12_age_from_bus_receive_time },
    { "inv12_snapshot_while_asleep_is_stale", inv12_snapshot_while_asleep_is_stale },
    { "inv12_clock_and_order_edge_cases", inv12_clock_and_order_edge_cases },
    { "inv12_cached_value_never_restamped", inv12_cached_value_never_restamped },
    { "codec_store_validity_rules", store_validity_rules },
    { "codec_hv_voltage_range", hv_voltage_range },
    { "inv12_vdata_property", vdata_property },
    { "codec_vdata_small_cap_and_args", vdata_small_cap_and_args },
    { "codec_catalogue_rows_of_2026_12_08", catalogue_rows_of_2026_12_08 },
    { "codec_vdata_38_ids_split_into_two_frames_with_more_at_mtu_247", vdata_38_ids_split_into_two_frames_with_more_at_mtu_247 },
    { "codec_cell_golden", cell_golden },
    { "codec_cell_edge_and_property", cell_edge_and_property },
    { "codec_cell_108_cells_in_7_pages_and_the_chunk_trailer", cell_108_cells_in_7_pages_and_the_chunk_trailer },
    { "codec_control_opcodes", control_opcodes },
    { "codec_control_lock_gate_refuses_requests_with_0x84", control_lock_gate_refuses_requests_with_0x84 },
    { "codec_control_state_and_mock_rules", control_state_and_mock_rules },
    { "codec_control_stop_job_and_dtc_state", control_stop_job_and_dtc_state },
    { "codec_control_dtc_rapid_three_taps_every_write_is_accepted", control_dtc_rapid_three_taps_every_write_is_accepted },
    { "codec_control_dtc_one_second_switch_and_rest_state", control_dtc_one_second_switch_and_rest_state },
    { "codec_control_dtc_state1_needs_fresh_awake_evidence_or_an_outstanding_read", control_dtc_state1_needs_fresh_awake_evidence_or_an_outstanding_read },
    { "codec_control_dtc_0x84_in_the_rest_state_between_batches_with_an_open_gate", control_dtc_0x84_in_the_rest_state_between_batches_with_an_open_gate },
    { "codec_control_dtc_after_a_finished_read_keeps_the_spacing_and_retry_works", control_dtc_after_a_finished_read_keeps_the_spacing_and_retry_works },
    { "codec_control_dtc_supersede_is_still_bounded_by_the_generic_limits", control_dtc_supersede_is_still_bounded_by_the_generic_limits },
    { "codec_control_lengths_and_unknown", control_lengths_and_unknown },
    { "codec_control_rate_limits", control_rate_limits },
    { "codec_control_disconnect_on_rejects", control_disconnect_on_rejects },
    { "codec_control_off_is_always_accepted", control_off_is_always_accepted },
    { "inv11_control_fuzz", inv11_control_fuzz },
    { "inv11_request_type_is_tiny", inv11_request_type_is_tiny },
};
const size_t cn_suite_codec_n = sizeof cn_suite_codec / sizeof cn_suite_codec[0];

#ifdef CN_TEST_USE_STDIO
#include <stdio.h>
static void out(const char *s) { fputs(s, stdout); }
int main(int argc, char **argv)
{
    const cn_test_case_t *suites[] = { cn_suite_codec };
    size_t counts[] = { cn_suite_codec_n };
    cn_test_set_out(out);
    return cn_test_run(suites, counts, 1, argc > 1 ? argv[1] : NULL) == 0 ? 0 : 1;
}
#endif
