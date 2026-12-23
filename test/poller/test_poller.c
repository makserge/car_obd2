/* SPDX-License-Identifier: Apache-2.0
 * Host tests of components/cn_poller: DID table + decoder + CSV loader, full scenario runs against the
 * mock CAN HAL with a scripted ISO-TP ECU, error injection, cell block, fuzz / property tests.
 * Built only by test/poller/run.sh (not part of the existing runner). All ids are MOCK values. */
#include <stdio.h>
#include <string.h>

#include "cn_test.h"
#include "penv.h"
#include "cn_webjob.h"
#include "cn_codec.h"

static penv_t E;      /* large: static */

static uint32_t g_rng = 0xC0FFEE11u;
static uint32_t rnd(void)
{
    uint32_t x = g_rng;
    x ^= x << 13;
    x ^= x >> 17;
    x ^= x << 5;
    g_rng = x;
    return x;
}

static bool drive_ready(penv_t *e)
{
    penv_init(e, &cn_poller_mock_dtab, NULL);
    return e->init_rc == CN_POLLER_OK && penv_to_polling(e, CN_PROFILE_DRIVING);
}

static uint32_t sig_u16(const penv_t *e, uint8_t id) { return cn_get_u16(e->store.e[id].val); }

static void inject_frame(penv_t *e, const cn_can_frame_t *f)
{
    cn_mock_t *m = &e->mock;
    if (m->q_n < CN_MOCK_QSIZE) {
        m->q[m->q_tail] = *f;
        m->q_tail = (uint8_t)((m->q_tail + 1u) % CN_MOCK_QSIZE);
        m->q_n++;
    }
}

/* ====================== DID table ====================== */

static void dtab_mock_validates(void)
{
    CN_ASSERT_EQ(cn_dtab_validate(&cn_poller_mock_dtab, true), CN_DTAB_OK);
    CN_ASSERT_EQ(cn_dtab_validate(&cn_poller_mock_dtab, false), CN_DTAB_ERR_MOCK);
    cn_did_t core[CN_MAX_DIDS];
    cn_tables_t t;
    CN_ASSERT_EQ(cn_dtab_make_core(&cn_poller_mock_dtab, core, &t), 0);
    CN_ASSERT_EQ(t.n_dids, CN_PM_N_DIDS);
}

static void dtab_tbm_never_pollable(void)
{
    static cn_dtab_did_t dids[CN_PM_N_DIDS];
    memcpy(dids, cn_poller_mock_dtab.dids, sizeof dids);
    dids[3].prov = (uint8_t)CN_PROV_TBM;
    cn_dtab_t t = cn_poller_mock_dtab;
    t.dids = dids;
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_TBM);
    dids[3].prov = 0;     /* a forgotten field is TBM too */
    CN_ASSERT(cn_dtab_validate(&t, true) != CN_DTAB_OK);
    memcpy(dids, cn_poller_mock_dtab.dids, sizeof dids);
    t.ecu_prov[0] = (uint8_t)CN_PROV_TBM;
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_TBM);
}

static void dtab_rejects_bad_tables(void)
{
    static cn_dtab_did_t dids[CN_PM_N_DIDS];
    cn_dtab_t t = cn_poller_mock_dtab;
    t.dids = dids;
    memcpy(dids, cn_poller_mock_dtab.dids, sizeof dids);
    dids[2].interval_ms[CN_PL_DRIVE] = 50;
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_INTERVAL);
    memcpy(dids, cn_poller_mock_dtab.dids, sizeof dids);
    dids[3].did = dids[2].did;
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_DID);
    memcpy(dids, cn_poller_mock_dtab.dids, sizeof dids);
    dids[CN_PM_CHARGE].interval_ms[CN_PL_CHG] = 0;      /* state DID not polled in a profile */
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_STATE_DID);
    memcpy(dids, cn_poller_mock_dtab.dids, sizeof dids);
    for (unsigned i = 0; i < CN_PM_CELL0; i++) {
        dids[i].interval_ms[CN_PL_DRIVE] = 100;     /* far above the gate's 10/s */
    }
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_LOAD);
    memcpy(dids, cn_poller_mock_dtab.dids, sizeof dids);
    dids[4].flags |= CN_DIDF_EXT_SESSION;
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_EXT_SESSION);
    CN_ASSERT(cn_dtab_validate(NULL, true) != CN_DTAB_OK);
}

/* ====================== REAL car table (main/real_dtab.c, WP1) ====================== */

extern const cn_dtab_t cn_real_dtab;       /* main/real_dtab.c: measured on the owner's VW ID car, 2026-12-02 */

/* An ISO-TP payload as the car sent it (62 | DID | data) through the decode rule of the signal's row. */
static cn_dec_t real_decode(uint8_t sig_id, const uint8_t *pl, size_t n, int64_t *raw)
{
    for (uint8_t i = 0; i < cn_real_dtab.n_sigs; i++) {
        const cn_dtab_sig_t *g = &cn_real_dtab.sigs[i];
        if (g->sig_id != sig_id) {
            continue;
        }
        const cn_dtab_did_t *d = &cn_real_dtab.dids[g->did_idx];
        CN_ASSERT(n >= 3u && pl[0] == 0x62u);                                      /* positive answer to service 0x22 */
        CN_ASSERT_EQ((uint32_t)((pl[1] << 8) | pl[2]), (uint32_t)d->did);          /* the DID echo is the row's DID */
        return cn_dtab_decode(&g->rule, pl + 3, n - 3u, raw);
    }
    CN_ASSERT(false);
    return CN_DEC_BAD_RULE;
}

/* 2026-12-10k (tab audit): every signal the web page / app lists has a source on the real car (a DID row, or it is derived / local), and the four signals
 * the real car cannot give (CELL_T_MIN 0x0B, CELL_T_MAX 0x0C, CHARGE_STATE 0x13, DRIVE_STATE 0x18) have no row: they are not listed any more. */
static void real_dtab_every_listed_signal_has_a_source(void)
{
    static const uint8_t listed[34] = { 0x01, 0x02, 0x05, 0x14, 0x06, 0x07, 0x0D, 0x0E, 0x11, 0x12, 0x10, 0x15, 0x08, 0x09, 0x0A, 0x03, 0x04, 0x0F, 0x16, 0x17, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26 };   /* = the ids of GET /api/values (test_web.c web_values_ids_are_the_contract_list) */
    static const uint8_t derived[] = { 0x05, 0x0A, 0x14, 0x0F, 0x19 };    /* HV_POWER, CELL_V_DELTA, CHARGE_POWER (derived), V12_ADAPTER (local), CELL_COUNT (cell job) */
    for (unsigned i = 0; i < sizeof listed; i++) {
        bool der = false;
        for (unsigned k = 0; k < sizeof derived; k++) {
            der = der || derived[k] == listed[i];
        }
        CN_ASSERT(der || cn_dtab_find_did_by_signal(&cn_real_dtab, listed[i]) >= 0);
    }
    static const uint8_t dead[4] = { 0x0B, 0x0C, 0x13, 0x18 };
    for (unsigned i = 0; i < sizeof dead; i++) {
        CN_ASSERT(cn_dtab_find_did_by_signal(&cn_real_dtab, dead[i]) < 0);
        for (unsigned k = 0; k < sizeof listed; k++) {
            CN_ASSERT(listed[k] != dead[i]);
        }
    }
}

static void real_dtab_decodes_the_captured_car_frames(void)
{
    int64_t v = 0;
    /* 17FE007B#04 62 02 8C 7A  ->  122 * 0.4425 - 6.1947 = 47.79 %  ->  codec raw 478 (0.1 %); the dashboard showed 47 % */
    const uint8_t soc[] = { 0x62, 0x02, 0x8C, 0x7A };
    CN_ASSERT_EQ(real_decode(0x01, soc, sizeof soc, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 478);
    /* 17FE0076#06 62 29 5A 00 F9 2D  ->  0x00F92D = 63789 km  ->  codec raw 637890 (0.1 km); the dashboard agreed */
    const uint8_t odo[] = { 0x62, 0x29, 0x5A, 0x00, 0xF9, 0x2D };
    CN_ASSERT_EQ(real_decode(0x10, odo, sizeof odo, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 637890);
    /* 77A#10 0A 62 2A B6 00 89 00 + 77A#21 89 00 00 00 (10 byte payload)  ->  (B5 * 256) + B6 = 137 km (dash 139 km a bit later) */
    const uint8_t rng[] = { 0x62, 0x2A, 0xB6, 0x00, 0x89, 0x00, 0x89, 0x00, 0x00, 0x00 };
    CN_ASSERT_EQ(real_decode(0x15, rng, sizeof rng, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 137);
    /* the first frame alone (earlier read, before the flow control) is too short for the rule: never a half value */
    const uint8_t ff[] = { 0x62, 0x2A, 0xB6, 0x00, 0x86, 0x00 };
    CN_ASSERT_EQ(real_decode(0x15, ff, sizeof ff, &v), CN_DEC_SHORT);
    /* the rsp_len of every verified row is exactly the number of data bytes of the captured answer */
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.dids[0].rsp_len, (uint32_t)(sizeof soc - 3u));
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.dids[1].rsp_len, (uint32_t)(sizeof odo - 3u));
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.dids[2].rsp_len, (uint32_t)(sizeof rng - 3u));
    /* 2026-12-08, lengths seen in the Car Scanner session: 1E3D answers 5 data bytes, 2AF7 answers 23 (a wrong rsp_len makes every answer malformed) */
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.dids[4].did, 0x1E3Du);
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.dids[4].rsp_len, 5u);
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.dids[12].did, 0x2AF7u);
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.dids[12].rsp_len, 23u);
    /* SOC rule edges: 0 % and 100 % of the byte range stay close to the fork's float formula (error below 0.1 %) */
    const uint8_t s0[] = { 0x62, 0x02, 0x8C, 0xE1 };      /* 225 * 0.4425 - 6.1947 = 93.37 % */
    CN_ASSERT_EQ(real_decode(0x01, s0, sizeof s0, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 934);                         /* 225 * 4.425 = 995.6 -> 996 - 62 = 934 */
}

/* 2026-12-04 rows (open-source DIDs, NOT captured on the owner's car): synthetic frames built from the sources' formulas */
static void real_dtab_new_rows_decode_the_documented_formulas(void)
{
    int64_t v = 0;
    /* HV voltage: 05A6 = 1446 -> 361.5 V (id3esp32obd2 log) -> raw 3615 (0.1 V) */
    const uint8_t hv[] = { 0x62, 0x1E, 0x3B, 0x05, 0xA6 };
    CN_ASSERT_EQ(real_decode(0x03, hv, sizeof hv, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 3615);
    /* HV current, sign A (2026-12-08): raw 150000 = 0 A; below it = charging = NEGATIVE, above it = discharging = POSITIVE -> raw 0.1 A */
    const uint8_t i0[] = { 0x62, 0x1E, 0x3D, 0x00, 0x02, 0x49, 0xF0 };
    CN_ASSERT_EQ(real_decode(0x04, i0, sizeof i0, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 0);
    const uint8_t ic[] = { 0x62, 0x1E, 0x3D, 0x00, 0x02, 0x45, 0xC8 };     /* 148936 */
    CN_ASSERT_EQ(real_decode(0x04, ic, sizeof ic, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 106);                                         /* -(148936 - 150000) / 10 = +106.4 -> 106: 148936 is BELOW 150000, so + = out of the pack */
    const uint8_t id[] = { 0x62, 0x1E, 0x3D, 0x00, 0x02, 0x5C, 0x2E };     /* 154670 */
    CN_ASSERT_EQ(real_decode(0x04, id, sizeof id, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, -467);                                        /* 154670 is above 150000: -467 */
    /* the car's real answer while AC charging (Car Scanner session via WiCAN): 5 data bytes, 00 02 4C D8 = 150744 -> -7.4 A on the pack side */
    const uint8_t ir[] = { 0x62, 0x1E, 0x3D, 0x00, 0x02, 0x4C, 0xD8, 0x00 };
    CN_ASSERT_EQ(real_decode(0x04, ir, sizeof ir, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, -74);
    /* speed 87 km/h -> 0.01 km/h raw 8700 */
    const uint8_t sp[] = { 0x62, 0xF4, 0x0D, 0x57 };
    CN_ASSERT_EQ(real_decode(0x11, sp, sizeof sp, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 8700);
    /* outside temperature: B = 0x4A = 74 -> 74/2 - 50 = -13 degC -> raw -130; B = 0x74 -> 8 degC -> 80 */
    const uint8_t t1[] = { 0x62, 0x26, 0x09, 0x4A };
    CN_ASSERT_EQ(real_decode(0x12, t1, sizeof t1, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, -130);
    const uint8_t t2[] = { 0x62, 0x26, 0x09, 0x74 };
    CN_ASSERT_EQ(real_decode(0x12, t2, sizeof t2, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 80);
    /* energy counters: 16 data bytes; charged = u32 at offset 8, discharged = signed u32 at offset 12.
     * charged 858307 -> 100.00 kWh -> 100000 Wh; discharged -429154 -> 50.0 kWh -> 50000 Wh (the sign is dropped by the rule) */
    uint8_t en[3 + 16] = { 0x62, 0x1E, 0x32 };
    uint32_t cin = 858307u, cout = (uint32_t)(-429154);
    for (int k = 0; k < 4; k++) {
        en[3 + 8 + k] = (uint8_t)(cin >> (24 - 8 * k));
        en[3 + 12 + k] = (uint8_t)(cout >> (24 - 8 * k));
    }
    CN_ASSERT_EQ(real_decode(0x16, en, sizeof en, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 100000);
    CN_ASSERT_EQ(real_decode(0x17, en, sizeof en, &v), CN_DEC_OK);
    CN_ASSERT_EQ((int32_t)v, 50000);
    /* a too short answer never gives a half value */
    CN_ASSERT_EQ(real_decode(0x17, en, 3u + 14u, &v), CN_DEC_SHORT);
    /* every new row is read alone, on the BMS or the climate ECU, with a request spacing of at least 1 s per DID */
    for (uint8_t i = 3; i < 8; i++) {
        CN_ASSERT((cn_real_dtab.dids[i].flags & CN_DIDF_NO_BATCH) != 0u);
        CN_ASSERT(cn_real_dtab.dids[i].interval_ms[0] >= 1000u);
    }
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.ecus[3].req_id, 0x746u);
}

/* ====================== 2026-12-08: the rows 13..21, ECU 4 and the new rules, pinned with the REAL frames of the owner's car ====================== */

/* data bytes of an answer (62 <did> <data>) through the rule of the signal, then the judgement of the store (the row's own plausibility range,
 * then the catalogue range): the codec raw value, or -1000000 for NA / INVALID, so a wrong rule can never hide behind a valid-looking number */
static int64_t real_value(uint8_t sig_id, uint16_t did, const uint8_t *data, size_t n)
{
    uint8_t pl[3 + 32];
    CN_ASSERT(n <= 32u);
    pl[0] = 0x62u;
    pl[1] = (uint8_t)(did >> 8);
    pl[2] = (uint8_t)(did & 0xFFu);
    memcpy(&pl[3], data, n);
    int64_t raw = 0;
    if (real_decode(sig_id, pl, 3u + n, &raw) != CN_DEC_OK) {
        return -1000000;
    }
    for (uint8_t i = 0; i < cn_real_dtab.n_sigs; i++) {
        const cn_dtab_sig_t *g = &cn_real_dtab.sigs[i];
        if (g->sig_id == sig_id) {
            if (g->has_range && (raw < g->min_raw || raw > g->max_raw)) {
                return -1000000;
            }
            /* the length of every sample is the row's rsp_len */
            CN_ASSERT_EQ((uint32_t)cn_real_dtab.dids[g->did_idx].rsp_len, (uint32_t)n);
            CN_ASSERT_EQ((uint32_t)cn_real_dtab.dids[g->did_idx].did, (uint32_t)did);
        }
    }
    cn_sigstore_t st;
    cn_sigstore_init(&st);
    (void)cn_sigstore_update(&st, sig_id, raw, CN_SRC_UDS, 1);
    return st.e[sig_id].state == CN_Q_VALID ? raw : -1000000;
}

static void real_dtab_new_rows_decode_the_pinned_raw_frames_of_2026_12_08(void)
{
    /* 710 / 2AB8: u32 x 25 Wh = energy content (kWh x 100); 8 data bytes */
    const uint8_t e1[] = { 0x00, 0x00, 0x05, 0x2B, 0x00, 0x00, 0x00, 0x00 };
    const uint8_t e2[] = { 0x00, 0x00, 0x05, 0x24, 0x00, 0x00, 0x00, 0x00 };
    CN_ASSERT_EQ(real_value(0x1A, 0x2AB8, e1, sizeof e1), 3308);                /* 33.08 kWh (0x52B x 25 Wh = 33075 Wh) */
    CN_ASSERT_EQ(real_value(0x1A, 0x2AB8, e2, sizeof e2), 3290);
    /* BMS / 1E1B: u16 x 0.2 A = charge current limit (0.1 A) */
    const uint8_t l1[] = { 0x02, 0x44 }, l2[] = { 0x00, 0x4D };
    CN_ASSERT_EQ(real_value(0x1B, 0x1E1B, l1, sizeof l1), 1160);                /* 116.0 A */
    CN_ASSERT_EQ(real_value(0x1B, 0x1E1B, l2, sizeof l2), 154);                 /* 15.4 A */
    /* 10m: the raw words seen on the car in the 10i / 10k / 10l tests: 0x0048 = 14.4 A, 0x003F = 12.6 A, 0x037E = 178.8 A (a real BMS limit, same scale) */
    const uint8_t l3[] = { 0x00, 0x48 }, l4[] = { 0x00, 0x3F }, l5[] = { 0x03, 0x7E };
    CN_ASSERT_EQ(real_value(0x1B, 0x1E1B, l3, sizeof l3), 144);
    CN_ASSERT_EQ(real_value(0x1B, 0x1E1B, l4, sizeof l4), 126);
    CN_ASSERT_EQ(real_value(0x1B, 0x1E1B, l5, sizeof l5), 1788);
    /* 10m: the sane range is 0..300 A: 0x05DC = 300.0 A is stored, 0x05DD (300.2 A), 0x2000 and 0xFFFF are counted but never stored */
    const uint8_t lmax[] = { 0x05, 0xDC }, lbad1[] = { 0x05, 0xDD }, lbad2[] = { 0x20, 0x00 }, lbad3[] = { 0xFF, 0xFF };
    CN_ASSERT_EQ(real_value(0x1B, 0x1E1B, lmax, sizeof lmax), 3000);
    CN_ASSERT_EQ(real_value(0x1B, 0x1E1B, lbad1, sizeof lbad1), -1000000);
    CN_ASSERT_EQ(real_value(0x1B, 0x1E1B, lbad2, sizeof lbad2), -1000000);
    CN_ASSERT_EQ(real_value(0x1B, 0x1E1B, lbad3, sizeof lbad3), -1000000);
    {
        cn_sigstore_t st;
        cn_sigstore_init(&st);
        CN_ASSERT_EQ(cn_sigstore_update(&st, 0x1B, 3002, CN_SRC_UDS, 1), CN_CODEC_OK);
        CN_ASSERT_EQ(st.e[0x1B].state, CN_Q_INVALID);       /* judged impossible; the poller (decode path, 10l) counts it and restores the previous entry */
        CN_ASSERT_EQ(cn_sigstore_update(&st, 0x1B, 3000, CN_SRC_UDS, 2), CN_CODEC_OK);
        CN_ASSERT_EQ(st.e[0x1B].state, CN_Q_VALID);
    }
    /* 710 / 2AF7, 23 bytes: 2BD0 | 000000B8 | 15 | 5B | 28 2A 27 25 | 000094B3 | 00008DC0 | 64 | 4D31 */
    uint8_t b12[23] = { 0x2B, 0xD0, 0x00, 0x00, 0x00, 0xB8, 0x15, 0x5B, 0x28, 0x2A, 0x27, 0x25, 0x00, 0x00, 0x94, 0xB3,
                        0x00, 0x00, 0x8D, 0xC0, 0x64, 0x4D, 0x31 };
    CN_ASSERT_EQ(real_value(0x0D, 0x2AF7, b12, sizeof b12), 15216);             /* unchanged rule: 0x2BD0 + 4000 mV */
    CN_ASSERT_EQ(real_value(0x0E, 0x2AF7, b12, sizeof b12), 91);                /* unchanged rule: byte 7 */
    CN_ASSERT_EQ(real_value(0x1C, 0x2AF7, b12, sizeof b12), 18);                /* signed u32 mA / 10: 0xB8 = 184 mA -> 0.18 A */
    CN_ASSERT_EQ(real_value(0x20, 0x2AF7, b12, sizeof b12), 0);                 /* 0x28 - 40 = 0 degC */
    const uint8_t cur_neg[4] = { 0xFF, 0xFF, 0xDB, 0xF0 }, cur_pos[4] = { 0x00, 0x00, 0x0B, 0xE8 };
    memcpy(&b12[2], cur_neg, 4);
    CN_ASSERT_EQ(real_value(0x1C, 0x2AF7, b12, sizeof b12), -923);              /* -9.232 A at the start of the charge */
    memcpy(&b12[2], cur_pos, 4);
    CN_ASSERT_EQ(real_value(0x1C, 0x2AF7, b12, sizeof b12), 305);               /* +3.048 A later */
    b12[8] = 0x2Au;                                                             /* 42 - 40 = 2 degC */
    CN_ASSERT_EQ(real_value(0x20, 0x2AF7, b12, sizeof b12), 20);
    /* BMS / 1E2C, 1E2D: u16 x 0.01 % = highest / lowest cell SOC, then the cell number (41 / 33, not stored) */
    const uint8_t s1[] = { 0x1A, 0x13, 0x00, 0x29 }, s2[] = { 0x19, 0xA1, 0x00, 0x21 };
    CN_ASSERT_EQ(real_value(0x1D, 0x1E2C, s1, sizeof s1), 6675);
    CN_ASSERT_EQ(real_value(0x1E, 0x1E2D, s2, sizeof s2), 6561);
    /* 710 / 2AB2: u16 x 50 Wh = maximum energy (kWh x 100), then an unknown u16 */
    const uint8_t m1[] = { 0x04, 0x1F, 0x04, 0x00 };
    CN_ASSERT_EQ(real_value(0x1F, 0x2AB2, m1, sizeof m1), 5275);                /* 52.75 kWh */
    /* BMS / 1E34 (lowest cell) and 1E33 (highest cell): the second u16 is the cell number. NOTE (change spec finding 12): the decode file prints
     * 3.8434 / 3.8553 V and "cell 35" for these samples, but by its own formula (u16 / 4096) 3D85 is 3.8450 V, 3DB2 is 3.8560 V and 000E is
     * cell 14. The BYTES are pinned here, not the printed volts; the next car capture confirms the numbers. */
    const uint8_t lo[] = { 0x3D, 0x85, 0x00, 0x22 }, hi[] = { 0x3D, 0xB2, 0x00, 0x0E };
    CN_ASSERT_EQ(real_value(0x21, 0x1E34, lo, sizeof lo), 34);
    CN_ASSERT_EQ(real_value(0x22, 0x1E33, hi, sizeof hi), 14);
    CN_ASSERT_EQ(real_value(0x08, 0x1E34, lo, sizeof lo), 3845);                /* unchanged rule: u16 x 125 / 512 */
    CN_ASSERT_EQ(real_value(0x09, 0x1E33, hi, sizeof hi), 3856);
    /* a cell number outside 1..108 is never a value (the row's range): 0, 109 and 256 */
    const uint8_t n0[] = { 0x3D, 0x85, 0x00, 0x00 }, n109[] = { 0x3D, 0x85, 0x00, 0x6D }, n108[] = { 0x3D, 0x85, 0x00, 0x6C },
                  n256[] = { 0x3D, 0x85, 0x01, 0x00 };
    CN_ASSERT_EQ(real_value(0x21, 0x1E34, n0, sizeof n0), -1000000);
    CN_ASSERT_EQ(real_value(0x21, 0x1E34, n109, sizeof n109), -1000000);
    CN_ASSERT_EQ(real_value(0x21, 0x1E34, n108, sizeof n108), 108);
    CN_ASSERT_EQ(real_value(0x21, 0x1E34, n256, sizeof n256), -1000000);        /* 256 does not fit U8 */
    /* OBC 744 / 1DDA: u16 at byte 1 minus 55.0 degC = socket temperature (0.1 degC); byte 0 and bytes 3..4 are not used */
    const uint8_t k1[] = { 0x46, 0x03, 0x52, 0x04, 0x48 }, k2[] = { 0x8E, 0x03, 0x52, 0x04, 0x47 };
    CN_ASSERT_EQ(real_value(0x23, 0x1DDA, k1, sizeof k1), 300);
    CN_ASSERT_EQ(real_value(0x23, 0x1DDA, k2, sizeof k2), 300);
    /* OBC 744 / 1525 cable proximity (mV), 103D DC current (0.1 A), 1DA7 output voltage (0.1 V) */
    const uint8_t p1[] = { 0x12, 0x30 }, p2[] = { 0x07, 0x92 };
    CN_ASSERT_EQ(real_value(0x24, 0x1525, p1, sizeof p1), 4656);                /* idle */
    CN_ASSERT_EQ(real_value(0x24, 0x1525, p2, sizeof p2), 1938);                /* cable plugged */
    const uint8_t c1[] = { 0x00, 0xA3 }, c0[] = { 0x00, 0x00 };
    CN_ASSERT_EQ(real_value(0x25, 0x103D, c1, sizeof c1), 163);
    CN_ASSERT_EQ(real_value(0x25, 0x103D, c0, sizeof c0), 0);
    const uint8_t v1[] = { 0x10, 0x10 }, v2[] = { 0x10, 0x55 };
    CN_ASSERT_EQ(real_value(0x26, 0x1DA7, v1, sizeof v1), 4112);
    CN_ASSERT_EQ(real_value(0x26, 0x1DA7, v2, sizeof v2), 4181);
    /* unchanged rules checked against the new frames */
    const uint8_t t_max[] = { 0x00, 0x80, 0x00, 0x09 }, t_min[] = { 0x00, 0x38, 0x00, 0x10 };
    CN_ASSERT_EQ(real_value(0x07, 0x1E0E, t_max, sizeof t_max), 20);            /* 128 / 64 = 2.0 degC */
    CN_ASSERT_EQ(real_value(0x06, 0x1E0F, t_min, sizeof t_min), 9);             /* 56 / 64 = 0.875 -> 0.9 degC */
    const uint8_t rg[] = { 0x00, 0xCB, 0x00, 0xCB, 0x00, 0x00, 0x00 };
    CN_ASSERT_EQ(real_value(0x15, 0x2AB6, rg, sizeof rg), 203);
    const uint8_t hc[] = { 0x00, 0x02, 0x49, 0xB0, 0x2A };
    /* NOTE (change spec B.3 says "-> 0"): 00 02 49 B0 is 149936, not 150000 (that is 00 02 49 F0), so the unchanged rule gives
     * 15000 - 14993.6 = 6 = +0.6 A (the decode file says "idle 0.5 A"). The rule is unchanged; the bytes are pinned with what they decode to. */
    CN_ASSERT_EQ(real_value(0x04, 0x1E3D, hc, sizeof hc), 6);
    const uint8_t hz[] = { 0x00, 0x02, 0x49, 0xF0, 0x2A };
    CN_ASSERT_EQ(real_value(0x04, 0x1E3D, hz, sizeof hz), 0);                   /* 150000 = 0 A */
}

static void real_dtab_table_of_2026_12_08_is_the_spec_table(void)
{
    static const struct { uint16_t did; uint8_t ecu, len; uint32_t iv[3]; } k[22] = {
        { 0x028C, 0, 1, { 10000, 5000, 10000 } }, { 0x295A, 1, 3, { 60000, 60000, 0 } }, { 0x2AB6, 2, 7, { 30000, 30000, 0 } },
        { 0x1E3B, 0, 2, { 5000, 0, 5000 } }, { 0x1E3D, 0, 5, { 5000, 0, 5000 } }, { 0xF40D, 0, 1, { 10000, 5000, 10000 } },
        { 0x2609, 3, 1, { 30000, 60000, 0 } }, { 0x1E32, 0, 16, { 60000, 0, 0 } }, { 0x1E0E, 0, 4, { 10000, 60000, 60000 } },
        { 0x1E0F, 0, 4, { 10000, 60000, 60000 } }, { 0x1E33, 0, 4, { 10000, 0, 0 } }, { 0x1E34, 0, 4, { 10000, 0, 0 } },
        { 0x2AF7, 2, 23, { 30000, 0, 0 } },
        { 0x2AB8, 2, 8, { 10000, 10000, 10000 } }, { 0x1E1B, 0, 2, { 0, 0, 10000 } }, { 0x1E2C, 0, 4, { 600000, 0, 0 } },
        { 0x1E2D, 0, 4, { 600000, 0, 0 } }, { 0x2AB2, 2, 4, { 600000, 0, 0 } }, { 0x1DDA, 4, 5, { 0, 0, 30000 } },
        { 0x1525, 4, 2, { 0, 0, 30000 } }, { 0x103D, 4, 2, { 0, 0, 30000 } }, { 0x1DA7, 4, 2, { 0, 0, 30000 } },
    };
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.n_dids, 22u);
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.n_sigs, 29u);
    CN_ASSERT_EQ((uint32_t)cn_real_dtab.n_ecus, 5u);
    for (unsigned i = 0; i < 22u; i++) {
        const cn_dtab_did_t *d = &cn_real_dtab.dids[i];
        CN_ASSERT_EQ((uint32_t)d->did, (uint32_t)k[i].did);
        CN_ASSERT_EQ((uint32_t)d->ecu, (uint32_t)k[i].ecu);
        CN_ASSERT_EQ((uint32_t)d->rsp_len, (uint32_t)k[i].len);
        CN_ASSERT_EQ(d->prov, (uint8_t)CN_PROV_VERIFIED);
        for (unsigned c = 0; c < 3u; c++) {
            CN_ASSERT_EQ(d->interval_ms[c], k[i].iv[c]);
        }
        if (i >= 13u) {
            CN_ASSERT((d->flags & CN_DIDF_NO_BATCH) != 0u);                      /* every new row is read alone */
        }
    }
    /* ECU 4 = OBC, 11 bit, physical ids, verified; the old ones unchanged */
    CN_ASSERT_EQ(cn_real_dtab.ecus[4].req_id, 0x744u);
    CN_ASSERT_EQ(cn_real_dtab.ecus[4].resp_id, 0x7AEu);
    CN_ASSERT(!cn_real_dtab.ecus[4].ext);
    CN_ASSERT_EQ(cn_real_dtab.ecu_prov[4], (uint8_t)CN_PROV_VERIFIED);
    CN_ASSERT_EQ(cn_real_dtab.ecus[2].req_id, 0x710u);
    CN_ASSERT_EQ(cn_real_dtab.ecus[0].req_id, 0x17FC007Bu);
    /* the signals: every new one points at its row; CHARGE_POWER is derived, never read */
    static const struct { uint8_t sig, did_idx; } ns[13] = {
        { 0x1A, 13 }, { 0x1B, 14 }, { 0x1C, 12 }, { 0x20, 12 }, { 0x1D, 15 }, { 0x1E, 16 }, { 0x1F, 17 }, { 0x21, 11 }, { 0x22, 10 },
        { 0x23, 18 }, { 0x24, 19 }, { 0x25, 20 }, { 0x26, 21 },
    };
    for (unsigned i = 0; i < 13u; i++) {
        CN_ASSERT_EQ(cn_dtab_find_did_by_signal(&cn_real_dtab, ns[i].sig), (int)ns[i].did_idx);
    }
    CN_ASSERT_EQ(cn_dtab_find_did_by_signal(&cn_real_dtab, 0x14), -1);
    CN_ASSERT_EQ(cn_dtab_validate(&cn_real_dtab, false), CN_DTAB_OK);
    for (uint8_t p = 0; p < 3u; p++) {
        CN_ASSERT(cn_dtab_load_mrps(&cn_real_dtab, p) < CN_DTAB_MAX_LOAD_MRPS);
    }
}

static void real_dtab_is_pollable_in_fixed_profile_mode_and_whitelists_only_the_measured_dids(void)
{
    /* every row is measured (VERIFIED): the production table validates without allowing mock data, in fixed-profile mode */
    CN_ASSERT(cn_real_dtab.no_state_dids);
    CN_ASSERT_EQ(cn_dtab_validate(&cn_real_dtab, false), CN_DTAB_OK);
    CN_ASSERT_EQ(cn_dtab_validate(&cn_real_dtab, true), CN_DTAB_OK);
    /* ... and the same table without the flag is refused: the state DIDs would be required (the validator is not weakened globally) */
    cn_dtab_t strict = cn_real_dtab;
    strict.no_state_dids = false;
    CN_ASSERT_EQ(cn_dtab_validate(&strict, false), CN_DTAB_ERR_STATE_DID);
    /* a provenance slip on any row still refuses the table (a forgotten field is TBM) */
    static cn_dtab_did_t dids[22];
    memcpy(dids, cn_real_dtab.dids, sizeof dids);
    cn_dtab_t t = cn_real_dtab;
    t.dids = dids;
    dids[1].prov = (uint8_t)CN_PROV_TBM;
    CN_ASSERT_EQ(cn_dtab_validate(&t, false), CN_DTAB_ERR_TBM);
    /* the gate whitelist built from the real table: the three measured DIDs on their own ECU are readable (service 0x22 only) ... */
    cn_did_t core[CN_MAX_DIDS];
    cn_tables_t ct;
    CN_ASSERT_EQ(cn_dtab_make_core(&cn_real_dtab, core, &ct), 0);
    CN_ASSERT_EQ((uint32_t)ct.n_ecus, 5u);
    CN_ASSERT_EQ((uint32_t)ct.n_dids, 22u);
    const uint8_t rd_soc[] = { 0x22, 0x02, 0x8C };
    const uint8_t rd_odo[] = { 0x22, 0x29, 0x5A };
    const uint8_t rd_rng[] = { 0x22, 0x2A, 0xB6 };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&ct, 0, rd_soc, sizeof rd_soc, true), CN_GATE_OK);
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&ct, 1, rd_odo, sizeof rd_odo, true), CN_GATE_OK);
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&ct, 2, rd_rng, sizeof rd_rng, true), CN_GATE_OK);
    /* ... and nothing else: a DID of another ECU, a DID next to a polled one that is not in the table, a write and the generic OBD request.
     * 2026-12-08: the HV capacity DID 2AB2 on the 710 is a row now (ENERGY_MAX), on that ECU only. */
    CN_ASSERT(cn_uds_whitelist_check_ro(&ct, 1, rd_soc, sizeof rd_soc, true) != CN_GATE_OK);
    const uint8_t rd_cap[] = { 0x22, 0x2A, 0xB2 };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&ct, 2, rd_cap, sizeof rd_cap, true), CN_GATE_OK);
    CN_ASSERT(cn_uds_whitelist_check_ro(&ct, 0, rd_cap, sizeof rd_cap, true) != CN_GATE_OK);
    const uint8_t rd_nxt[] = { 0x22, 0x2A, 0xB3 };                                 /* 2AB3 is no row */
    CN_ASSERT(cn_uds_whitelist_check_ro(&ct, 2, rd_nxt, sizeof rd_nxt, true) != CN_GATE_OK);
    const uint8_t wr_soc[] = { 0x2E, 0x02, 0x8C, 0x00 };
    CN_ASSERT(cn_uds_whitelist_check_ro(&ct, 0, wr_soc, sizeof wr_soc, true) != CN_GATE_OK);
    const uint8_t obd[] = { 0x01, 0x00 };
    CN_ASSERT(cn_uds_whitelist_check_ro(&ct, 2, obd, sizeof obd, true) != CN_GATE_OK);
    CN_ASSERT(cn_id_is_functional(0x7DFu, false));            /* the generic OBD address stays forbidden */
}

/* ====================== fixed-profile mode (cn_dtab_t.no_state_dids), generic ====================== */

#define FP_N 9u        /* the mock rows 2..10 (no state rows, no cell pages) */
static cn_dtab_did_t g_fp_dids[FP_N];
static cn_dtab_sig_t g_fp_sigs[CN_DTAB_MAX_SIGS];
static cn_dtab_t g_fp_tab;

static void fp_build(bool flag)
{
    for (unsigned i = 0; i < FP_N; i++) {
        g_fp_dids[i] = cn_poller_mock_dtab.dids[i + 2u];
    }
    unsigned n = 0;
    for (uint8_t i = 0; i < cn_poller_mock_dtab.n_sigs; i++) {
        const cn_dtab_sig_t *g = &cn_poller_mock_dtab.sigs[i];
        if (g->sig_id == 0x18u || g->sig_id == 0x13u) {
            continue;                                         /* the two state signals */
        }
        g_fp_sigs[n] = *g;
        g_fp_sigs[n].did_idx = (uint8_t)(g->did_idx - 2u);
        n++;
    }
    g_fp_tab = cn_poller_mock_dtab;
    g_fp_tab.dids = g_fp_dids;
    g_fp_tab.n_dids = FP_N;
    g_fp_tab.sigs = g_fp_sigs;
    g_fp_tab.n_sigs = (uint8_t)n;
    g_fp_tab.cells.count = 0;
    g_fp_tab.no_state_dids = flag;
}

static void dtab_fixed_profile_validation(void)
{
    fp_build(false);
    CN_ASSERT_EQ(cn_dtab_validate(&g_fp_tab, true), CN_DTAB_ERR_STATE_DID);     /* without the flag the state DIDs stay mandatory */
    fp_build(true);
    CN_ASSERT_EQ(cn_dtab_validate(&g_fp_tab, true), CN_DTAB_OK);
    CN_ASSERT_EQ(cn_dtab_validate(&g_fp_tab, false), CN_DTAB_ERR_MOCK);          /* provenance is checked as before */
    /* the flag with a state signal still present is a table error (the poller would bind nothing for it) */
    cn_dtab_t full = cn_poller_mock_dtab;
    full.no_state_dids = true;
    CN_ASSERT_EQ(cn_dtab_validate(&full, true), CN_DTAB_ERR_STATE_DID);
    /* the default of every other table is "false": the existing mock table is unchanged */
    CN_ASSERT(!cn_poller_mock_dtab.no_state_dids);
    CN_ASSERT_EQ(cn_dtab_validate(&cn_poller_mock_dtab, true), CN_DTAB_OK);
}

static void scn_fixed_profile_polls_without_state_dids_and_stays_safe(void)
{
    fp_build(true);
    penv_t *e = &E;
    penv_init(e, &g_fp_tab, NULL);
    CN_ASSERT_EQ(e->init_rc, CN_POLLER_OK);
    CN_ASSERT_EQ((uint32_t)e->fsm.drive_did, (uint32_t)CN_DID_NONE);             /* nothing is bound as a state DID */
    CN_ASSERT_EQ((uint32_t)e->fsm.charge_did, (uint32_t)CN_DID_NONE);
    CN_ASSERT_EQ(e->fsm.drive_interval_ms, (uint32_t)CN_DRIVE_STATE_INTERVAL_MS);     /* the core's defaults, not a read of dids[-1] */
    CN_ASSERT_EQ(e->fsm.charge_interval_ms, (uint32_t)CN_CHARGE_STATE_INTERVAL_MS);
    CN_ASSERT(penv_to_polling(e, CN_PROFILE_DRIVING));
    penv_run(e, 60000);
    CN_ASSERT_EQ(penv_violations(e), 0);                                         /* gate, single shot, one outstanding, never after a stop */
    CN_ASSERT(e->pl.stats.ok > 20u);
    CN_ASSERT_EQ(e->pl.stats.max_outstanding, 1);
    CN_ASSERT(!cn_poller_reduced(&e->pl));                                       /* reduced mode (state DIDs only) never engages */
    CN_ASSERT_EQ(sig_u16(e, 0x01), 640);                                         /* values decode as with the full table */
    CN_ASSERT_EQ(cn_get_u32(e->store.e[0x10].val), 123456);
    /* the core's conservative answer for an unknown car state: polling is capped (T_PARK_CAP, 10 min) and stops, nothing goes on forever */
    penv_run(e, 700000);
    CN_ASSERT_EQ(penv_violations(e), 0);
    CN_ASSERT(e->fsm.stop_count >= 1u);
    CN_ASSERT_EQ((uint32_t)e->fsm.last_stop, (uint32_t)CN_STOP_PARK_CAP);
}

static void dec_rules(void)
{
    int64_t v = 0;
    const uint8_t d[] = { 0x34, 0x12, 0xFE, 0xFF, 0xFF, 0x7F };
    cn_dtab_rule_t r = { 0, 2, 0, 0, 1, 1, 0 };
    CN_ASSERT_EQ(cn_dtab_decode(&r, d, sizeof d, &v), CN_DEC_OK);
    CN_ASSERT_EQ(v, 0x1234);
    r.flags = CN_DRF_BE;
    CN_ASSERT_EQ(cn_dtab_decode(&r, d, sizeof d, &v), CN_DEC_OK);
    CN_ASSERT_EQ(v, 0x3412);
    r.flags = CN_DRF_SIGNED; r.offset = 2;
    CN_ASSERT_EQ(cn_dtab_decode(&r, d, sizeof d, &v), CN_DEC_OK);
    CN_ASSERT_EQ(v, -2);
    r.flags = 0; r.offset = 2;
    CN_ASSERT_EQ(cn_dtab_decode(&r, d, sizeof d, &v), CN_DEC_OK);
    CN_ASSERT_EQ(v, 0xFFFE);
    r.flags = CN_DRF_HAS_NA; r.na_raw = 0xFFFE;
    CN_ASSERT_EQ(cn_dtab_decode(&r, d, sizeof d, &v), CN_DEC_NA);
    cn_dtab_rule_t s = { 0, 2, 0, 0, 5, 1, -400 };     /* scale + offset */
    CN_ASSERT_EQ(cn_dtab_decode(&s, d, sizeof d, &v), CN_DEC_OK);
    CN_ASSERT_EQ(v, 0x1234 * 5 - 400);
    cn_dtab_rule_t h = { 0, 1, 0, 0, 1, 2, 0 };        /* rounding half away from zero */
    const uint8_t o[] = { 0x33 };
    CN_ASSERT_EQ(cn_dtab_decode(&h, o, 1, &v), CN_DEC_OK);
    CN_ASSERT_EQ(v, 26);                                /* 51 / 2 = 25.5 -> 26 */
    cn_dtab_rule_t big = { 3, 4, 0, 0, 1, 1, 0 };
    CN_ASSERT_EQ(cn_dtab_decode(&big, d, sizeof d, &v), CN_DEC_SHORT);
    cn_dtab_rule_t bad = { 0, 5, 0, 0, 1, 1, 0 };
    CN_ASSERT(cn_dtab_decode(&bad, d, sizeof d, &v) != CN_DEC_OK);
    cn_dtab_rule_t z = { 0, 1, 0, 0, 1, 0, 0 };         /* div 0 */
    CN_ASSERT(cn_dtab_decode(&z, d, sizeof d, &v) != CN_DEC_OK);
    CN_ASSERT(cn_dtab_decode(&r, NULL, 0, &v) != CN_DEC_OK);
}

static const char CSV_OK[] =
    "# carnav-dtab proto=1\n"
    "# mock table in text form\n"
    "ecu,5A1,5A9,std,MOCK\n"
    "did,E001,0,2,1000,1000,1000,-,0,MOCK\n"
    "did,E002,0,2,5000,5000,5000,-,0,MOCK\n"
    "did,E003,0,4,1000,1000,5000,-,0,MOCK\n"
    "sig,DRIVE_STATE,0,0,1,u,le,FF,1,1,0,-,-,0+1+2\n"
    "sig,CHARGE_STATE,1,0,1,u,le,FF,1,1,0,-,-,0+1+2+3\n"
    "sig,HV_VOLTAGE,2,0,2,u,le,FFFF,1,1,0,3000,4400\n"
    "sig,HV_CURRENT,2,2,2,s,le,7FFF,1,1,0,-,-\n";

static void csv_loads_and_validates(void)
{
    static cn_dtab_store_t st;
    memset(&st, 0, sizeof st);
    cn_dload_result_t r = cn_dtab_load_csv(CSV_OK, sizeof CSV_OK - 1u, &st);
    CN_ASSERT_EQ(r.err, CN_DLOAD_OK);
    CN_ASSERT_EQ(st.tab.n_dids, 3);
    CN_ASSERT_EQ(st.tab.n_sigs, 4);
    CN_ASSERT_EQ(st.tab.dids[2].did, 0xE003);
    CN_ASSERT(st.tab.sigs[2].has_range);
    CN_ASSERT_EQ(st.tab.sigs[2].min_raw, 3000);
    CN_ASSERT_EQ(cn_dtab_validate(&st.tab, true), CN_DTAB_OK);
    CN_ASSERT_EQ(cn_dtab_validate(&st.tab, false), CN_DTAB_ERR_MOCK);
}

static void csv_rejects_garbage(void)
{
    static cn_dtab_store_t st;
    cn_dload_result_t r;
    r = cn_dtab_load_csv("ecu,5A1,5A9,std,MOCK\n", 21, &st);
    CN_ASSERT_EQ(r.err, CN_DLOAD_ERR_HEADER);
    r = cn_dtab_load_csv("# carnav-dtab proto=1\nbogus,1,2\n", 33, &st);
    CN_ASSERT_EQ(r.err, CN_DLOAD_ERR_KIND);
    r = cn_dtab_load_csv("# carnav-dtab proto=1\necu,5A1,ZZ,std,MOCK\n", 41, &st);
    CN_ASSERT_EQ(r.err, CN_DLOAD_ERR_FIELD);
    r = cn_dtab_load_csv("# carnav-dtab proto=1\ndid,E001,3,2,1000,1000,1000,-,0,MOCK\n", 56, &st);
    CN_ASSERT(r.err != CN_DLOAD_OK);                    /* ecu 3 does not exist */
    CN_ASSERT(cn_dtab_load_csv(NULL, 0, &st).err != CN_DLOAD_OK);
    char big[400];
    memset(big, 'x', sizeof big);
    memcpy(big, "# carnav-dtab proto=1\n", 22);
    big[399] = '\n';
    CN_ASSERT_EQ(cn_dtab_load_csv(big, sizeof big, &st).err, CN_DLOAD_ERR_LINE_TOO_LONG);
}

static void csv_tbm_is_loadable_not_pollable(void)
{
    static cn_dtab_store_t st;
    static const char t[] =
        "# carnav-dtab proto=1\n"
        "ecu,TBM,TBM,std,TBM\n"
        "did,TBM,0,2,1000,1000,1000,-,0,TBM\n"
        "did,TBM,0,2,5000,5000,5000,-,0,TBM\n"
        "sig,DRIVE_STATE,0,0,1,u,le,FF,1,1,0,-,-\n"
        "sig,CHARGE_STATE,1,0,1,u,le,FF,1,1,0,-,-\n";
    memset(&st, 0, sizeof st);
    CN_ASSERT_EQ(cn_dtab_load_csv(t, sizeof t - 1u, &st).err, CN_DLOAD_OK);
    CN_ASSERT(cn_dtab_validate(&st.tab, true) != CN_DTAB_OK);
    CN_ASSERT(cn_dtab_validate(&st.tab, false) != CN_DTAB_OK);
    CN_ASSERT_EQ(st.tab.dids[0].prov, CN_PROV_TBM);
}

/* ====================== scenario ====================== */

static void scn_full_run_values_decoded(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    CN_ASSERT_EQ(e->pl.drive_did, CN_PM_DRIVE);
    CN_ASSERT_EQ(e->fsm.drive_did, CN_PM_DRIVE);
    CN_ASSERT_EQ(e->fsm.charge_did, CN_PM_CHARGE);
    penv_run(e, 70000);
    CN_ASSERT_EQ(penv_violations(e), 0);
    CN_ASSERT(e->pl.stats.ok > 50u);
    CN_ASSERT_EQ(e->pl.stats.max_outstanding, 1);
    CN_ASSERT_EQ(sig_u16(e, 0x03), 3800);
    CN_ASSERT_EQ(e->store.e[0x03].state, CN_Q_VALID);
    CN_ASSERT_EQ(e->store.e[0x03].source, CN_SRC_MOCK);
    CN_ASSERT_EQ((int16_t)sig_u16(e, 0x04), 200);
    CN_ASSERT_EQ(sig_u16(e, 0x01), 640);
    CN_ASSERT_EQ(cn_get_u32(e->store.e[0x10].val), 123456);       /* big endian odometer */
    CN_ASSERT_EQ(sig_u16(e, 0x12), 120 * 5 - 400);                /* scale + offset rule */
    CN_ASSERT_EQ(e->store.e[0x05].state, CN_Q_VALID);             /* derived power */
    CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);             /* derived cell delta */
    CN_ASSERT_EQ(sig_u16(e, 0x0A), 50);
    CN_ASSERT(e->fsm.state == CN_ST_ACTIVE_POLLING);
}

static void scn_age_never_fresher_than_receive(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 20000);
    for (unsigned id = 1; id <= CN_SIG_ID_MAX; id++) {
        const cn_sigentry_t *s = &e->store.e[id];
        if (s->seen) {
            CN_ASSERT((int32_t)(e->now - s->rx_ms) >= 0);
        }
    }
    uint32_t before = e->store.e[0x01].rx_ms;
    e->se.first_delay_ms = 300;
    penv_run(e, 15000);
    CN_ASSERT(e->store.e[0x01].rx_ms != before);
    CN_ASSERT((int32_t)(e->now - e->store.e[0x01].rx_ms) >= 0);
}

static void scn_intervals_and_state_refresh(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    uint32_t last = e->now, worst = 0, last_c = e->now, worst_c = 0;
    uint32_t rx_d = e->store.e[0x18].rx_ms, rx_c = e->store.e[0x13].rx_ms;
    for (unsigned i = 0; i < 1200; i++) {
        penv_step(e);
        if (e->store.e[0x18].rx_ms != rx_d) {
            rx_d = e->store.e[0x18].rx_ms;
            if (e->now - last > worst) { worst = e->now - last; }
            last = e->now;
        }
        if (e->store.e[0x13].rx_ms != rx_c) {
            rx_c = e->store.e[0x13].rx_ms;
            if (e->now - last_c > worst_c) { worst_c = e->now - last_c; }
            last_c = e->now;
        }
    }
    CN_ASSERT(worst <= 3000u);           /* <= 3 x 1 s */
    CN_ASSERT(worst_c <= 15000u);        /* <= 3 x 5 s */
    CN_ASSERT(worst >= 900u);            /* and it does not poll faster than the table says */
    CN_ASSERT_EQ(penv_violations(e), 0);
    CN_ASSERT(e->max_req_per_s <= CN_MAX_REQ_PER_S);
}

static void scn_charging_profile_skips_speed(void)
{
    penv_init(&E, &cn_poller_mock_dtab, NULL);
    CN_ASSERT(penv_to_polling(&E, CN_PROFILE_CHARGING));
    E.truth.drive = 0;
    E.truth.charge = 2;
    penv_run(&E, 40000);
    CN_ASSERT_EQ(cn_poller_eff_profile(&E.pl), CN_PL_CHG);
    CN_ASSERT(!E.store.e[0x11].seen);            /* SPEED has interval 0 while charging */
    CN_ASSERT(E.store.e[0x01].seen);
    CN_ASSERT_EQ(penv_violations(&E), 0);
}

static void scn_stop_on_lock_no_frames_after(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 10000);
    uint32_t stops = e->fsm.stop_count;
    e->truth.drive = 0;               /* the car is switched off / locked */
    uint32_t guard = 0;
    while (e->fsm.stop_count == stops && guard++ < 100u) {
        penv_step(e);
    }
    CN_ASSERT(e->fsm.stop_count != stops);
    CN_ASSERT(!cn_gate_is_open(&e->fsm.gate));
    uint32_t tx = e->tx_total;
    uint32_t req = e->pl.stats.requests;
    penv_run(e, 20000);       /* shorter than the 30 s re-qualification */
    CN_ASSERT_EQ(e->tx_total, tx);                       /* nothing more on the bus after the stop */
    CN_ASSERT_EQ(e->pl.stats.requests, req);
    CN_ASSERT(!cn_poller_busy(&e->pl));
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void scn_stop_mid_transaction_is_silent(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    unsigned n = 0;
    while (cn_poller_busy(&e->pl) && n++ < 100u) { penv_step(e); }    /* let the request in flight finish */
    e->se.first_delay_ms = 2500;         /* slower than the core's 1 s drain: the stop must cut the transaction */
    e->pl.cfg.p2_ms = 4000;
    n = 0;
    while (!cn_poller_busy(&e->pl) && n++ < 100u) {
        penv_step(e);
    }
    CN_ASSERT(cn_poller_busy(&e->pl));
    uint32_t rep_before = e->pl.stats.timeouts + e->pl.stats.nrc + e->pl.stats.isotp_errors;
    cn_fsm_set_ble(&e->fsm, false, false);      /* app gone: STOP_APP */
    uint32_t tx = e->tx_total;
    penv_run(e, 5000);
    CN_ASSERT(!cn_poller_busy(&e->pl));
    CN_ASSERT(e->pl.stats.aborted_by_stop >= 1u);
    CN_ASSERT_EQ(e->pl.stats.timeouts + e->pl.stats.nrc + e->pl.stats.isotp_errors, rep_before);   /* not blamed */
    CN_ASSERT(e->tx_total - tx <= 1u);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void scn_profile_off_stops_polling(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_run(&E, 5000);
    (void)cn_fsm_set_profile(&E.fsm, CN_PROFILE_OFF);
    penv_run(&E, 3000);
    uint32_t tx = E.tx_total;
    penv_run(&E, 20000);
    CN_ASSERT_EQ(E.tx_total, tx);
    CN_ASSERT(!cn_gate_is_open(&E.fsm.gate));
}

static void scn_ecu_frames_ignored_while_idle(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    unsigned guard = 0;
    while (cn_poller_busy(&e->pl) && guard++ < 50u) {
        penv_step(e);
    }
    CN_ASSERT(!cn_poller_busy(&e->pl));
    uint32_t fed = e->pl.stats.rx_fed;
    const uint8_t sf[8] = { 5, 0x62, 0xE0, 0x03, 0x11, 0x22, 0xAA, 0xAA };
    const uint8_t ff[8] = { 0x10, 0x20, 0x62, 0xE0, 0x03, 0, 0, 0 };
    const uint8_t fc[8] = { 0x30, 0, 0, 0, 0, 0, 0, 0 };
    const uint8_t *fr[3] = { sf, ff, fc };
    for (unsigned i = 0; i < 3u; i++) {
        cn_can_frame_t f;
        f.id = CN_MOCK_ECU0_RESP; f.ext = false; f.len = 8;
        memcpy(f.data, fr[i], 8);
        inject_frame(e, &f);
    }
    uint32_t sig3 = e->store.e[0x03].rx_ms;
    cn_fsm_tick(&e->fsm);                   /* drains the frames into the sink, no poller step in between */
    CN_ASSERT_EQ(e->pl.stats.rx_fed, fed);
    CN_ASSERT(e->pl.stats.rx_dropped_idle >= 3u);
    CN_ASSERT_EQ(e->store.e[0x03].rx_ms, sig3);
    penv_run(e, 5000);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

/* ====================== error injection ====================== */

static void err_silent_ecu_bounded(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.silent = true;
    uint32_t req0 = e->pl.stats.requests;
    penv_run(e, 120000);
    CN_ASSERT(e->pl.stats.timeouts >= 1u);
    uint32_t n = e->pl.stats.requests - req0;
    CN_ASSERT(n <= 5u);                     /* no retry storm: ECU skipped by the FSM after 3 timeouts */
    CN_ASSERT_EQ(e->pl.stats.timeouts, CN_ECU_TO_LIMIT);
    CN_ASSERT(cn_poller_did_usable(&e->pl, 0, e->now) == false || !cn_fsm_ecu_allowed(&e->fsm, 0, e->now));
    CN_ASSERT_EQ(e->v_overlap, 0);
    CN_ASSERT_EQ(e->v_after_stop, 0);
}

static void err_nrc31_marks_unsupported(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    e->se.nrc = 0x31;
    uint32_t r0 = e->pl.stats.requests;
    penv_run(e, 60000);
    uint32_t n = e->pl.stats.requests - r0;
    CN_ASSERT(n <= 40u);
    CN_ASSERT(e->pl.stats.nrc >= 1u);
    CN_ASSERT_EQ(e->pl.stats.max_outstanding, 1);
    CN_ASSERT_EQ(penv_violations(e), 0);
    for (unsigned i = 0; i < CN_PM_CELL0; i++) {
        if (e->pl.did[i].local_unsup) {
            CN_ASSERT(!cn_poller_did_usable(&e->pl, (uint8_t)i, e->now));
        }
    }
}

static void err_nrc22_backoff_grows(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    e->se.nrc = 0x22;
    uint32_t r0 = e->pl.stats.requests;
    penv_run(e, 90000);
    uint32_t n = e->pl.stats.requests - r0;
    CN_ASSERT(n <= 60u);
    CN_ASSERT(e->max_req_per_s <= CN_MAX_REQ_PER_S);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void err_pending78_flood_bounded(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.pending78 = 40;
    e->se.pend_gap_ms = 100;
    e->se.delay_ms = 100;
    penv_run(e, 40000);
    CN_ASSERT(e->pl.stats.pending78 >= 1u);
    CN_ASSERT(e->pl.stats.timeouts >= 1u);
    CN_ASSERT(e->pl.stats.pending78 / (e->pl.stats.timeouts + e->pl.stats.requests) <= (uint32_t)e->cfg.max_pending78 + 2u);
    CN_ASSERT_EQ(e->pl.stats.max_outstanding, 1);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void err_pending78_then_answer_ok(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.pending78 = 3;
    e->se.pend_gap_ms = 200;
    e->se.delay_ms = 200;
    uint32_t ok0 = e->pl.stats.ok;
    penv_run(e, 30000);
    CN_ASSERT(e->pl.stats.ok > ok0 + 5u);
    CN_ASSERT(e->pl.stats.pending78 >= 3u);
    CN_ASSERT_EQ(e->pl.stats.timeouts, 0);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void err_wrong_length_not_stored(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    uint32_t rx_soc = e->store.e[0x01].rx_ms;
    uint32_t mal = e->pl.stats.malformed;
    e->truth.soc = 111;
    e->se.len_delta = -1;
    penv_run(e, 20000);
    CN_ASSERT(e->pl.stats.malformed > mal);
    CN_ASSERT_EQ(e->store.e[0x01].rx_ms, rx_soc);
    CN_ASSERT_EQ(sig_u16(e, 0x01), 640);
    e->se.len_delta = 3;
    penv_run(e, 20000);
    CN_ASSERT_EQ(sig_u16(e, 0x01), 640);
    CN_ASSERT_EQ(e->v_overlap, 0);
    CN_ASSERT_EQ(e->v_after_stop, 0);
}

static void err_wrong_echo_not_stored(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    e->truth.soc = 222;
    e->se.wrong_echo = true;
    penv_run(e, 20000);
    CN_ASSERT(e->pl.stats.malformed >= 1u);
    CN_ASSERT_EQ(sig_u16(e, 0x01), 640);
}

static void err_malformed_did_dropped_after_n(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.len_delta = -1;
    penv_run(e, 60000);
    CN_ASSERT(e->pl.stats.malformed >= 1u);
    CN_ASSERT(e->pl.stats.requests < 60u);
}

static void err_isotp_junk_pci(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.junk_pci = true;
    penv_run(e, 30000);
    CN_ASSERT(e->pl.stats.isotp_errors + e->pl.stats.timeouts >= 1u);
    CN_ASSERT(e->pl.stats.requests < 60u);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void err_bus_off_stops(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 5000);
    e->mock.inj_bus_off = true;
    penv_run(e, 3000);
    uint32_t tx = e->tx_total;
    e->mock.inj_bus_off = false;
    penv_run(e, 20000);
    CN_ASSERT(!cn_gate_is_open(&e->fsm.gate));
    CN_ASSERT_EQ(e->tx_total, tx);
    CN_ASSERT(!cn_poller_busy(&e->pl));
}

static void err_state_did_failure_clears_state(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    CN_ASSERT_EQ(e->fsm.drive_state, 2);
    e->se.nrc = 0x22;                    /* the drive state DID fails: the FSM must not keep 2 forever */
    penv_run(e, 6000);
    CN_ASSERT(e->fsm.drive_state != 2 || e->fsm.stop_count >= 1u);
}

static void err_hard_gate_reject_halts(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 2000);
    /* corrupt the whitelist the gate uses: the poller asks for a DID the gate does not know */
    for (unsigned i = 0; i < CN_PM_N_DIDS; i++) {
        e->core_dids[i].did = (uint16_t)(e->core_dids[i].did ^ 0x4000u);
    }
    uint32_t tx = e->tx_total;
    penv_run(e, 10000);
    CN_ASSERT(e->pl.stats.gate_hard >= 1u);
    CN_ASSERT(cn_poller_halted(&e->pl) || !cn_fsm_is_polling(&e->fsm));
    CN_ASSERT_EQ(e->tx_total, tx);                       /* nothing was transmitted */
    CN_ASSERT(e->pl.stats.gate_hard <= 3u);              /* and no retry */
    CN_ASSERT_EQ(e->pl.stats.max_outstanding, 1);
}

static void err_queue_bounded_and_dedup(void)
{
    CN_ASSERT(drive_ready(&E));
    cn_poller_t *p = &E.pl;
    unsigned ok = 0;
    for (unsigned i = 0; i < 20u; i++) {
        if (cn_poller_enqueue(p, (uint8_t)(i % CN_PM_CELL0))) {
            ok++;
        }
    }
    CN_ASSERT(ok <= CN_POLLER_QUEUE_N);
    CN_ASSERT(!cn_poller_enqueue(p, 200));
    penv_run(&E, 20000);
    CN_ASSERT_EQ(penv_violations(&E), 0);
}

/* ====================== cell block ====================== */

static void cells_full_block(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    static cn_cellpager_t pg;
    cn_cellpager_init(&pg);
    CN_ASSERT(cn_poller_cells_start(&e->pl, &pg));
    CN_ASSERT(!cn_poller_cells_start(&e->pl, &pg));          /* already running */
    unsigned g = 0;
    while (cn_poller_cells_state(&e->pl) == CN_CELLS_RUNNING && g++ < 600u) {
        penv_step(e);
    }
    CN_ASSERT_EQ(cn_poller_cells_state(&e->pl), CN_CELLS_DONE);
    CN_ASSERT(cn_cellpager_active(&pg));
    CN_ASSERT_EQ(pg.count, 96);
    for (unsigned i = 0; i < 96u; i++) {
        CN_ASSERT_EQ(pg.cells[i], 3700 + i % 10u);
    }
    CN_ASSERT(pg.t_ms <= e->now);
    CN_ASSERT_EQ(penv_violations(e), 0);
    CN_ASSERT(g < 200u);
}

static void cells_implausible_not_read(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->truth.cells[5] = 9999;
    e->truth.cells[40] = 0;
    e->truth.cells[7] = 0xFFFF;
    static cn_cellpager_t pg;
    cn_cellpager_init(&pg);
    CN_ASSERT(cn_poller_cells_start(&e->pl, &pg));
    penv_run(e, 40000);
    CN_ASSERT_EQ(cn_poller_cells_state(&e->pl), CN_CELLS_DONE);
    CN_ASSERT_EQ(pg.cells[5], CN_CELL_NOT_READ);
    CN_ASSERT_EQ(pg.cells[40], CN_CELL_NOT_READ);
    CN_ASSERT_EQ(pg.cells[7], CN_CELL_NOT_READ);
    CN_ASSERT_EQ(pg.cells[6], 3706);
}

static void cells_abort_on_stop(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    static cn_cellpager_t pg;
    cn_cellpager_init(&pg);
    CN_ASSERT(cn_poller_cells_start(&e->pl, &pg));
    penv_run(e, 600);
    cn_fsm_set_ble(&e->fsm, false, false);
    penv_run(e, 3000);
    CN_ASSERT_EQ(cn_poller_cells_state(&e->pl), CN_CELLS_FAILED);
    CN_ASSERT(!cn_cellpager_active(&pg));
    uint32_t tx = e->tx_total;
    penv_run(e, 20000);
    CN_ASSERT_EQ(e->tx_total, tx);
    CN_ASSERT(!cn_poller_cells_start(&e->pl, &pg));          /* not while stopped */
}

static void cells_explicit_abort_and_restart(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    static cn_cellpager_t pg;
    cn_cellpager_init(&pg);
    CN_ASSERT(cn_poller_cells_start(&e->pl, &pg));
    penv_run(e, 500);
    cn_poller_cells_abort(&e->pl);
    CN_ASSERT_EQ(cn_poller_cells_state(&e->pl), CN_CELLS_FAILED);
    penv_run(e, 3000);
    CN_ASSERT(cn_poller_cells_start(&e->pl, &pg));
    penv_run(e, 40000);
    CN_ASSERT_EQ(cn_poller_cells_state(&e->pl), CN_CELLS_DONE);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void cells_truncated_multiframe_bounded(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.truncate_cf = 1;                    /* every multi-frame answer is cut short */
    static cn_cellpager_t pg;
    cn_cellpager_init(&pg);
    CN_ASSERT(cn_poller_cells_start(&e->pl, &pg));
    penv_run(e, 60000);
    CN_ASSERT(cn_poller_cells_state(&e->pl) == CN_CELLS_FAILED || !cn_gate_is_open(&e->fsm.gate));
    CN_ASSERT(!cn_cellpager_active(&pg));
    CN_ASSERT(e->pl.stats.timeouts + e->pl.stats.isotp_errors >= 1u);
    CN_ASSERT(e->pl.stats.timeouts + e->pl.stats.isotp_errors <= 8u);   /* no retry storm */
    CN_ASSERT_EQ(e->v_overlap, 0);
    CN_ASSERT_EQ(e->v_after_stop, 0);
}

static void cells_wrong_sn_fails(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.wrong_sn = true;
    static cn_cellpager_t pg;
    cn_cellpager_init(&pg);
    CN_ASSERT(cn_poller_cells_start(&e->pl, &pg));
    penv_run(e, 60000);
    CN_ASSERT(!cn_cellpager_active(&pg));
    CN_ASSERT(e->pl.stats.isotp_errors >= 1u);
}

static void cells_time_bounded(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    static cn_cellpager_t pg;
    e->pl.cfg.cell_max_ms = 1500;
    cn_cellpager_init(&pg);
    CN_ASSERT(cn_poller_cells_start(&e->pl, &pg));
    penv_run(e, 3000);
    CN_ASSERT(cn_poller_cells_state(&e->pl) != CN_CELLS_RUNNING);
}

/* ====================== DTC read job (DTC_CORE_SCOPE.md) ====================== */

static void dtc_bad_ecu_and_busy_refused(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    CN_ASSERT(!cn_poller_dtc_start(&e->pl, 1));            /* only ecu 0 exists in the mock table */
    CN_ASSERT(cn_poller_dtc_start(&e->pl, 0));
    CN_ASSERT(!cn_poller_dtc_start(&e->pl, 0));             /* already running */
    CN_ASSERT_EQ(cn_poller_dtc_state(&e->pl), CN_DTC_RUNNING);
}

static void dtc_one_pending_record(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    const uint8_t rec[4] = { 0x00, 0xA6, 0x24, 0x04 };      /* bit2 pendingDTC set, matches DTC_FINDINGS.md */
    memcpy(e->se.dtc_records, rec, sizeof rec);
    e->se.dtc_n = sizeof rec;
    CN_ASSERT(cn_poller_dtc_start(&e->pl, 0));
    unsigned g = 0;
    while (cn_poller_dtc_state(&e->pl) == CN_DTC_RUNNING && g++ < 200u) {
        penv_step(e);
    }
    CN_ASSERT_EQ(cn_poller_dtc_state(&e->pl), CN_DTC_DONE);
    uint16_t len = 0;
    const uint8_t *r = cn_poller_dtc_result(&e->pl, &len);
    CN_ASSERT_EQ(len, 7);
    CN_ASSERT_EQ(r[0], 0x59); CN_ASSERT_EQ(r[1], 0x02); CN_ASSERT_EQ(r[2], 0x0C);
    CN_ASSERT(memcmp(&r[3], rec, sizeof rec) == 0);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void dtc_zero_records_is_ok(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    CN_ASSERT(cn_poller_dtc_start(&e->pl, 0));
    penv_run(e, 10000);
    CN_ASSERT_EQ(cn_poller_dtc_state(&e->pl), CN_DTC_DONE);
    uint16_t len = 0;
    (void)cn_poller_dtc_result(&e->pl, &len);
    CN_ASSERT_EQ(len, 3);                                   /* just the echo: a clean ECU, nothing pending/confirmed */
}

static void dtc_nrc_is_failed_not_crash(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.nrc = 0x31;
    CN_ASSERT(cn_poller_dtc_start(&e->pl, 0));
    penv_run(e, 10000);
    CN_ASSERT_EQ(cn_poller_dtc_state(&e->pl), CN_DTC_FAILED);
    CN_ASSERT_EQ(cn_poller_dtc_fail_nrc(&e->pl), 0x31);
}

static void dtc_timeout_is_failed(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.silent = true;
    CN_ASSERT(cn_poller_dtc_start(&e->pl, 0));
    penv_run(e, 10000);
    CN_ASSERT_EQ(cn_poller_dtc_state(&e->pl), CN_DTC_FAILED);
}

static void dtc_malformed_reply_is_failed(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.dtc_n = 3;                                        /* not a whole number of 4-byte records */
    CN_ASSERT(cn_poller_dtc_start(&e->pl, 0));
    penv_run(e, 10000);
    CN_ASSERT_EQ(cn_poller_dtc_state(&e->pl), CN_DTC_FAILED);
}

static void dtc_abort_on_stop(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->se.first_delay_ms = 2500;
    e->pl.cfg.p2_ms = 4000;
    CN_ASSERT(cn_poller_dtc_start(&e->pl, 0));
    unsigned n = 0;
    while (!cn_poller_busy(&e->pl) && n++ < 100u) { penv_step(e); }
    CN_ASSERT(cn_poller_busy(&e->pl));
    cn_fsm_set_ble(&e->fsm, false, false);                  /* app gone mid-read: not an ECU failure */
    penv_run(e, 5000);
    CN_ASSERT_EQ(cn_poller_dtc_state(&e->pl), CN_DTC_FAILED);
    CN_ASSERT(!cn_poller_busy(&e->pl));
}

static void dtc_explicit_abort_and_restart(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    CN_ASSERT(cn_poller_dtc_start(&e->pl, 0));
    penv_run(e, 50);
    cn_poller_dtc_abort(&e->pl);
    CN_ASSERT_EQ(cn_poller_dtc_state(&e->pl), CN_DTC_FAILED);
    penv_run(e, 3000);
    CN_ASSERT(cn_poller_dtc_start(&e->pl, 0));
    penv_run(e, 10000);
    CN_ASSERT_EQ(cn_poller_dtc_state(&e->pl), CN_DTC_DONE);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void dtc_never_served_while_read_only_gate_denies(void)
{
    /* belt and braces: the real gate (not the mock table's always-open one) still only allows the exact
     * 19 02 0C byte pattern -- covered by test_gate.c's gate_dtc_read_exact_match_only; here we only check
     * that the poller itself never builds anything else for this job. */
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    CN_ASSERT(cn_poller_dtc_start(&e->pl, 0));
    unsigned g = 0;
    while (cn_poller_dtc_state(&e->pl) == CN_DTC_RUNNING && g++ < 200u) {
        penv_step(e);
    }
    CN_ASSERT_EQ(cn_poller_dtc_state(&e->pl), CN_DTC_DONE);   /* a clean mock ECU: never an NRC/timeout here */
    CN_ASSERT_EQ(e->se.last_req_len, 3);
    CN_ASSERT_EQ(e->se.last_req[0], 0x19); CN_ASSERT_EQ(e->se.last_req[1], 0x02); CN_ASSERT_EQ(e->se.last_req[2], 0xAE);
}

/* ====================== decoder plausibility ====================== */

static void dec_out_of_range_invalid_not_number(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 20000);
    CN_ASSERT_EQ(e->store.e[0x11].state, CN_Q_VALID);
    e->truth.speed = 19000;                      /* table range 0..18000 */
    e->truth.hv_v = 2800;                        /* table range 3000..4400 */
    e->truth.soc = 2000;                         /* catalogue range 0..1000 */
    cn_sigentry_t b11 = e->store.e[0x11], b03 = e->store.e[0x03], b01 = e->store.e[0x01];
    penv_run(e, 40000);
    /* 2026-12-10l: an impossible reading is counted but never stored as INVALID: the previous value stays untouched (it ages to stale) */
    CN_ASSERT(e->store.e[0x11].state != CN_Q_INVALID && e->store.e[0x03].state != CN_Q_INVALID && e->store.e[0x01].state != CN_Q_INVALID);
    /* a read that was already in flight when the truth changed may still refresh the old value, so the raw bytes are compared, not the time */
    CN_ASSERT(memcmp(e->store.e[0x11].val, b11.val, 4) == 0 && e->store.e[0x11].state == CN_Q_VALID);
    CN_ASSERT(memcmp(e->store.e[0x03].val, b03.val, 4) == 0 && e->store.e[0x03].state == CN_Q_VALID);
    CN_ASSERT(memcmp(e->store.e[0x01].val, b01.val, 4) == 0 && e->store.e[0x01].state == CN_Q_VALID);
    CN_ASSERT(e->pl.stats.signals_invalid >= 3u);
    CN_ASSERT(e->store.e[0x05].state != CN_Q_INVALID);     /* power is not derived from the impossible voltage */
    e->truth.speed = 5000;
    penv_run(e, 20000);
    CN_ASSERT_EQ(e->store.e[0x11].state, CN_Q_VALID);       /* the next plausible read is stored again */
    CN_ASSERT(e->store.e[0x11].rx_ms != b11.rx_ms);
}

static void dec_na_marker(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->truth.soc = 0xFFFF;
    penv_run(e, 20000);
    CN_ASSERT_EQ(e->store.e[0x01].state, CN_Q_NA);
    CN_ASSERT(e->pl.stats.signals_na >= 1u);
}

static void dec_cross_check_min_max(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->truth.cell_min = 3800;
    e->truth.cell_max = 3700;                    /* max < min: a contradiction, but nothing is ever INVALID (2026-12-10l) */
    penv_run(e, 25000);
    CN_ASSERT(e->store.e[0x08].state != CN_Q_INVALID);
    CN_ASSERT(e->store.e[0x09].state != CN_Q_INVALID);
    CN_ASSERT(e->store.e[0x0A].state != CN_Q_INVALID);
}

/* ---- cell delta: min (1E33) and max (1E34) read in different batches (2026-12-09) ---- */

/* the mock table with CELL_MIN (sig 0x08) optionally moved onto the SOC DID (value = truth.soc) so that min and max are separate rows with
 * their own interval; min_ms 0 keeps the table's interval. range: plausibility range on both cell voltages. */
static cn_dtab_did_t dc_dids[CN_PM_N_DIDS];
static cn_dtab_sig_t dc_sigs[32];
static cn_dtab_t dc_tab;

static const cn_dtab_t *dc_table(uint32_t min_ms, bool split, bool range)
{
    memcpy(dc_dids, cn_poller_mock_dtab.dids, sizeof dc_dids);
    memcpy(dc_sigs, cn_poller_mock_dtab.sigs, cn_poller_mock_dtab.n_sigs * sizeof dc_sigs[0]);
    for (unsigned i = 0; i < cn_poller_mock_dtab.n_sigs; i++) {
        if (split && dc_sigs[i].sig_id == 0x08) {
            dc_sigs[i].did_idx = (uint8_t)CN_PM_SOC;
        }
        if (range && (dc_sigs[i].sig_id == 0x08 || dc_sigs[i].sig_id == 0x09)) {
            dc_sigs[i].has_range = true;
            dc_sigs[i].min_raw = 2500;
            dc_sigs[i].max_raw = 4500;
        }
    }
    if (min_ms != 0u) {
        dc_dids[CN_PM_SOC].interval_ms[1] = min_ms;
    }
    dc_tab = cn_poller_mock_dtab;
    dc_tab.dids = dc_dids;
    dc_tab.sigs = dc_sigs;
    return &dc_tab;
}

static bool dc_ready(penv_t *e, const cn_dtab_t *t)
{
    penv_init(e, t, NULL);
    return e->init_rc == CN_POLLER_OK && penv_to_polling(e, CN_PROFILE_DRIVING);
}

static int32_t dc_gap(const penv_t *e)     /* rx of max minus rx of min */
{
    return (int32_t)(e->store.e[0x09].rx_ms - e->store.e[0x08].rx_ms);
}

static void dc_loose_gap_gives_delta(void)
{
    penv_t *e = &E;
    CN_ASSERT(dc_ready(e, dc_table(3000, true, false)));    /* min every 3 s, max every 10 s: they are read seconds apart */
    e->truth.soc = 3700;                                    /* CELL_MIN */
    e->truth.cell_max = 3750;
    int32_t worst = 0;
    unsigned invalid = 0, wrong = 0;
    for (unsigned i = 0; i < 600; i++) {
        penv_step(e);
        const cn_sigentry_t *d = &e->store.e[0x0A];
        if (d->seen && d->state == CN_Q_INVALID) {
            invalid++;
        }
        if (d->seen && d->state == CN_Q_VALID && cn_get_u16(d->val) != 50u) {
            wrong++;
        }
        int32_t g = dc_gap(e);
        if (d->seen && d->state == CN_Q_VALID && (g < 0 ? -g : g) > worst) {
            worst = g < 0 ? -g : g;
        }
    }
    CN_ASSERT_EQ(penv_violations(e), 0);
    CN_ASSERT_EQ(invalid, 0u);                              /* never marked INVALID just because the two reads are > 1 s apart */
    CN_ASSERT_EQ(wrong, 0u);
    CN_ASSERT(worst >= 3000);                               /* and the delta was VALID while the reads were >= 3 s apart */
    CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);
    CN_ASSERT_EQ(sig_u16(e, 0x0A), 50);
    e->truth.cell_max = 3800;                               /* a new max read gives the new delta */
    penv_run(e, 15000);
    CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);
    CN_ASSERT_EQ(sig_u16(e, 0x0A), 100);
}

static void dc_far_apart_keeps_last_delta(void)
{
    penv_t *e = &E;
    CN_ASSERT(dc_ready(e, dc_table(60000, true, false)));   /* min every 60 s, max every 10 s */
    e->truth.soc = 3700;
    e->truth.cell_max = 3750;
    for (unsigned i = 0; i < 300 && !(e->store.e[0x0A].seen && e->store.e[0x0A].state == CN_Q_VALID); i++) {
        penv_step(e);
    }
    CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);
    CN_ASSERT_EQ(sig_u16(e, 0x0A), 50);
    for (unsigned i = 0; i < 400 && dc_gap(e) <= 15000; i++) {   /* until a max read comes in more than 15 s after the min read */
        penv_step(e);
        CN_ASSERT(e->store.e[0x0A].state != CN_Q_INVALID);
    }
    CN_ASSERT(dc_gap(e) > 15000);
    CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);
    CN_ASSERT_EQ(sig_u16(e, 0x0A), 50);
    uint32_t rx0 = e->store.e[0x0A].rx_ms, max_rx = e->store.e[0x09].rx_ms;
    e->truth.cell_max = 3900;
    for (unsigned i = 0; i < 400 && e->store.e[0x09].rx_ms == max_rx; i++) {
        penv_step(e);
    }
    CN_ASSERT(e->store.e[0x09].rx_ms != max_rx);            /* a new max (3900) was read ... */
    CN_ASSERT_EQ(sig_u16(e, 0x09), 3900);
    CN_ASSERT(dc_gap(e) > 15000);                           /* ... more than 15 s after the min read ... */
    CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);       /* ... so the last delta stays, not INVALID */
    CN_ASSERT_EQ(sig_u16(e, 0x0A), 50);
    CN_ASSERT_EQ(e->store.e[0x0A].rx_ms, rx0);
    uint32_t min_rx = e->store.e[0x08].rx_ms;
    for (unsigned i = 0; i < 700 && e->store.e[0x08].rx_ms == min_rx; i++) {
        penv_step(e);
        CN_ASSERT(e->store.e[0x0A].state != CN_Q_INVALID);
    }
    CN_ASSERT(e->store.e[0x08].rx_ms != min_rx);            /* the next min read is close to a max read again: the delta follows */
    CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);
    CN_ASSERT_EQ(sig_u16(e, 0x0A), 200);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void dc_invalid_or_na_input_keeps_last_delta(void)
{
    penv_t *e = &E;
    for (unsigned k = 0; k < 4; k++) {
        CN_ASSERT(dc_ready(e, dc_table(0, false, false)));
        penv_run(e, 15000);
        CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);
        CN_ASSERT_EQ(sig_u16(e, 0x0A), 50);
        if (k == 0) { e->truth.cell_min = 0xFFFF; }        /* not available */
        if (k == 1) { e->truth.cell_max = 0xFFFF; }
        if (k == 2) { e->truth.cell_min = 1000; }          /* outside the catalogue range 2500..4300: INVALID */
        if (k == 3) { e->truth.cell_max = 9000; }
        penv_run(e, 25000);
        CN_ASSERT(e->store.e[(k == 0 || k == 2) ? 0x08 : 0x09].state != CN_Q_INVALID);   /* 2026-12-10l: NA, or the impossible value is dropped */
        CN_ASSERT(e->store.e[0x0A].state != CN_Q_INVALID);
        CN_ASSERT_EQ(sig_u16(e, 0x0A), 50);                 /* the last delta is kept */
        CN_ASSERT_EQ(penv_violations(e), 0);
    }
}

static void dc_min_above_max_within_1s_keeps_last_delta(void)
{
    penv_t *e = &E;
    CN_ASSERT(drive_ready(e));
    penv_run(e, 15000);
    CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);
    e->truth.cell_min = 3800;
    e->truth.cell_max = 3700;                               /* same DID, same read: a real contradiction */
    penv_run(e, 25000);
    CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);       /* 2026-12-10l: kept, never INVALID */
    CN_ASSERT_EQ(sig_u16(e, 0x0A), 50);
    e->truth.cell_min = 3700;
    e->truth.cell_max = 3750;
    penv_run(e, 25000);
    CN_ASSERT_EQ(e->store.e[0x0A].state, CN_Q_VALID);       /* recovers */
    CN_ASSERT_EQ(sig_u16(e, 0x0A), 50);
}

/* ====================== fuzz / property ====================== */

static void fuzz_decode_rule_random(void)
{
    for (unsigned it = 0; it < 200000u; it++) {
        cn_dtab_rule_t r;
        uint8_t data[24];
        for (unsigned i = 0; i < sizeof data; i++) {
            data[i] = (uint8_t)rnd();
        }
        r.offset = (uint8_t)(rnd() % 40u);
        r.len = (uint8_t)(rnd() % 7u);
        r.flags = (uint8_t)(rnd() & 7u);
        r.na_raw = rnd();
        r.mul = (int32_t)rnd();
        r.div = (int32_t)(rnd() % 100u) - 3;
        r.add = (int32_t)rnd();
        size_t n = rnd() % 30u;
        int64_t v = 0x5555;
        cn_dec_t d = cn_dtab_decode(&r, data, n < sizeof data ? n : sizeof data, &v);
        if (d == CN_DEC_OK) {
            CN_ASSERT(r.len >= 1u && r.len <= 4u && r.div >= 1);
        }
    }
}

static void check_store_invariants(const penv_t *e)
{
    for (unsigned id = 1; id <= CN_SIG_ID_MAX; id++) {
        const cn_sigdef_t *d = cn_sig_find((uint8_t)id);
        const cn_sigentry_t *s = &e->store.e[id];
        if (d == NULL || !s->seen || s->state != CN_Q_VALID) {
            continue;
        }
        int64_t v = 0;
        switch (d->type) {
        case CN_TY_U8: v = s->val[0]; break;
        case CN_TY_U16: v = cn_get_u16(s->val); break;
        case CN_TY_S16: v = (int16_t)cn_get_u16(s->val); break;
        default: v = cn_get_u32(s->val); break;
        }
        CN_ASSERT(v >= d->min_raw && v <= d->max_raw);       /* a VALID number is always in the catalogue range */
        CN_ASSERT((int32_t)(e->now - s->rx_ms) >= 0);
    }
}

static void fuzz_random_truth_full_stack(void)
{
    for (unsigned round = 0; round < 6u; round++) {
        CN_ASSERT(drive_ready(&E));
        penv_t *e = &E;
        for (unsigned k = 0; k < 40u; k++) {
            e->truth.drive = 2;
            e->truth.charge = (uint8_t)(rnd() % 3u == 0u ? 0xFFu : 0u);
            e->truth.hv_v = (uint16_t)rnd();
            e->truth.hv_i = (int16_t)rnd();
            e->truth.soc = (uint16_t)rnd();
            e->truth.speed = (uint16_t)rnd();
            e->truth.odo = rnd() >> (rnd() % 16u);
            e->truth.hvt_min = (int16_t)rnd();
            e->truth.hvt_max = (int16_t)rnd();
            e->truth.cell_min = (uint16_t)rnd();
            e->truth.cell_max = (uint16_t)rnd();
            e->truth.v12 = (uint16_t)rnd();
            e->truth.range = (uint16_t)rnd();
            e->truth.outt_raw = (uint16_t)rnd();
            for (unsigned i = 0; i < 96u; i++) {
                e->truth.cells[i] = (uint16_t)rnd();
            }
            penv_run(e, 3000);
            check_store_invariants(e);
        }
        CN_ASSERT_EQ(e->v_overlap, 0);
        CN_ASSERT_EQ(e->v_tx_state, 0);
    }
}

static void fuzz_random_frames_and_faults(void)
{
    for (unsigned round = 0; round < 8u; round++) {
        CN_ASSERT(drive_ready(&E));
        penv_t *e = &E;
        for (unsigned k = 0; k < 400u; k++) {
            uint32_t r = rnd();
            if (r % 3u == 0u) {
                cn_can_frame_t f;
                f.id = CN_MOCK_ECU0_RESP; f.ext = (r % 17u) == 0u; f.len = (uint8_t)(rnd() % 9u);
                for (unsigned i = 0; i < 8u; i++) {
                    f.data[i] = (uint8_t)rnd();
                }
                if (r % 2u == 0u) {
                    f.data[0] = (uint8_t)((r >> 8) % 4u == 0u ? 0x03u : (0x10u | (rnd() % 3u)));
                }
                if (f.len > 8u) { f.len = 8; }
                inject_frame(e, &f);
            }
            if (r % 41u == 0u) { e->se.len_delta = (int)(rnd() % 7u) - 3; }
            if (r % 43u == 0u) { e->se.nrc = (uint8_t)(rnd() % 4u == 0u ? 0x78u : rnd() % 4u == 0u ? 0x31u : 0u); }
            if (r % 47u == 0u) { e->se.pending78 = (uint8_t)(rnd() % 4u); e->se.pend_gap_ms = 100; }
            if (r % 53u == 0u) { e->se.truncate_cf = (int)(rnd() % 3u) - 1; }
            if (r % 59u == 0u) { e->se.wrong_echo = !e->se.wrong_echo; }
            if (r % 61u == 0u) { e->se.silent = !e->se.silent; }
            if (r % 97u == 0u) { e->truth.drive = (uint8_t)(rnd() % 4u == 0u ? 0u : 2u); }
            if (r % 101u == 0u) { cn_fsm_set_ble(&e->fsm, true, true); }
            penv_step(e);
            check_store_invariants(e);
            CN_ASSERT(e->pl.stats.max_outstanding <= 1u);
        }
        CN_ASSERT_EQ(e->v_overlap, 0);
        CN_ASSERT_EQ(e->v_tx_state, 0);
        CN_ASSERT_EQ(e->v_tx_mode, 0);
        CN_ASSERT_EQ(e->v_tx_unqualified, 0);
        CN_ASSERT_EQ(e->v_after_stop, 0);
        CN_ASSERT_EQ(e->mock.tx_count, e->fsm.gate.stats.frames_sent);
    }
}

static void fuzz_csv_loader_random(void)
{
    static const char alpha[] = "ecudidsigcells,#\n 0123456789ABCDEFxuslbe-+TBMOCKVERIFIED.\r\t";
    static cn_dtab_store_t st;
    static char buf[600];
    for (unsigned it = 0; it < 3000u; it++) {
        size_t n = rnd() % sizeof buf;
        if (it % 2u == 0u) {
            memcpy(buf, CSV_OK, sizeof CSV_OK - 1u);
            n = sizeof CSV_OK - 1u;
            for (unsigned k = 0; k < 4u; k++) {
                buf[rnd() % n] = alpha[rnd() % (sizeof alpha - 1u)];
            }
        } else {
            memcpy(buf, "# carnav-dtab proto=1\n", 22);
            for (size_t i = 22; i < n; i++) {
                buf[i] = alpha[rnd() % (sizeof alpha - 1u)];
            }
            if (n < 22u) { n = 22; }
        }
        cn_dload_result_t r = cn_dtab_load_csv(buf, n, &st);
        if (r.err == CN_DLOAD_OK) {
            (void)cn_dtab_validate(&st.tab, true);           /* must not crash on whatever loaded */
        }
    }
}

/* ====================== round 4 review fixes: H-1, M-1, M-2, M-3, M-4, L-1..L-3 ====================== */

static bool pl_idle_gap_open(penv_t *e)
{
    unsigned n = 0;
    while ((cn_poller_busy(&e->pl) || (int32_t)(e->now - e->pl.gap_until) < 0) && n++ < 200u) {
        penv_step(e);
    }
    return !cn_poller_busy(&e->pl);
}

/* ---- H-1: unknown drive state ---- */

typedef enum { KO_NA = 0, KO_NRC22, KO_NRC31, KO_SILENT, KO_NRC_ALL_BUT_STATE_NA } ko_t;

static void keyoff(penv_t *e, ko_t how)
{
    switch (how) {
    case KO_NA: e->truth.drive = 0xFF; break;          /* the NA marker of the drive state rule */
    case KO_NRC22: e->se.nrc = 0x22; break;
    case KO_NRC31: e->se.nrc = 0x31; break;
    case KO_SILENT: e->se.silent = true; break;
    default: break;
    }
}

/* the reviewer's experiment E1: key-off, the bus stays awake, the ECU answers NA / NRC / nothing */
static void h1_run_keyoff(ko_t how, uint32_t *total, uint32_t *after150, uint32_t *rate_ok)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 10000);
    CN_ASSERT_EQ(e->fsm.drive_state, 2);
    keyoff(e, how);
    uint32_t r0 = e->tx_req_starts, t0 = e->now, r150 = 0;
    for (unsigned i = 0; i < 6000u; i++) {                    /* 600 s */
        penv_step(e);
        if (e->now - t0 == 150000u) {
            r150 = e->tx_req_starts;
        }
    }
    *total = e->tx_req_starts - r0;
    *after150 = e->tx_req_starts - r150;
    *rate_ok = e->max_req_per_s;
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void h1_keyoff_state_na_bounded_tx(void)
{
    uint32_t total, after150, rate;
    h1_run_keyoff(KO_NA, &total, &after150, &rate);
    /* old code: 1977 requests in 600 s. New: at most 30 s of normal polling, then one request per 5 s, then nothing */
    CN_ASSERT(total < 300u);
    CN_ASSERT_EQ(after150, 0);                                /* idle entirely after T_UNKNOWN_CAP */
    CN_ASSERT_EQ(E.fsm.last_stop, CN_STOP_STATE_UNKNOWN);
    CN_ASSERT(!cn_gate_is_open(&E.fsm.gate));
    CN_ASSERT(E.pl.stats.reduced_requests >= 5u && E.pl.stats.reduced_requests <= 20u);
}

static void h1_keyoff_nrc_and_silent_bounded_tx(void)
{
    static const ko_t how[3] = { KO_NRC22, KO_NRC31, KO_SILENT };
    for (unsigned k = 0; k < 3u; k++) {
        uint32_t total, after150, rate;
        h1_run_keyoff(how[k], &total, &after150, &rate);
        CN_ASSERT(total < 300u);
        CN_ASSERT_EQ(after150, 0);
        CN_ASSERT(!cn_gate_is_open(&E.fsm.gate));
    }
}

static void h1_fast_unknown_cfg_total_below_40(void)
{
    /* with T_UNKNOWN_REDUCE shortened to 1 s the whole experiment stays under 40 requests in 600 s */
    cn_poller_cfg_t cfg;
    cn_poller_cfg_default(&cfg);
    cfg.allow_mock = true;
    cfg.unknown_reduce_ms = 1000;
    penv_init(&E, &cn_poller_mock_dtab, &cfg);
    CN_ASSERT(E.init_rc == CN_POLLER_OK && penv_to_polling(&E, CN_PROFILE_DRIVING));
    penv_run(&E, 10000);
    keyoff(&E, KO_NA);
    uint32_t r0 = E.tx_req_starts;
    penv_run(&E, 600000);
    CN_ASSERT(E.tx_req_starts - r0 < 40u);
    CN_ASSERT_EQ(penv_violations(&E), 0);
}

static void h1_reduced_mode_state_dids_only_and_5s_gap(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 5000);
    keyoff(e, KO_NA);
    uint32_t last_req = e->pl.stats.requests, last_t = 0;
    unsigned seen = 0;
    for (unsigned i = 0; i < 1500u && cn_fsm_is_polling(&e->fsm); i++) {
        penv_step(e);
        if (e->pl.stats.requests != last_req) {
            last_req = e->pl.stats.requests;
            if (cn_poller_reduced(&e->pl)) {
                uint16_t did = (uint16_t)(((uint16_t)e->se.last_req[1] << 8) | e->se.last_req[2]);
                CN_ASSERT(did == CN_PM_DID_BASE + CN_PM_DRIVE || did == CN_PM_DID_BASE + CN_PM_CHARGE);
                CN_ASSERT_EQ(e->se.last_req_len, 3);
                if (seen > 0u) {
                    CN_ASSERT(e->now - last_t >= 5000u);
                }
                last_t = e->now;
                seen++;
            }
        }
    }
    CN_ASSERT(seen >= 4u);
    CN_ASSERT(e->pl.cells.state != CN_CELLS_RUNNING);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void h1_reduced_mode_aborts_cell_job_and_queue_reads(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    cn_cellpager_t pager;
    memset(&pager, 0, sizeof pager);
    keyoff(e, KO_NA);
    penv_run(e, 25000);
    CN_ASSERT(cn_poller_cells_start(&e->pl, &pager));         /* a job started while the state is still near-known */
    penv_run(e, 10000);
    CN_ASSERT(cn_poller_reduced(&e->pl));
    CN_ASSERT(e->pl.cells.state != CN_CELLS_RUNNING);
    CN_ASSERT(cn_poller_cells_start(&e->pl, &pager));         /* even a job started NOW is cut at the next step */
    penv_step(e);
    CN_ASSERT(e->pl.cells.state != CN_CELLS_RUNNING);
    uint32_t reqs = e->pl.stats.requests;
    CN_ASSERT(cn_poller_enqueue(&e->pl, CN_PM_SOC));          /* a one-shot read is NOT served in reduced mode */
    penv_run(e, 4000);
    CN_ASSERT(e->pl.stats.requests - reqs <= 1u);
    for (unsigned i = 0; i < e->pl.q_n; i++) {
        CN_ASSERT(e->pl.queue[(e->pl.q_head + i) % CN_POLLER_QUEUE_N] == CN_PM_SOC);
    }
}

static void h1_known_ready_resumes_normal_polling(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 5000);
    keyoff(e, KO_NA);
    penv_run(e, 60000);                                       /* reduced phase, still before the cap */
    CN_ASSERT(cn_fsm_is_polling(&e->fsm));
    CN_ASSERT(cn_poller_reduced(&e->pl));
    uint32_t speed_rx = e->store.e[0x11].rx_ms;
    e->truth.drive = 2;                                       /* the key is back: known ready */
    penv_run(e, 12000);                                       /* one 5 s slot is enough to see it */
    CN_ASSERT_EQ(e->fsm.drive_state, 2);
    CN_ASSERT(!cn_poller_reduced(&e->pl));
    CN_ASSERT_EQ(cn_fsm_state_unknown_ms(&e->fsm), 0);
    uint32_t r0 = e->pl.stats.requests;
    penv_run(e, 20000);
    CN_ASSERT(e->pl.stats.requests - r0 >= 40u);              /* normal rate again */
    CN_ASSERT(e->store.e[0x11].rx_ms != speed_rx);            /* the other DIDs are read again */
    CN_ASSERT(cn_fsm_is_polling(&e->fsm));
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void h1_cap_stop_idles_until_hold_ends_then_recovers(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 5000);
    keyoff(e, KO_NA);
    penv_run(e, 200000);
    CN_ASSERT_EQ(e->fsm.last_stop, CN_STOP_STATE_UNKNOWN);
    CN_ASSERT(!cn_fsm_is_polling(&e->fsm));
    e->truth.drive = 2;                                       /* the key is back, but we are idle: nothing is read */
    uint32_t tx = e->tx_total;
    penv_run(e, 1500000);                                     /* 25 min: still inside the 30 min hold */
    CN_ASSERT_EQ(e->tx_total, tx);
    CN_ASSERT(!cn_fsm_is_polling(&e->fsm));
    penv_run(e, 500000);                                      /* hold over, requalified, state readable */
    CN_ASSERT(cn_fsm_is_polling(&e->fsm));
    penv_run(e, 10000);
    CN_ASSERT_EQ(e->fsm.drive_state, 2);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void h1_state_did_nrc_is_not_dropped_for_good(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 5000);
    e->se.nrc = 0x31;                                         /* old code: unsupported until the next deep sleep */
    penv_run(e, 40000);
    CN_ASSERT(cn_fsm_did_allowed(&e->fsm, CN_PM_DRIVE, e->now) || e->fsm.did_h[CN_PM_DRIVE].skip);
    CN_ASSERT(!e->fsm.did_h[CN_PM_DRIVE].unsupported);
    CN_ASSERT(!e->fsm.did_h[CN_PM_CHARGE].unsupported);
    CN_ASSERT(!e->pl.did[CN_PM_DRIVE].local_unsup);
    CN_ASSERT(e->fsm.did_h[CN_PM_HV].unsupported);            /* every other DID still is */
    e->se.nrc = 0;
    penv_run(e, 25000);
    CN_ASSERT_EQ(e->fsm.drive_state, 2);
    CN_ASSERT(!cn_poller_reduced(&e->pl));
    CN_ASSERT(cn_fsm_is_polling(&e->fsm));
}

static void h1_charging_with_unknown_drive_state_is_not_unknown(void)
{
    penv_init(&E, &cn_poller_mock_dtab, NULL);
    CN_ASSERT(penv_to_polling(&E, CN_PROFILE_CHARGING));
    E.truth.drive = 0xFF;                                     /* drive state NA, but the car is known to be charging */
    E.truth.charge = 2;
    penv_run(&E, 200000);
    CN_ASSERT(cn_fsm_is_polling(&E.fsm));
    CN_ASSERT(!cn_poller_reduced(&E.pl));
    CN_ASSERT_EQ(cn_fsm_state_unknown_ms(&E.fsm), 0);
}

/* ---- M-1: no more ISO-TP input after the first error ---- */

static void ecu_frame(penv_t *e, const uint8_t d[8])
{
    cn_can_frame_t f;
    f.id = CN_MOCK_ECU0_RESP; f.ext = false; f.len = 8;
    memcpy(f.data, d, 8);
    inject_frame(e, &f);
}

static void m1_repeated_first_frame_no_second_fc_no_hard_reject(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    e->se.silent = true;                                      /* the scripted ECU stays out; the test plays the ECU */
    unsigned n = 0;
    while (!cn_poller_busy(&e->pl) && n++ < 100u) { penv_step(e); }
    CN_ASSERT(cn_poller_busy(&e->pl));
    const uint8_t ff[8] = { 0x10, 0x20, 0x62, 0xE0, 0x03, 0, 0, 0 };
    const uint8_t cf_bad[8] = { 0x25, 1, 2, 3, 4, 5, 6, 7 };  /* sequence number 5 instead of 1 */
    uint32_t tx = e->tx_total;
    ecu_frame(e, ff);
    ecu_frame(e, cf_bad);
    ecu_frame(e, ff);                                         /* the repeated first frame (reviewer experiment E2) */
    ecu_frame(e, ff);
    cn_fsm_tick(&e->fsm);
    CN_ASSERT(e->tx_total - tx <= 1u);                        /* the first FC only */
    CN_ASSERT(e->pl.stats.rx_after_error >= 2u);
    penv_run(e, 3000);
    CN_ASSERT_EQ(e->pl.stats.gate_hard, 0);                   /* no NO_FC_CREDIT hard reject ... */
    CN_ASSERT(e->fsm.state != CN_ST_FAULT && !e->fsm.gate.locked);   /* ... and no FAULT latch */
    CN_ASSERT_EQ(e->fsm.faults_24h, 0);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

/* ---- M-2: another tester on the ECU response id ---- */

static void m2_inject_idle(penv_t *e, unsigned n, uint32_t spacing_ms)
{
    const uint8_t sf[8] = { 5, 0x62, 0xE0, 0x03, 0x11, 0x22, 0xAA, 0xAA };
    for (unsigned i = 0; i < n; i++) {
        ecu_frame(e, sf);
        cn_fsm_tick(&e->fsm);                                 /* sink runs here, the poller is idle */
        if (i + 1u < n) {
            for (uint32_t t = 0; t < spacing_ms; t += 100u) {
                e->now += 100u;
                cn_fsm_tick(&e->fsm);
            }
        }
    }
}

static void m2_unsolicited_frames_halt_polling_60s(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 5000);
    CN_ASSERT(pl_idle_gap_open(e));
    for (unsigned i = 0; i < 20u; i++) {                      /* 2 s: well beyond the grace period of our own transaction */
        e->now += 100u;
        cn_fsm_tick(&e->fsm);
    }
    e->pl.gap_until = e->now + 600000u;                       /* keep the poller itself quiet while the test plays tester B */
    m2_inject_idle(e, 3, 1000);
    CN_ASSERT_EQ(e->pl.stats.unsol_frames, 3);
    CN_ASSERT_EQ(e->pl.stats.foreign_halts, 1);
    CN_ASSERT(cn_poller_foreign_hold(&e->pl));
    CN_ASSERT_EQ(e->fsm.last_error, CN_ERR_FOREIGN_TESTER);
    CN_ASSERT_EQ(e->fsm.foreign_tester_events, 1);
    e->pl.gap_until = e->now;                                 /* now the poller WOULD send ... */
    uint32_t tx = e->tx_total;
    penv_run(e, 55000);
    CN_ASSERT_EQ(e->tx_total, tx);                            /* ... but it is halted for 60 s */
    penv_run(e, 10000);
    CN_ASSERT(!cn_poller_foreign_hold(&e->pl));
    CN_ASSERT(e->tx_total > tx);                              /* and then it resumes */
    CN_ASSERT_EQ(penv_violations(e), 0);
}

static void m2_conservative_no_halt_for_two_or_slow_frames(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 5000);
    CN_ASSERT(pl_idle_gap_open(e));
    for (unsigned i = 0; i < 20u; i++) {
        e->now += 100u;
        cn_fsm_tick(&e->fsm);
    }
    e->pl.gap_until = e->now + 600000u;
    m2_inject_idle(e, 2, 1000);                               /* two frames: not enough */
    CN_ASSERT_EQ(e->pl.stats.foreign_halts, 0);
    for (unsigned i = 0; i < 100u; i++) {                     /* let the 10 s window pass */
        e->now += 100u;
        cn_fsm_tick(&e->fsm);
    }
    m2_inject_idle(e, 3, 6000);                               /* 0 s, 6 s, 12 s: never 3 within 10 s */
    CN_ASSERT_EQ(e->pl.stats.foreign_halts, 0);
    CN_ASSERT(!cn_poller_foreign_hold(&e->pl));
}

static void m2_frames_right_after_our_transaction_or_while_waiting_are_not_counted(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 5000);
    CN_ASSERT(pl_idle_gap_open(e));
    uint32_t u0 = e->pl.stats.unsol_frames;
    m2_inject_idle(e, 3, 0);                                  /* same instant as the end of our own transaction: late-answer grace */
    CN_ASSERT_EQ(e->pl.stats.unsol_frames, u0);
    CN_ASSERT_EQ(e->pl.stats.foreign_halts, 0);
    penv_run(e, 20000);                                       /* normal polling goes on, nothing was counted */
    CN_ASSERT_EQ(e->pl.stats.foreign_halts, 0);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

/* ---- M-3: the poller's own defences, with the gate-level protection disabled or stubbed ---- */

static void m3_poller_checks_stop_before_sending(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    CN_ASSERT(pl_idle_gap_open(e));
    cn_gate_set_stop_check(&e->fsm.gate, NULL, NULL);         /* gate: no stop check ... */
    e->now += 100u;
    cn_fsm_tick(&e->fsm);
    e->fsm.ble_connected = false;                             /* ... the app is gone between the tick and the poller step */
    e->fsm.ble_bonded = false;                                /* (profile stays: the poller's own OFF check must not hide the test) */
    cn_gate_set_app(&e->fsm.gate, true);                      /* ... and the gate app flag is stubbed too */
    e->pl.gap_until = e->now;
    for (unsigned i = 0; i < CN_PM_N_DIDS; i++) {
        e->pl.did[i].next_due = e->now;
    }
    uint32_t tx = e->tx_total, req = e->pl.stats.requests;
    cn_poller_step(&e->pl);                                   /* no tick in between: only cn_fsm_request_permit knows */
    CN_ASSERT_EQ(e->tx_total, tx);
    CN_ASSERT_EQ(e->pl.stats.requests, req);
    CN_ASSERT(!cn_poller_busy(&e->pl));
}

static void m3_poller_halts_after_hard_reject_without_fsm_lock(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 2000);
    CN_ASSERT(pl_idle_gap_open(e));
    cn_gate_set_hard_cb(&e->fsm.gate, NULL, NULL);            /* the FSM does not lock the gate: the poller must halt alone */
    for (unsigned i = 0; i < CN_PM_N_DIDS; i++) {
        e->core_dids[i].did = (uint16_t)(e->core_dids[i].did ^ 0x4000u);
    }
    uint32_t tx = e->tx_total;
    for (unsigned i = 0; i < 80u; i++) {                      /* 8 s of steps WITHOUT fsm ticks ... */
        e->now += 100u;
        cn_poller_step(&e->pl);
    }
    CN_ASSERT(cn_poller_halted(&e->pl));
    CN_ASSERT_EQ(e->pl.stats.gate_hard, 1);                   /* exactly one attempt, no retry */
    CN_ASSERT(cn_gate_is_open(&e->fsm.gate));                 /* the gate is still open: only the poller protects */
    CN_ASSERT_EQ(e->tx_total, tx);
}

static void m3_idle_poller_never_feeds_isotp(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    CN_ASSERT(pl_idle_gap_open(e));
    uint32_t fed = e->pl.stats.rx_fed, tx = e->tx_total, hard = e->fsm.gate.stats.denied_hard;
    const uint8_t ff[8] = { 0x10, 0x20, 0x62, 0xE0, 0x03, 0, 0, 0 };
    cn_can_frame_t f;
    f.id = CN_MOCK_ECU0_RESP; f.ext = false; f.len = 8;
    memcpy(f.data, ff, 8);
    cn_poller_rx(&e->pl, &f);                                 /* a lone FIRST frame while idle: an FC attempt would be hard-denied */
    CN_ASSERT_EQ(e->pl.stats.rx_fed, fed);
    CN_ASSERT_EQ(e->tx_total, tx);
    CN_ASSERT_EQ(e->fsm.gate.stats.denied_hard, hard);
    CN_ASSERT_EQ(e->pl.it.rx_state, CN_ISOTP_IDLE);
    CN_ASSERT(!e->fsm.gate.locked);
}

static void m3_sink_ignores_frames_with_gate_closed_or_nothing_outstanding(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    e->se.silent = true;
    unsigned n = 0;
    while (!cn_poller_busy(&e->pl) && n++ < 100u) { penv_step(e); }
    CN_ASSERT(cn_poller_busy(&e->pl));
    const uint8_t ff[8] = { 0x10, 0x20, 0x62, 0xE0, 0x03, 0, 0, 0 };
    cn_can_frame_t f;
    f.id = CN_MOCK_ECU0_RESP; f.ext = false; f.len = 8;
    memcpy(f.data, ff, 8);
    uint32_t fed = e->pl.stats.rx_fed;
    cn_gate_request_done(&e->fsm.gate);                       /* nothing outstanding, the poller still thinks it waits */
    cn_poller_rx(&e->pl, &f);
    CN_ASSERT_EQ(e->pl.stats.rx_fed, fed);
    e->se.silent = false;                                     /* 10r: the ECU answers again (two timeouts in a row on an ECU that answered stop the batch) */
    penv_run(e, 3000);                                        /* back to normal (service_wait aborts, see below) */
    n = 0;
    e->se.silent = true;
    while (!cn_poller_busy(&e->pl) && n++ < 100u) { penv_step(e); }
    CN_ASSERT(cn_poller_busy(&e->pl));
    fed = e->pl.stats.rx_fed;
    cn_gate_close(&e->fsm.gate);                              /* gate closed under an outstanding request */
    cn_poller_rx(&e->pl, &f);
    CN_ASSERT_EQ(e->pl.stats.rx_fed, fed);
}

static void m3_service_wait_aborts_when_nothing_outstanding(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    e->se.silent = true;
    unsigned n = 0;
    while (!cn_poller_busy(&e->pl) && n++ < 100u) { penv_step(e); }
    CN_ASSERT(cn_poller_busy(&e->pl));
    uint32_t ab = e->pl.stats.aborted_by_stop;
    uint32_t rep = e->pl.stats.timeouts + e->pl.stats.nrc + e->pl.stats.isotp_errors;
    cn_gate_request_done(&e->fsm.gate);                       /* the gate lost the authorisation; the gate stays open */
    e->now += 100u;
    cn_poller_step(&e->pl);
    CN_ASSERT(!cn_poller_busy(&e->pl));
    CN_ASSERT_EQ(e->pl.stats.aborted_by_stop, ab + 1u);
    CN_ASSERT_EQ(e->pl.stats.timeouts + e->pl.stats.nrc + e->pl.stats.isotp_errors, rep);   /* not blamed on the ECU */
}

static void m3_state_dids_served_first_under_heavy_load(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    uint32_t worst = 0, last = e->now, rx_d = e->store.e[0x18].rx_ms;
    cn_cellpager_t pager;
    memset(&pager, 0, sizeof pager);
    for (unsigned i = 0; i < 900u; i++) {                     /* 90 s: the one-shot queue is kept full, cell jobs run */
        for (unsigned k = CN_PM_HV; k < CN_PM_CELL0; k++) {
            (void)cn_poller_enqueue(&e->pl, (uint8_t)k);
        }
        if (e->pl.cells.state != CN_CELLS_RUNNING) {
            (void)cn_poller_cells_start(&e->pl, &pager);
        }
        penv_step(e);
        if (e->store.e[0x18].rx_ms != rx_d) {
            rx_d = e->store.e[0x18].rx_ms;
            if (e->now - last > worst) { worst = e->now - last; }
            last = e->now;
        }
    }
    CN_ASSERT(worst > 0u && worst <= 3000u);                  /* drive state refreshed within 3 x its 1 s interval */
    CN_ASSERT(e->pl.stats.requests > 300u);                   /* and the load really was heavy */
    CN_ASSERT_EQ(penv_violations(e), 0);
}

/* ---- M-4: state mapping plausibility ---- */

static void m4_value_outside_state_map_is_unknown(void)
{
    static const uint8_t bad[3] = { 3, 7, 0x80 };             /* DRIVE map is {0,1,2} */
    for (unsigned k = 0; k < 3u; k++) {
        CN_ASSERT(drive_ready(&E));
        penv_t *e = &E;
        penv_run(e, 3000);
        CN_ASSERT_EQ(e->fsm.drive_state, 2);
        e->truth.drive = bad[k];
        penv_run(e, 4000);
        CN_ASSERT_EQ(e->fsm.drive_state, 0xFF);               /* never the constant 3 / 7 / 0x80 */
        CN_ASSERT(e->store.e[0x18].state != CN_Q_INVALID && !(e->store.e[0x18].seen && e->store.e[0x18].val[0] == bad[k]));   /* 2026-12-10l: dropped, never stored */
        e->truth.drive = 2;
        e->truth.charge = 9;                                  /* CHARGE map is {0..3} */
        penv_run(e, 15000);
        CN_ASSERT_EQ(e->fsm.charge_state, 0xFF);
    }
    /* values the catalogue accepts (CHARGE 0..5) but the table's map does not define */
    CN_ASSERT(drive_ready(&E));
    E.truth.charge = 4;
    penv_run(&E, 15000);
    CN_ASSERT_EQ(E.fsm.charge_state, 0xFF);
    CN_ASSERT(E.store.e[0x13].state != CN_Q_INVALID && !(E.store.e[0x13].seen && E.store.e[0x13].val[0] == 4u));
    static cn_dtab_sig_t sigs[14];
    cn_dtab_t t = cn_poller_mock_dtab;
    t.sigs = sigs;
    memcpy(sigs, cn_poller_mock_dtab.sigs, sizeof sigs);
    sigs[0].state_map = 0x5;                                  /* DRIVE: only 0 and 2 are states of this car */
    penv_init(&E, &t, NULL);
    CN_ASSERT(penv_to_polling(&E, CN_PROFILE_DRIVING));
    E.truth.drive = 1;
    penv_run(&E, 4000);
    CN_ASSERT_EQ(E.fsm.drive_state, 0xFF);
}

static void m4_constant_wrong_state_does_not_defeat_park_cap_and_drive_off(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    penv_run(e, 3000);
    e->truth.drive = 9;                                       /* a wrong scale reads a constant: must not look like "driving" */
    e->truth.charge = 7;
    uint32_t t0 = e->now;
    penv_run(e, 400000);
    CN_ASSERT(!cn_fsm_is_polling(&e->fsm));
    CN_ASSERT(e->fsm.last_stop == CN_STOP_STATE_UNKNOWN || e->fsm.last_stop == CN_STOP_PARK_CAP);
    CN_ASSERT(e->fsm.stop_count >= 1u);
    CN_ASSERT(e->now - t0 == 400000u);
}

static void m4_table_needs_a_complete_state_map(void)
{
    static cn_dtab_sig_t sigs[14];
    cn_dtab_t t = cn_poller_mock_dtab;
    t.sigs = sigs;
    memcpy(sigs, cn_poller_mock_dtab.sigs, sizeof sigs);
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_OK);
    sigs[0].state_map = 0;                                    /* none */
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_STATE_DID);
    sigs[0].state_map = 0x3;                                  /* 0 and 1, no "ready" (2) */
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_STATE_DID);
    sigs[0].state_map = 0x6;                                  /* 1 and 2, no "off" (0) */
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_STATE_DID);
    sigs[0].state_map = 0x5;
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_OK);
    sigs[1].state_map = 0;
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_STATE_DID);
    sigs[1].state_map = 0xC;                                  /* only the charging values: no "not charging" */
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_STATE_DID);
    sigs[1].state_map = 0x5;                                  /* no 3 (DC) */
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_ERR_STATE_DID);
    sigs[1].state_map = 0xD;
    CN_ASSERT_EQ(cn_dtab_validate(&t, true), CN_DTAB_OK);
}

static void m4_csv_state_map(void)
{
    static cn_dtab_store_t st;
    static const char t[] =
        "# carnav-dtab proto=1\n"
        "ecu,5A1,5A9,std,MOCK\n"
        "did,E001,0,2,1000,1000,1000,-,0,MOCK\n"
        "did,E002,0,2,5000,5000,5000,-,0,MOCK\n"
        "sig,DRIVE_STATE,0,0,1,u,le,FF,1,1,0,-,-,0+1+2\n"
        "sig,CHARGE_STATE,1,0,1,u,le,FF,1,1,0,-,-,0+1+2+3\n";
    memset(&st, 0, sizeof st);
    CN_ASSERT_EQ(cn_dtab_load_csv(t, sizeof t - 1u, &st).err, CN_DLOAD_OK);
    CN_ASSERT_EQ(st.tab.sigs[0].state_map, 0x7);
    CN_ASSERT_EQ(st.tab.sigs[1].state_map, 0xF);
    CN_ASSERT_EQ(cn_dtab_validate(&st.tab, true), CN_DTAB_OK);
    static const char no_map[] =
        "# carnav-dtab proto=1\n"
        "ecu,5A1,5A9,std,MOCK\n"
        "did,E001,0,2,1000,1000,1000,-,0,MOCK\n"
        "did,E002,0,2,5000,5000,5000,-,0,MOCK\n"
        "sig,DRIVE_STATE,0,0,1,u,le,FF,1,1,0,-,-\n"
        "sig,CHARGE_STATE,1,0,1,u,le,FF,1,1,0,-,-,0+1+2+3\n";
    memset(&st, 0, sizeof st);
    CN_ASSERT_EQ(cn_dtab_load_csv(no_map, sizeof no_map - 1u, &st).err, CN_DLOAD_OK);
    CN_ASSERT_EQ(cn_dtab_validate(&st.tab, true), CN_DTAB_ERR_STATE_DID);
    static const char bad_map[] =
        "# carnav-dtab proto=1\n"
        "ecu,5A1,5A9,std,MOCK\n"
        "did,E001,0,2,1000,1000,1000,-,0,MOCK\n"
        "sig,DRIVE_STATE,0,0,1,u,le,FF,1,1,0,-,-,0+40\n";
    CN_ASSERT(cn_dtab_load_csv(bad_map, sizeof bad_map - 1u, &st).err != CN_DLOAD_OK);
}

/* ---- L-1, L-2, L-3 ---- */

static void l1_verified_rows_with_placeholder_ids_rejected(void)
{
    static cn_dtab_did_t dids[CN_PM_N_DIDS];
    static cn_ecu_t ecus[1];
    cn_dtab_t t = cn_poller_mock_dtab;
    memcpy(dids, cn_poller_mock_dtab.dids, sizeof dids);
    memcpy(ecus, cn_poller_mock_dtab.ecus, sizeof ecus);
    for (unsigned i = 0; i < CN_PM_N_DIDS; i++) {
        dids[i].prov = (uint8_t)CN_PROV_VERIFIED;
    }
    t.dids = dids;
    t.ecus = ecus;
    t.ecu_prov[0] = (uint8_t)CN_PROV_VERIFIED;
    CN_ASSERT_EQ(cn_dtab_validate(&t, false), CN_DTAB_OK);    /* a fully VERIFIED table with real-looking ids passes */
    dids[3].did = 0x0000;
    CN_ASSERT_EQ(cn_dtab_validate(&t, false), CN_DTAB_ERR_DID);
    dids[3].did = 0xFFFF;
    CN_ASSERT_EQ(cn_dtab_validate(&t, false), CN_DTAB_ERR_DID);
    dids[3].did = (uint16_t)(CN_PM_DID_BASE + 3u);
    ecus[0].req_id = 0;
    CN_ASSERT(cn_dtab_validate(&t, false) != CN_DTAB_OK);
    ecus[0].req_id = 0x5A1;
    ecus[0].resp_id = 0;
    CN_ASSERT(cn_dtab_validate(&t, false) != CN_DTAB_OK);
    ecus[0].resp_id = 0x5A9;
    CN_ASSERT_EQ(cn_dtab_validate(&t, false), CN_DTAB_OK);
}

static void l2_poller_gate_is_22_only_by_default_and_denies_every_other_service(void)
{
    CN_ASSERT(drive_ready(&E));
    CN_ASSERT(E.fsm.gate.read_only);
    uint8_t sid10[2] = { 0x10, 0x01 }, tp[2] = { 0x3E, 0x80 }, rd[3] = { 0x22, 0xE0, 0x01 };
    CN_ASSERT(cn_uds_whitelist_check_ro(&E.core, 0, sid10, 2, E.fsm.gate.read_only) != CN_GATE_OK);
    CN_ASSERT(cn_uds_whitelist_check_ro(&E.core, 0, tp, 2, E.fsm.gate.read_only) != CN_GATE_OK);
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&E.core, 0, rd, 3, E.fsm.gate.read_only), CN_GATE_OK);
    /* through the gate itself: a DSC 0x01 is refused (and it is a hard reject) */
    CN_ASSERT(pl_idle_gap_open(&E));
    CN_ASSERT(cn_gate_request(&E.fsm.gate, 0, sid10, 2, E.now + 1000u) != CN_GATE_OK);
    /* cfg switch off: the gate keeps its default whitelist */
    cn_poller_cfg_t cfg;
    cn_poller_cfg_default(&cfg);
    cfg.allow_mock = true;
    cfg.gate_22_only = false;
    penv_init(&E, &cn_poller_mock_dtab, &cfg);
    CN_ASSERT(!E.fsm.gate.read_only);
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&E.core, 0, sid10, 2, E.fsm.gate.read_only), CN_GATE_OK);
    /* a zeroed cfg (caller memset it) still gets the safe default */
    memset(&cfg, 0, sizeof cfg);
    cfg.allow_mock = true;
    cfg.min_gap_ms = 100; cfg.settle_ms = 200; cfg.p2_ms = 1000; cfg.p2star_ms = 5000; cfg.max_pending78 = 8;
    cfg.unsupported_after = 1; cfg.malformed_after = 3; cfg.max_batch = 1; cfg.cell_gap_ms = 200; cfg.cell_max_ms = 30000;
    penv_init(&E, &cn_poller_mock_dtab, &cfg);
    CN_ASSERT(E.fsm.gate.read_only);
}

static void l3_state_age_window_follows_active_profile(void)
{
    static cn_dtab_did_t dids[CN_PM_N_DIDS];
    cn_dtab_t t = cn_poller_mock_dtab;
    memcpy(dids, cn_poller_mock_dtab.dids, sizeof dids);
    dids[CN_PM_DRIVE].interval_ms[CN_PL_DASH] = 10000;        /* DASH reads the drive state slowly, DRIVING at 1 s */
    t.dids = dids;
    penv_init(&E, &t, NULL);
    CN_ASSERT_EQ(E.init_rc, CN_POLLER_OK);
    CN_ASSERT(penv_to_polling(&E, CN_PROFILE_DRIVING));
    penv_run(&E, 3000);
    CN_ASSERT_EQ(E.fsm.drive_interval_ms, 1000);              /* old code: the largest interval of all profiles = 10000 */
    CN_ASSERT_EQ(E.fsm.drive_state, 2);
    (void)cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD);
    penv_run(&E, 3000);
    CN_ASSERT_EQ(E.fsm.drive_interval_ms, 10000);             /* follows the profile change */
}

/* ====================== 2026-11-18: the real transmit is commented out ====================== */

/* The HAL refuses every frame (what hal_can_tx does now). The REAL poller: soft TX_FAIL denies only, no hard reject, no
 * FAULT, no bus-error code, bounded attempts (failed reads back off, the unknown-state rule and the FSM backoff hold). */
static void txdis_poller_with_refusing_hal_is_bounded_and_never_faults(void)
{
    CN_ASSERT(drive_ready(&E));
    penv_t *e = &E;
    e->mock.fail_tx = true;
    uint32_t tx0 = e->mock.tx_count;
    uint32_t fs0 = e->fsm.gate.stats.frames_sent;
    penv_run(e, 10u * 60u * 1000u);
    uint32_t attempts = e->mock.tx_count - tx0;
    CN_ASSERT(attempts > 0u);
    CN_ASSERT(attempts <= 300u);                             /* no retry storm: well under one attempt per second */
    CN_ASSERT_EQ(e->pl.stats.gate_hard, 0);
    CN_ASSERT(e->pl.stats.gate_soft >= 1u);
    CN_ASSERT(e->pl.st != CN_PL_HALTED);
    CN_ASSERT(e->fsm.state != CN_ST_FAULT);
    CN_ASSERT(!e->fsm.fault_latched);
    CN_ASSERT(e->fsm.last_error != CN_ERR_BUS_OFF && e->fsm.last_error != CN_ERR_ERROR_PASSIVE &&
              e->fsm.last_error != CN_ERR_GATE_REJECT && e->fsm.last_error != CN_ERR_CAN_MODE);
    CN_ASSERT_EQ(e->pl.stats.max_outstanding, 1);
    /* penv_violations() also compares mock and gate frame counts, which differ by design here (refused frames) */
    CN_ASSERT_EQ(e->v_tx_state + e->v_tx_mode + e->v_tx_unqualified + e->v_overlap + e->v_after_stop, 0);
    CN_ASSERT_EQ(e->fsm.gate.stats.frames_sent, fs0);    /* not one frame counted as sent */
}

static bool txdis_true(void *ctx)
{
    (void)ctx;
    return true;
}

/* The HAL says it cannot transmit (cn_hal_t.tx_disabled): the poller never even asks the gate, nothing is sent. */
static void txdis_poller_with_tx_disabled_hal_never_requests(void)
{
    penv_init(&E, &cn_poller_mock_dtab, NULL);
    penv_t *e = &E;
    CN_ASSERT_EQ(e->init_rc, CN_POLLER_OK);
    e->hal.tx_disabled = txdis_true;
    CN_ASSERT(!penv_to_polling(e, CN_PROFILE_DRIVING));
    penv_run(e, 120000);
    CN_ASSERT_EQ(e->mock.tx_count, 0);
    CN_ASSERT_EQ(penv_reqs(e), 0);
    CN_ASSERT_EQ(e->fsm.gate.stats.requests_authorised, 0);
    CN_ASSERT_EQ(e->fsm.last_error, CN_ERR_TX_DISABLED);
    CN_ASSERT_EQ(e->fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT_EQ(penv_violations(e), 0);
}

/* ====================== 2026-12-04: batch mode with the REAL poller (the car: silent bus, every request = ONE batch) ====================== */

/* A small ECU for the REAL table (its ids and DIDs are not the mock's): answers 62 <did> <rsp_len x 0x11>, multi-frame with flow control,
 * with a refusal (NRC 0x31) or silence per DID. Every request start is logged. The scripted ECU of penv is switched off. */
#define BR_MAX_LOG 64u
static struct {
    penv_t *e;
    void (*orig)(void *ctx, const cn_can_frame_t *f);
    uint16_t log[BR_MAX_LOG];
    uint32_t t[BR_MAX_LOG];                  /* E.now at the request start of log[] */
    uint32_t n;
    bool silent_ecu_on;                      /* every request to ECU index silent_ecu is never answered */
    uint8_t silent_ecu;
    struct { uint16_t did; uint8_t n; uint8_t d[24]; } ovr[4];   /* answers with these data bytes instead of 0x11 ... */
    uint8_t n_ovr;
    uint16_t cell_raw[CN_CELL_MAX];          /* the cell DIDs of the table's cell range answer 62 <did> <raw u16> (mV = raw + 1000) */
    uint8_t cell_fault_kind;                 /* 0 none, 1 silent, 2 refusal (NRC 0x31), 3 answer one byte too long ... */
    uint8_t cell_fault_lo, cell_fault_hi;    /* ... for the cells lo..hi */
    uint8_t cell_fault2_lo, cell_fault2_hi;  /* and a second run of cells (hi == 0: none) */
    uint16_t nrc_did, silent_did;            /* 0 = none */
    uint16_t fill_did;                       /* 0 = none: this DID is answered with fill_val instead of 0x11 in every data byte */
    uint8_t fill_val;
    bool mf;                                 /* a multi-frame answer waits for the flow control */
    uint32_t mf_id;
    uint8_t mf_buf[640];                     /* 2026-12-10i: room for a DTC list longer than the adapter's ISO-TP buffer */
    uint16_t mf_len, mf_pos;
    uint8_t mf_sn;
    /* 2026-12-10h: a real ECU model for the multi-frame timing: the first frame comes ff_delay_ms after the request, the consecutive frames
     * cf_delay_ms after the flow control, and when nbs_ms != 0 an answer whose flow control arrives later than nbs_ms after the first frame
     * is DROPPED (the ECU gave up: ISO 15765-2 N_Bs). nbs_drops counts them. Default 0: instant, no limit (every older test). */
    uint32_t ff_delay_ms, cf_delay_ms, nbs_ms, ff_at, nbs_drops, fc_lag, fc_lag_max;
    uint8_t dtc_rec[600], dtc_ecu;
    uint16_t dtc_n;
    uint8_t dtc_mask;                        /* 2026-12-10i: byte 2 of the 59 02 answer, the ECU's status availability mask (0 = 0x0C as before) */
    uint16_t dtc_pend_gap;                   /* ms between the pending frames (0 = 100) */
    uint8_t dtc_pend, dtc_pend_sid;          /* 2026-12-10i: this many 7F <sid> 78 frames (sid 0 = 0x19) before the answer of a DTC read, 100 ms apart */
    uint8_t dtc_pend_left;     /* 2026-12-10h: the answer of a 19 02 0C request (records after the 59 02 0C echo), the ECU index it went to */
    uint32_t dtc_reqs;
} g_br;

static void br_push_d(uint32_t id, bool ext, const uint8_t *d8, uint32_t delay_ms)
{
    cn_can_frame_t f;
    memset(&f, 0, sizeof f);
    f.id = id;
    f.ext = ext;
    f.len = 8;
    memcpy(f.data, d8, 8);
    if (delay_ms == 0u) {
        inject_frame(g_br.e, &f);
    } else if (g_br.e->se.n_ev < SE_MAX_EVENTS) {         /* delivered by penv's se_tick when it is due (the 1 ms slices of penv_step_fine) */
        se_event_t *ev = &g_br.e->se.ev[g_br.e->se.n_ev++];
        ev->due = g_br.e->now + delay_ms;
        ev->f = f;
    }
}

static void br_push(uint32_t id, bool ext, const uint8_t *d8)
{
    br_push_d(id, ext, d8, g_br.ff_delay_ms);
}

static void br_tx_hook(void *ctx, const cn_can_frame_t *f)
{
    g_br.orig(ctx, f);                                       /* the invariant counters of penv */
    const cn_dtab_t *t = g_br.e->tab;
    uint8_t pci = (uint8_t)(f->data[0] >> 4);
    for (uint8_t k = 0; k < t->n_ecus; k++) {
        if (f->id != t->ecus[k].req_id) {
            continue;
        }
        uint32_t rid = t->ecus[k].resp_id;
        bool ext = t->ecus[k].ext;
        if (pci == 3u && g_br.mf && rid == g_br.mf_id) {     /* flow control: send all consecutive frames */
            g_br.fc_lag = (uint32_t)(g_br.e->now - g_br.ff_at);
            if (g_br.fc_lag > g_br.fc_lag_max && g_br.fc_lag < 0x80000000u) {
                g_br.fc_lag_max = g_br.fc_lag;
            }
            if (g_br.nbs_ms != 0u && (uint32_t)(g_br.e->now - g_br.ff_at) > g_br.nbs_ms) {   /* the ECU gave up waiting for the flow control */
                g_br.mf = false;
                g_br.nbs_drops++;
                return;
            }
            g_br.mf = false;
            while (g_br.mf_pos < g_br.mf_len) {
                uint16_t n = (uint16_t)(g_br.mf_len - g_br.mf_pos);
                uint8_t d[8];
                memset(d, 0xAA, sizeof d);
                n = n > 7u ? 7u : n;
                d[0] = (uint8_t)(0x20u | g_br.mf_sn);
                memcpy(&d[1], &g_br.mf_buf[g_br.mf_pos], n);
                br_push_d(rid, ext, d, g_br.cf_delay_ms);
                g_br.mf_pos = (uint16_t)(g_br.mf_pos + n);
                g_br.mf_sn = (uint8_t)((g_br.mf_sn + 1u) & 0x0Fu);
            }
            return;
        }
        bool dtc_req = pci == 0u && f->data[1] == 0x19u && f->data[2] == 0x02u && f->data[3] == 0xAEu;   /* 2026-12-10h: the DTC read (59 02 <mask> + records); 2026-12-10j: request mask 0xAE */
        if (pci != 0u || (f->data[1] != 0x22u && !dtc_req)) {
            return;
        }
        if (dtc_req) {
            g_br.dtc_reqs++;
            g_br.dtc_ecu = k;
        }
        uint16_t did = dtc_req ? 0x19FFu : (uint16_t)(((uint16_t)f->data[2] << 8) | f->data[3]);
        if (g_br.n < BR_MAX_LOG) {
            g_br.log[g_br.n] = did;
            g_br.t[g_br.n] = g_br.e->now;
        }
        g_br.n++;
        if (did == g_br.silent_did || (g_br.silent_ecu_on && g_br.silent_ecu == k)) {
            return;
        }
        uint8_t pl[640];
        size_t n = 0;
        if (dtc_req && g_br.dtc_pend != 0u) {
            for (uint8_t q = 0; q < g_br.dtc_pend; q++) {
                uint8_t pd[8] = { 3, 0x7F, g_br.dtc_pend_sid != 0u ? g_br.dtc_pend_sid : 0x19u, 0x78, 0xAA, 0xAA, 0xAA, 0xAA };
                br_push_d(rid, ext, pd, g_br.ff_delay_ms + (g_br.dtc_pend_gap != 0u ? g_br.dtc_pend_gap : 100u) * (uint32_t)q);
            }
        }
        if (dtc_req && did != g_br.nrc_did) {
            pl[0] = 0x59; pl[1] = 0x02; pl[2] = g_br.dtc_mask != 0u ? g_br.dtc_mask : 0x0C;
            memcpy(&pl[3], g_br.dtc_rec, g_br.dtc_n);
            n = 3u + g_br.dtc_n;
        } else if (did == g_br.nrc_did) {
            pl[0] = 0x7F; pl[1] = dtc_req ? 0x19 : 0x22; pl[2] = 0x31; n = 3;
        } else {
            const cn_dtab_did_t *d = NULL;
            for (uint8_t i = 0; i < t->n_dids; i++) {
                if (t->dids[i].did == did && t->dids[i].ecu == k) {
                    d = &t->dids[i];
                }
            }
            if (d == NULL && t->cellrange.count != 0u && k == t->cellrange.ecu && did >= t->cellrange.did_first &&
                (unsigned)(did - t->cellrange.did_first) < t->cellrange.count) {
                unsigned ci = (unsigned)(did - t->cellrange.did_first);
                bool fault = g_br.cell_fault_kind != 0u &&
                             ((ci >= g_br.cell_fault_lo && ci <= g_br.cell_fault_hi) ||
                              (g_br.cell_fault2_hi != 0u && ci >= g_br.cell_fault2_lo && ci <= g_br.cell_fault2_hi));
                if (fault && g_br.cell_fault_kind == 1u) {
                    return;                                          /* silent */
                }
                if (fault && g_br.cell_fault_kind == 2u) {
                    pl[0] = 0x7F; pl[1] = 0x22; pl[2] = 0x31; n = 3;
                } else {
                    pl[0] = 0x62; pl[1] = f->data[2]; pl[2] = f->data[3];
                    pl[3] = (uint8_t)(g_br.cell_raw[ci] >> 8);
                    pl[4] = (uint8_t)(g_br.cell_raw[ci] & 0xFFu);
                    n = 5;
                    if (fault) {                                     /* kind 3: one byte too many */
                        pl[5] = 0x00;
                        n = 6;
                    }
                }
            } else if (d == NULL) {
                pl[0] = 0x7F; pl[1] = 0x22; pl[2] = 0x31; n = 3;
            } else {
                pl[0] = 0x62; pl[1] = f->data[2]; pl[2] = f->data[3];
                for (uint8_t i = 0; i < d->rsp_len; i++) {
                    pl[3u + i] = (did == g_br.fill_did) ? g_br.fill_val : 0x11;
                }
                for (uint8_t o = 0; o < g_br.n_ovr; o++) {
                    if (g_br.ovr[o].did == did) {
                        CN_ASSERT_EQ((uint32_t)g_br.ovr[o].n, (uint32_t)d->rsp_len);
                        memcpy(&pl[3], g_br.ovr[o].d, d->rsp_len);
                    }
                }
                n = 3u + d->rsp_len;
            }
        }
        uint8_t d8[8];
        memset(d8, 0xAA, sizeof d8);
        uint32_t ff_save = g_br.ff_delay_ms;
        if (dtc_req) {
            g_br.ff_delay_ms += (g_br.dtc_pend_gap != 0u ? g_br.dtc_pend_gap : 100u) * (uint32_t)g_br.dtc_pend;          /* the answer follows the pending frames */
        }
        if (n <= 7u) {
            d8[0] = (uint8_t)n;
            memcpy(&d8[1], pl, n);
            br_push(rid, ext, d8);
        } else {
            d8[0] = (uint8_t)(0x10u | (n >> 8));
            d8[1] = (uint8_t)(n & 0xFFu);
            memcpy(&d8[2], pl, 6);
            memcpy(g_br.mf_buf, pl, n);
            g_br.mf_len = (uint16_t)n;
            g_br.mf_pos = 6;
            g_br.mf_sn = 1;
            g_br.mf = true;
            g_br.mf_id = rid;
            g_br.ff_at = g_br.e->now + g_br.ff_delay_ms;
            br_push(rid, ext, d8);
        }
        g_br.ff_delay_ms = ff_save;
        return;
    }
}

/* a booted car image: real or mock table, silent bus, batch mode, nothing requested yet */
static bool batch_env_cfg(const cn_dtab_t *tab, bool real_ecu, const cn_poller_cfg_t *cfg)
{
    penv_init(&E, tab, cfg);
    if (E.init_rc != CN_POLLER_OK) {
        return false;
    }
    memset(&g_br, 0, sizeof g_br);
    g_br.e = &E;
    if (real_ecu) {
        E.se.scripted = false;
        g_br.orig = E.mock.tx_hook;
        E.mock.tx_hook = br_tx_hook;
    }
    cn_fsm_set_silent_bus(&E.fsm, true);
    cn_fsm_set_batch_mode(&E.fsm, true);
    cn_mock_set_bus(&E.mock, 0, 14200);
    penv_run(&E, 3000);
    return true;
}

static bool batch_env(const cn_dtab_t *tab, bool real_ecu)
{
    return batch_env_cfg(tab, real_ecu, NULL);
}

static bool is_polling_now(const penv_t *e)
{
    return e->fsm.state == CN_ST_ACTIVE_POLLING || e->fsm.state == CN_ST_CHARGING_POLLING;
}

/* request one batch (the app's SetPollProfile) and run until polling has ended again; false when it never started or never ended */
static bool batch_request_and_run(uint8_t profile, uint32_t max_ms)
{
    cn_fsm_set_ble(&E.fsm, true, true);
    if (!cn_fsm_set_profile(&E.fsm, profile)) {
        return false;
    }
    bool started = false;
    for (uint32_t t = 0; t < max_ms; t += 100u) {
        penv_step(&E);
        if (is_polling_now(&E)) {
            started = true;
        } else if (started) {
            return true;
        }
    }
    return false;
}

static uint32_t br_count(uint16_t did)
{
    uint32_t c = 0;
    for (uint32_t i = 0; i < g_br.n && i < BR_MAX_LOG; i++) {
        c += g_br.log[i] == did ? 1u : 0u;
    }
    return c;
}

/* the batch is over: the FSM ended it by itself (BATCH_DONE, no fault) and nothing is sent for two minutes */
static void batch_assert_over_and_silent(void)
{
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT_EQ(E.fsm.stop_count, 1);
    CN_ASSERT(!E.fsm.fault_latched);
    CN_ASSERT(!E.fsm.gate.open);
    CN_ASSERT_EQ(E.mock.mode, CN_CAN_LISTEN_ONLY);
    uint32_t tx = E.tx_total;
    for (uint32_t t = 0; t < 120000u; t += 100u) {
        penv_step(&E);
        CN_ASSERT(!is_polling_now(&E));
    }
    CN_ASSERT_EQ(E.tx_total, tx);
    CN_ASSERT_EQ(penv_violations(&E), 0);
}

/* every DID of a column once, nothing else */
static void batch_assert_reads_exactly_the_set(uint8_t col)
{
    uint32_t want = 0;
    for (uint8_t i = 0; i < E.tab->n_dids; i++) {
        uint32_t c = br_count(E.tab->dids[i].did);
        if (E.tab->dids[i].interval_ms[col] != 0u) {
            CN_ASSERT_EQ(c, 1u);
            want++;
        } else {
            CN_ASSERT_EQ(c, 0u);
        }
    }
    CN_ASSERT_EQ(g_br.n, want);
}

static void batch_real_dashboard_reads_every_did_once_then_polling_ends(void)
{
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    batch_assert_reads_exactly_the_set((uint8_t)CN_PL_DASH);
    CN_ASSERT_EQ(g_br.n, 17u);                                  /* 2026-12-08: 13 old rows + 2AB8 + the three slow rows (1E2C, 1E2D, 2AB2) = 8.5 s at 500 ms */
    CN_ASSERT_EQ(E.pl.stats.requests, g_br.n);
    batch_assert_over_and_silent();
}

static void batch_real_driving_reads_only_the_ev_trip_set(void)
{
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DRIVING, 30000));
    batch_assert_reads_exactly_the_set((uint8_t)CN_PL_DRIVE);
    CN_ASSERT_EQ(g_br.n, 8u);                                   /* 2026-12-08: the EV-trip set plus battery temperatures, outside temperature and the energy content */
    CN_ASSERT_EQ(br_count(0x028Cu), 1u);                        /* SOC */
    CN_ASSERT_EQ(br_count(0x295Au), 1u);                        /* odometer */
    CN_ASSERT_EQ(br_count(0x2AB6u), 1u);                        /* range */
    CN_ASSERT_EQ(br_count(0xF40Du), 1u);                        /* speed */
    CN_ASSERT_EQ(br_count(0x1E0Eu) + br_count(0x1E0Fu) + br_count(0x2609u) + br_count(0x2AB8u), 4u);
    CN_ASSERT_EQ(br_count(0x1E3Bu) + br_count(0x1E3Du) + br_count(0x1E32u) + br_count(0x2AF7u), 0u);   /* HV voltage / current, energy counters, 12 V: not while driving */
    batch_assert_over_and_silent();
}

/* 10t: the DRIVING batch reads the values the app shows first and fastest first: SOC, speed, range, energy content, odometer, then the temperatures
 * (every DID once, none added, none dropped: batch_real_driving_reads_only_the_ev_trip_set pins the set). */
static void batch_real_driving_order_is_soc_speed_first_temperatures_last(void)
{
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DRIVING, 30000));
    const uint16_t want[8] = { 0x028Cu, 0xF40Du, 0x2AB6u, 0x2AB8u, 0x295Au, 0x2609u, 0x1E0Eu, 0x1E0Fu };
    CN_ASSERT_EQ(g_br.n, 8u);
    for (uint32_t i = 0; i < 8u; i++) {
        CN_ASSERT_EQ(g_br.log[i], want[i]);
    }
    batch_assert_over_and_silent();
}

/* 10t: the DASHBOARD order is the old one (the rank applies to DRIVING only) */
static void batch_real_dashboard_order_is_not_ranked(void)
{
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(g_br.n, 17u);
    CN_ASSERT_EQ(g_br.log[0], 0x295Au);                         /* the old rule, unchanged: the rotation starts after the idle row, the odometer is read first (no rank outside DRIVING) */
    CN_ASSERT_EQ(g_br.log[1], 0x2AB6u);
    batch_assert_over_and_silent();
}

static void batch_real_charging_reads_the_charging_column(void)
{
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_CHARGING, 30000));
    batch_assert_reads_exactly_the_set((uint8_t)CN_PL_CHG);
    batch_assert_over_and_silent();
}

/* 2026-12-04 (test in the car): SOC byte 0xF1 (dashboard 100 %) decodes to 100.4 % = raw 1004: that must read as 100.0 %, not INVALID;
 * the speed byte 0xFF is the car's "not available" marker: NA, not INVALID */
static void batch_real_soc_overshoot_is_100_percent_and_speed_ff_is_not_available(void)
{
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    g_br.fill_did = 0x028Cu;
    g_br.fill_val = 0xF1u;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(E.store.e[0x01].state, CN_Q_VALID);
    CN_ASSERT_EQ((uint32_t)E.store.e[0x01].val[0] | ((uint32_t)E.store.e[0x01].val[1] << 8), 1000u);   /* 100.0 % in 0.1 % units */
    batch_assert_over_and_silent();
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    g_br.fill_did = 0xF40Du;
    g_br.fill_val = 0xFFu;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(E.store.e[0x11].state, CN_Q_NA);
    /* a real overshoot stays a fault: 0xFF would be 108 % */
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    g_br.fill_did = 0x028Cu;
    g_br.fill_val = 0xFFu;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT(!E.store.e[0x01].seen);                       /* 2026-12-10l: not stored as INVALID: no data */
}

static void batch_a_refused_or_silent_did_does_not_hold_the_batch_open(void)
{
    /* a DID answered with an NRC: counted as read, backed off, the batch ends all the same */
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    g_br.nrc_did = 0x2AB6u;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    batch_assert_reads_exactly_the_set((uint8_t)CN_PL_DASH);
    CN_ASSERT(E.pl.stats.requests >= g_br.n);
    batch_assert_over_and_silent();
    /* a DID that never answers (timeout): the batch ends within the 15 s limit, by BATCH_DONE, and the DID was asked once */
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    g_br.silent_did = 0x295Au;
    uint32_t t0 = E.now;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT(E.now - t0 <= CN_BATCH_MAX_MS + 1000u);
    batch_assert_reads_exactly_the_set((uint8_t)CN_PL_DASH);
    batch_assert_over_and_silent();
    /* everything refused or silent: still one try per DID and the batch ends */
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    g_br.silent_did = 0x295Au;                               /* odometer: the only row of its ECU, so the rule "one timeout silences the ECU" cannot hide a row */
    g_br.nrc_did = 0xF40Du;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DRIVING, 30000));
    batch_assert_reads_exactly_the_set((uint8_t)CN_PL_DRIVE);
    batch_assert_over_and_silent();
}

static void batch_mock_table_batch_ends_by_itself_and_a_new_request_starts_a_new_batch(void)
{
    CN_ASSERT(batch_env(&cn_poller_mock_dtab, false));
    uint32_t n_dash = 0;
    for (uint8_t i = 0; i < E.tab->n_dids; i++) {
        n_dash += E.tab->dids[i].interval_ms[CN_PL_DASH] != 0u ? 1u : 0u;
    }
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(E.se.requests, n_dash);
    uint32_t tx = E.tx_total;
    penv_run(&E, 30000);
    CN_ASSERT_EQ(E.tx_total, tx);
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));   /* the second request: the second batch */
    CN_ASSERT_EQ(E.se.requests, 2u * n_dash);
    CN_ASSERT_EQ(E.fsm.stop_count, 2);
    CN_ASSERT_EQ(penv_violations(&E), 0);
}

/* the cell block and the DTC read are one-shot jobs the poller runs inside the polling; the batch must not end under them */
static void batch_cell_job_keeps_the_batch_open_until_done(void)
{
    CN_ASSERT(batch_env(&cn_poller_mock_dtab, false));
    static cn_cellpager_t pg;
    cn_cellpager_init(&pg);
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    for (uint32_t t = 0; t < 10000u && !is_polling_now(&E); t += 100u) {
        penv_step(&E);
    }
    CN_ASSERT(is_polling_now(&E));
    CN_ASSERT(cn_poller_cells_start(&E.pl, &pg));
    bool ran_after_reads = false;
    uint32_t guard = 0;
    while (is_polling_now(&E) && guard++ < 400u) {
        if (cn_poller_cells_state(&E.pl) == CN_CELLS_RUNNING && E.pl.q_n == 0u && E.pl.st == CN_PL_IDLE) {
            ran_after_reads = true;                         /* nothing else to do, yet the batch is still open */
        }
        penv_step(&E);
        if (cn_poller_cells_state(&E.pl) == CN_CELLS_RUNNING) {
            CN_ASSERT(is_polling_now(&E));                  /* never ended while the job runs */
        }
    }
    CN_ASSERT(!is_polling_now(&E));
    CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_DONE);   /* it completed before the end of the batch */
    CN_ASSERT_EQ(pg.count, 96);
    CN_ASSERT(ran_after_reads);
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);
    batch_assert_over_and_silent();
}

static void batch_dtc_job_keeps_the_batch_open_until_done(void)
{
    CN_ASSERT(batch_env(&cn_poller_mock_dtab, false));
    static const uint8_t rec[4] = { 0x12, 0x34, 0x56, 0x2F };
    memcpy(E.se.dtc_records, rec, sizeof rec);
    E.se.dtc_n = sizeof rec;
    E.se.delay_ms = 600;                                    /* the DTC answer is slow: the reads are long done when it arrives */
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, CN_PROFILE_DASHBOARD));
    for (uint32_t t = 0; t < 10000u && !is_polling_now(&E); t += 100u) {
        penv_step(&E);
    }
    CN_ASSERT(is_polling_now(&E));
    CN_ASSERT(cn_poller_dtc_start(&E.pl, 0));
    uint32_t guard = 0;
    while (is_polling_now(&E) && guard++ < 400u) {
        penv_step(&E);
        if (cn_poller_dtc_state(&E.pl) == CN_DTC_RUNNING) {
            CN_ASSERT(is_polling_now(&E));
        }
    }
    CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_DONE);
    uint16_t len = 0;
    const uint8_t *r = cn_poller_dtc_result(&E.pl, &len);
    CN_ASSERT(r != NULL && len == 7u && memcmp(&r[3], rec, 4) == 0);   /* 59 02 0C + the record */
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);
    batch_assert_over_and_silent();
}

/* ====================== 2026-12-08: interval honouring (B.5), the silent-ECU rule, CHARGE_POWER ====================== */

/* the DID column a request of this profile reads */
static uint8_t column_of(uint8_t profile)
{
    return profile == (uint8_t)CN_PROFILE_DRIVING ? (uint8_t)CN_PL_DRIVE : profile == (uint8_t)CN_PROFILE_CHARGING ? (uint8_t)CN_PL_CHG : (uint8_t)CN_PL_DASH;
}

static int row_of_did(const cn_dtab_t *t, uint16_t did)
{
    for (uint8_t i = 0; i < t->n_dids; i++) {
        if (t->dids[i].did == did) {
            return (int)i;
        }
    }
    return -1;
}

/* a car that stays awake (busy bus): no "sleep" between the batches, so only the intervals decide */
static bool honour_env(const cn_dtab_t *tab)
{
    if (!batch_env(tab, true)) {
        return false;
    }
    cn_mock_set_bus(&E.mock, 400, 14200);
    return true;
}

/* property over a mixed series of batches (profiles, gaps from 0.3 s to 700 s): a row is read when its last good answer is at least
 * interval - 1 s old (never earlier), a row that was not read was not due at the last request of the batch, a never answered row is read,
 * and a row with no interval in the profile is never read */
static void honour_property_no_early_read_and_no_missed_due_row(void)
{
    CN_ASSERT(honour_env(&cn_real_dtab));
    static const uint8_t prof[] = { 1, 1, 2, 3, 1, 2, 2, 3, 1, 1, 3, 2, 1, 3 };
    static const uint32_t gap[] = { 300, 3000, 7000, 12000, 400, 25000, 2500, 31000, 61000, 5000, 600, 9000, 700000, 20000 };
    bool have[CN_MAX_DIDS];
    uint32_t last[CN_MAX_DIDS];
    memset(have, 0, sizeof have);
    memset(last, 0, sizeof last);
    for (unsigned k = 0; k < sizeof prof; k++) {
        penv_run(&E, gap[k]);
        g_br.n = 0;
        uint32_t before = E.now;
        CN_ASSERT(batch_request_and_run(prof[k], 60000));
        CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);
        uint8_t col = column_of(prof[k]);
        bool read[CN_MAX_DIDS];
        memset(read, 0, sizeof read);
        uint32_t t_end = before;
        CN_ASSERT(g_br.n <= BR_MAX_LOG);
        for (uint32_t j = 0; j < g_br.n; j++) {
            int i = row_of_did(E.tab, g_br.log[j]);
            CN_ASSERT(i >= 0);
            uint32_t iv = E.tab->dids[i].interval_ms[col];
            CN_ASSERT(iv != 0u);                                     /* a row outside the profile is never read */
            CN_ASSERT(!read[i]);                                     /* once per batch */
            if (have[i]) {
                CN_ASSERT(g_br.t[j] - last[i] >= iv - 1000u);        /* never earlier than interval - 1 s after the last good answer */
            }
            read[i] = true;
            have[i] = true;
            last[i] = g_br.t[j];
            t_end = g_br.t[j];
        }
        for (uint8_t i = 0; i < E.tab->n_dids; i++) {
            uint32_t iv = E.tab->dids[i].interval_ms[col];
            if (iv == 0u || read[i]) {
                continue;
            }
            CN_ASSERT(have[i]);                                      /* a never answered row is always due */
            CN_ASSERT(t_end - last[i] < iv - 1000u);                 /* and a row that was skipped was not due yet */
        }
    }
    CN_ASSERT_EQ(penv_violations(&E), 0);
}

/* slow rows: read in the first batch, then not for 10 minutes (minus the 1 s slack) */
static void honour_slow_rows_are_read_every_ten_minutes(void)
{
    CN_ASSERT(honour_env(&cn_real_dtab));
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(br_count(0x1E2Cu) + br_count(0x1E2Du) + br_count(0x2AB2u), 3u);
    for (unsigned k = 1; k <= 8u; k++) {                                   /* 8 batches, a minute apart: 8 minutes */
        penv_run(&E, 60000);
        g_br.n = 0;
        CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
        CN_ASSERT_EQ(br_count(0x1E2Cu) + br_count(0x1E2Du) + br_count(0x2AB2u), 0u);
        CN_ASSERT_EQ(br_count(0x295Au), 1u);                               /* the 60 s odometer is due every minute */
    }
    penv_run(&E, 3 * 60000);                                               /* 10+ minutes after the first batch */
    g_br.n = 0;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(br_count(0x1E2Cu), 1u);
    CN_ASSERT_EQ(br_count(0x1E2Du), 1u);
    CN_ASSERT_EQ(br_count(0x2AB2u), 1u);
}

/* a copy of the real table with every polled interval at 60 s: a second batch is empty, a profile change does not clear anything, only the
 * car going to sleep (quiet bus) makes everything due again */
static cn_dtab_did_t g_hon_dids[22];
static cn_dtab_t g_hon_tab;

static void honour_times_survive_batches_profiles_and_off_and_reset_only_by_sleep(void)
{
    memcpy(g_hon_dids, cn_real_dtab.dids, sizeof g_hon_dids);
    for (unsigned i = 0; i < 22u; i++) {
        for (unsigned c = 0; c < 3u; c++) {
            g_hon_dids[i].interval_ms[c] = g_hon_dids[i].interval_ms[c] != 0u ? 60000u : 0u;
        }
    }
    g_hon_tab = cn_real_dtab;
    g_hon_tab.dids = g_hon_dids;
    CN_ASSERT(honour_env(&g_hon_tab));
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(g_br.n, 17u);
    /* an empty batch: nothing is sent, it ends at once with BATCH_DONE, no fault */
    for (unsigned k = 0; k < 3u; k++) {
        static const uint8_t pr[3] = { (uint8_t)CN_PROFILE_DASHBOARD, (uint8_t)CN_PROFILE_DRIVING, (uint8_t)CN_PROFILE_DASHBOARD };
        g_br.n = 0;
        uint32_t tx = E.tx_total, t0 = E.now;
        CN_ASSERT(batch_request_and_run(pr[k], 30000));
        CN_ASSERT_EQ(g_br.n, 0u);
        CN_ASSERT_EQ(E.tx_total, tx);
        CN_ASSERT(E.now - t0 <= 1000u);
        CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);
        CN_ASSERT(!E.fsm.fault_latched);
    }
    /* another profile: only the rows that were never read (the CHARGING-only rows) are due; the times of the others survived */
    g_br.n = 0;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_CHARGING, 30000));
    CN_ASSERT_EQ(g_br.n, 5u);
    CN_ASSERT_EQ(br_count(0x1E1Bu) + br_count(0x1DDAu) + br_count(0x1525u) + br_count(0x103Du) + br_count(0x1DA7u), 5u);
    /* the profile OFF in between changes nothing */
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, (uint8_t)CN_PROFILE_OFF));
    penv_run(&E, 3000);
    g_br.n = 0;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(g_br.n, 0u);
    /* the car goes to sleep (quiet bus): new cycle, everything is read again */
    cn_mock_set_bus(&E.mock, 0, 14200);
    penv_run(&E, 6000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    cn_mock_set_bus(&E.mock, 400, 14200);
    penv_run(&E, 3000);
    g_br.n = 0;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(g_br.n, 17u);
    /* age alone decides: a minute later the same 17 rows are due once more */
    penv_run(&E, 65000);
    g_br.n = 0;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(g_br.n, 17u);
    CN_ASSERT_EQ(penv_violations(&E), 0);
}

/* B.5.4: one timeout of an ECU silences its other rows for the rest of the batch */
static void honour_a_silent_ecu_costs_one_timeout_per_batch(void)
{
    /* the OBC (744) of a car without a charge session, CHARGING batch: 8 rows of the other ECUs + ONE request to 744 */
    CN_ASSERT(honour_env(&cn_real_dtab));
    g_br.silent_ecu_on = true;
    g_br.silent_ecu = 4;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_CHARGING, 40000));
    uint32_t t0 = E.now;
    uint32_t obc = br_count(0x1DDAu) + br_count(0x1525u) + br_count(0x103Du) + br_count(0x1DA7u);
    CN_ASSERT_EQ(obc, 1u);
    CN_ASSERT_EQ(g_br.n, 9u);
    CN_ASSERT(E.now - t0 <= CN_BATCH_MAX_MS);
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);
    CN_ASSERT(!E.fsm.fault_latched);
    CN_ASSERT_EQ(E.pl.stats.timeouts, 1u);
    /* the same batch again: at most one request to the OBC (the rows of its ECU were never answered, so they are due), the rest not due yet */
    g_br.n = 0;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_CHARGING, 40000));
    CN_ASSERT(br_count(0x1DDAu) + br_count(0x1525u) + br_count(0x103Du) + br_count(0x1DA7u) <= 1u);
    CN_ASSERT_EQ(penv_violations(&E), 0);
    /* the BMS silent in a DASHBOARD batch: one BMS request, all the rows of the other ECUs are still read */
    CN_ASSERT(honour_env(&cn_real_dtab));
    g_br.silent_ecu_on = true;
    g_br.silent_ecu = 0;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 40000));
    uint32_t bms = 0, other = 0;
    for (uint32_t j = 0; j < g_br.n; j++) {
        int i = row_of_did(E.tab, g_br.log[j]);
        CN_ASSERT(i >= 0);
        if (E.tab->dids[i].ecu == 0u) {
            bms++;
        } else {
            other++;
        }
    }
    CN_ASSERT_EQ(bms, 1u);
    CN_ASSERT_EQ(other, 6u);                                       /* 295A, 2AB6, 2609, 2AF7, 2AB8, 2AB2 */
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);
    CN_ASSERT_EQ(E.pl.stats.timeouts, 1u);
    CN_ASSERT_EQ(penv_violations(&E), 0);
}

/* a refusal is NOT silence: the other rows of that ECU are still read */
static void honour_a_refused_row_does_not_silence_its_ecu(void)
{
    CN_ASSERT(honour_env(&cn_real_dtab));
    g_br.nrc_did = 0x1E3Bu;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 40000));
    CN_ASSERT_EQ(g_br.n, 17u);
    CN_ASSERT_EQ(E.pl.stats.timeouts, 0u);
}

/* CHARGE_POWER 0x14 = max(0, -HV_POWER), same source and receive time as the power */
static void set_hv(uint16_t u16_v, const uint8_t i5[5])
{
    g_br.n_ovr = 0;
    g_br.ovr[0].did = 0x1E3Bu;
    g_br.ovr[0].n = 2;
    g_br.ovr[0].d[0] = (uint8_t)(u16_v >> 8);
    g_br.ovr[0].d[1] = (uint8_t)(u16_v & 0xFFu);
    g_br.ovr[1].did = 0x1E3Du;
    g_br.ovr[1].n = 5;
    memcpy(g_br.ovr[1].d, i5, 5);
    g_br.n_ovr = 2;
}

static int32_t s16_of_store(uint8_t id) { return (int16_t)cn_get_u16(E.store.e[id].val); }

static void derive_charge_power_is_max_zero_minus_hv_power(void)
{
    /* charging: 361.5 V x -7.4 A = -2.68 kW (1E3B 05A6, 1E3D 00 02 4C D8 00 = 150744) -> HV_POWER -268, CHARGE_POWER 268 (0.01 kW) */
    static const uint8_t chg[5] = { 0x00, 0x02, 0x4C, 0xD8, 0x00 };
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    set_hv(0x05A6u, chg);
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(E.store.e[0x05].state, CN_Q_VALID);
    CN_ASSERT_EQ(s16_of_store(0x05), -268);
    CN_ASSERT_EQ(E.store.e[0x14].state, CN_Q_VALID);
    CN_ASSERT_EQ(s16_of_store(0x14), 268);
    CN_ASSERT_EQ(E.store.e[0x14].source, (uint8_t)CN_SRC_DERIVED);
    CN_ASSERT_EQ(E.store.e[0x14].rx_ms, E.store.e[0x05].rx_ms);            /* the receive time of the power, never the time of the derivation */
    /* driving: positive power (out of the pack) = not charging = 0, still VALID */
    static const uint8_t drv[5] = { 0x00, 0x02, 0x45, 0xC8, 0x00 };         /* 148936 -> +10.6 A */
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    set_hv(0x05A6u, drv);
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(s16_of_store(0x05), 383);
    CN_ASSERT_EQ(E.store.e[0x14].state, CN_Q_VALID);
    CN_ASSERT_EQ(s16_of_store(0x14), 0);
    /* zero current */
    static const uint8_t zer[5] = { 0x00, 0x02, 0x49, 0xF0, 0x00 };
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    set_hv(0x05A6u, zer);
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(s16_of_store(0x05), 0);
    CN_ASSERT_EQ(E.store.e[0x14].state, CN_Q_VALID);
    CN_ASSERT_EQ(s16_of_store(0x14), 0);
    /* a stale input: the current is not read in the next batch (refused), the voltage is: the two are no longer from the same read cycle,
     * 2026-12-10l: 6 s apart is outside the 5 s window, so the power AND the charge power keep their previous value (never INVALID, never a new number from half old data) */
    CN_ASSERT(honour_env(&cn_real_dtab));
    set_hv(0x05A6u, chg);
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(E.store.e[0x14].state, CN_Q_VALID);
    cn_sigentry_t p0 = E.store.e[0x05], c0 = E.store.e[0x14];
    penv_run(&E, 6000);
    g_br.nrc_did = 0x1E3Du;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT(memcmp(&E.store.e[0x05], &p0, sizeof p0) == 0);
    CN_ASSERT(memcmp(&E.store.e[0x14], &c0, sizeof c0) == 0);
    CN_ASSERT(E.store.e[0x05].state != CN_Q_INVALID && E.store.e[0x14].state != CN_Q_INVALID);
    /* an implausible voltage: dropped, the power keeps its value */
    CN_ASSERT(honour_env(&cn_real_dtab));
    set_hv(0x05A6u, chg);
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    penv_run(&E, 6000);
    p0 = E.store.e[0x05];
    set_hv(0x0000u, chg);
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT(E.store.e[0x03].state != CN_Q_INVALID);
    CN_ASSERT(E.store.e[0x05].state != CN_Q_INVALID && E.store.e[0x14].state != CN_Q_INVALID);
    CN_ASSERT(E.store.e[0x05].state == CN_Q_VALID && E.store.e[0x05].val[0] == p0.val[0] && E.store.e[0x05].val[1] == p0.val[1]);
}

/* 2026-12-10l (owner: "HV power" / "Charging power" showed "invalid kW"): V (1E3B) and I (1E3D) are two reads 0.5..1.5 s apart and a batch can stop
 * between them. (a) V then I more than 1 s apart (1.2 s) gives a power; (b) a batch that stops after V (the current is refused) keeps a value; in no case is
 * HV_POWER / CHARGE_POWER INVALID */
static void power_never_invalid_when_v_and_i_are_apart_or_the_batch_stops(void)
{
    static const uint8_t chg[5] = { 0x00, 0x02, 0x4C, 0xD8, 0x00 };           /* -7.4 A */
    cn_poller_cfg_t cfg;
    cn_poller_cfg_default(&cfg);
    cfg.allow_mock = true;
    cfg.min_gap_ms = 1500;                                                     /* the requests start 1.5 s apart: V and I are read more than 1 s apart */
    CN_ASSERT(batch_env_cfg(&cn_real_dtab, true, &cfg));
    cn_mock_set_bus(&E.mock, 400, 14200);
    set_hv(0x05A6u, chg);
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 120000));
    int ia = -1, ib = -1;
    for (uint32_t j = 0; j < g_br.n; j++) {
        if (g_br.log[j] == 0x1E3Bu) { ia = (int)j; }
        if (g_br.log[j] == 0x1E3Du) { ib = (int)j; }
    }
    CN_ASSERT(ia >= 0 && ib >= 0);
    CN_ASSERT((int32_t)(E.store.e[0x04].rx_ms - E.store.e[0x03].rx_ms) > 1000 || (int32_t)(E.store.e[0x03].rx_ms - E.store.e[0x04].rx_ms) > 1000);   /* the old 1 s rule would have failed here */
    CN_ASSERT_EQ(E.store.e[0x05].state, CN_Q_VALID);                           /* (a) */
    CN_ASSERT_EQ(s16_of_store(0x05), -268);
    CN_ASSERT_EQ(E.store.e[0x14].state, CN_Q_VALID);
    CN_ASSERT_EQ(s16_of_store(0x14), 268);
    cn_sigentry_t p0 = E.store.e[0x05];
    penv_run(&E, 3000);
    set_hv(0x05B0u, chg);                                                      /* the voltage moved */
    g_br.nrc_did = 0x1E3Du;                                                    /* (b) the batch gets V and then no I */
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT(E.store.e[0x05].state != CN_Q_INVALID && E.store.e[0x14].state != CN_Q_INVALID);
    CN_ASSERT(E.store.e[0x05].seen && E.store.e[0x14].seen);
    CN_ASSERT(E.store.e[0x05].rx_ms >= p0.rx_ms);
    g_br.nrc_did = 0u;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(E.store.e[0x05].state, CN_Q_VALID);
    CN_ASSERT_EQ(E.store.e[0x14].state, CN_Q_VALID);
}

/* review 08b S1: 24 DASHBOARD batches at the 5 s app tick with honouring on: 1E3B (HV voltage) and 1E3D (HV current) form a pair: whenever
 * one of them is read the other is read in the same batch, back to back, so HV_POWER and CHARGE_POWER (derived from both) never go INVALID */
static void honour_hv_voltage_and_current_are_read_as_a_pair_at_the_5s_tick(void)
{
    static const uint8_t chg[5] = { 0x00, 0x02, 0x4C, 0xD8, 0x00 };
    CN_ASSERT(honour_env(&cn_real_dtab));
    set_hv(0x05A6u, chg);
    uint32_t reads = 0;
    for (unsigned k = 0; k < 24u; k++) {
        uint32_t t_req = E.now;
        g_br.n = 0;
        CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
        CN_ASSERT(g_br.n <= BR_MAX_LOG);
        int ia = -1, ib = -1;
        for (uint32_t j = 0; j < g_br.n; j++) {
            if (g_br.log[j] == 0x1E3Bu) { ia = (int)j; }
            if (g_br.log[j] == 0x1E3Du) { ib = (int)j; }
        }
        CN_ASSERT_EQ(ia >= 0, ib >= 0);                                        /* both or none, in the same batch */
        if (ia >= 0) {
            reads++;
            CN_ASSERT(ia - ib == 1 || ib - ia == 1);                           /* back to back */
            CN_ASSERT(g_br.t[ia] - g_br.t[ib] <= 1000u || g_br.t[ib] - g_br.t[ia] <= 1000u);
            CN_ASSERT_EQ(E.store.e[0x05].state, CN_Q_VALID);
            CN_ASSERT_EQ(E.store.e[0x14].state, CN_Q_VALID);
        }
        if (k == 0u) {
            CN_ASSERT(ia >= 0);
        }
        CN_ASSERT_EQ(E.store.e[0x05].state, CN_Q_VALID);                       /* never INVALID, in no batch */
        CN_ASSERT_EQ(E.store.e[0x14].state, CN_Q_VALID);
        uint32_t tick = 4700u + (k % 3u) * 300u;                                   /* 4.7 s, 5.0 s, 5.3 s: a few hundred ms of jitter of the app tick */
        if ((int32_t)(t_req + tick - E.now) > 0) {
            penv_run(&E, t_req + tick - E.now);
        }
    }
    CN_ASSERT(reads >= 12u);                                                    /* 1 s interval rows: read in about every second batch or better */
    CN_ASSERT_EQ(penv_violations(&E), 0);
}


/* review 08b S3: a drive / charge STATE DID is exempt from interval honouring and from the silent-ECU rule (table with state DIDs: the mock table) */
static void honour_state_dids_are_read_in_every_batch_and_never_silenced(void)
{
    const uint16_t drive_did = (uint16_t)CN_PM_DID_BASE, charge_did = (uint16_t)(CN_PM_DID_BASE + 1u), soc_did = (uint16_t)(CN_PM_DID_BASE + 3u);
    CN_ASSERT(batch_env(&cn_poller_mock_dtab, true));
    CN_ASSERT_EQ(E.pl.drive_did, CN_PM_DRIVE);
    CN_ASSERT_EQ(E.pl.charge_did, CN_PM_CHARGE);
    cn_mock_set_bus(&E.mock, 400, 14200);
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(br_count(soc_did), 1u);
    /* 0.2 s later: the 5 s state row (CHARGE_STATE) and the 1 s one are read again, the 5 s SOC row is honoured (not due) */
    penv_run(&E, 200);
    g_br.n = 0;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT_EQ(br_count(drive_did), 1u);
    CN_ASSERT_EQ(br_count(charge_did), 1u);
    CN_ASSERT_EQ(br_count(soc_did), 0u);
    /* the silent-ECU rule: the charge state row is in a failure backoff when the batch starts (refused in the batch before), then a silent
     * non-state row times out: the state row must not be marked "tried" by that timeout (it is not silenced) */
    CN_ASSERT(batch_env(&cn_poller_mock_dtab, true));
    cn_mock_set_bus(&E.mock, 400, 14200);
    g_br.nrc_did = charge_did;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    CN_ASSERT(E.pl.did[CN_PM_CHARGE].fail_streak > 0u);
    penv_run(&E, 1000);
    g_br.nrc_did = 0;
    g_br.silent_did = (uint16_t)(CN_PM_DID_BASE + 2u);
    uint32_t to0 = E.pl.stats.timeouts;
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, (uint8_t)CN_PROFILE_DASHBOARD));
    for (uint32_t t = 0; t < 30000u && E.pl.stats.timeouts == to0; t += 100u) {
        penv_step(&E);
    }
    CN_ASSERT_EQ(E.pl.stats.timeouts, to0 + 1u);
    CN_ASSERT(!E.pl.did[CN_PM_CHARGE].tried);
    CN_ASSERT_EQ(penv_violations(&E), 0);
}


/* ====================== 2026-12-08: the cell range (1E40..1EAB), validation and the chunked cell job ====================== */

/* ---- table: CELLRANGE validation (change spec B.6) ---- */

static cn_dtab_did_t g_cr_dids[22];
static cn_dtab_t g_cr_tab;

static void cr_reset(void)
{
    memcpy(g_cr_dids, cn_real_dtab.dids, sizeof g_cr_dids);
    g_cr_tab = cn_real_dtab;
    g_cr_tab.dids = g_cr_dids;
}


/* 10v (car test 10u, B4: 0x04 answered 0x84 although the app saw state 3): the replay. Real table, real-ish ECU, the app taps every 5 s: a batch started
 * [0x01, 1] a few seconds after the previous one reads nothing that is not yet due again (the interval-honouring rule, "a batch reads only what is due"), so it
 * ENDS AFTER ABOUT A SECOND (BATCH_DONE) and the core rests in state 2 for the 2 s of quiet, then state 1. The parser takes a 0x04 in states 2, 3, 4 and in 1 only
 * with a read outstanding: the window in which a 0x04 is accepted closes a few seconds after the start write, whatever the Status said. */
static cn_ctl_result_t ctl_dtc_now(cn_ctl_limiter_t *lim, uint32_t now_ms, uint8_t ecu)
{
    cn_ctl_ctx_t c;
    memset(&c, 0, sizeof c);
    c.adapter_state = (uint8_t)E.fsm.state;
    c.car_locked = cn_fsm_lock_gate(&E.fsm) != 0u;
    c.capabilities = CN_CAP_DTC_READ | CN_CAP_CELL_BLOCK;
    const uint8_t w[2] = { CN_CTL_OP_REQUEST_DTC, ecu };
    return cn_ctl_parse(lim, &c, w, sizeof w, now_ms);
}

static void batch_dtc_0x04_window_after_a_start_that_reads_nothing_new_closes_in_seconds(void)
{
    CN_ASSERT(batch_env(&cn_real_dtab, true));
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 60000));     /* the first batch reads every row once */
    penv_run(&E, 5000);                                                         /* the next tap, 5 s later */
    cn_ctl_limiter_t lim;
    cn_ctl_limiter_init(&lim);
    CN_ASSERT(cn_fsm_set_profile(&E.fsm, (uint8_t)CN_PROFILE_DASHBOARD));
    uint32_t first_polling = 0, last_ok = 0, first_refused = 0;
    uint32_t tx0 = E.tx_total;
    for (uint32_t t = 0; t < 12000u; t += 100u) {
        penv_step(&E);
        cn_ctl_limiter_t probe = lim;                                           /* a probe: the real write would move the spacing timers */
        cn_ctl_result_t r = ctl_dtc_now(&probe, 100000u + t, 0);
        if (E.fsm.state == CN_ST_ACTIVE_POLLING && first_polling == 0u) {
            first_polling = t + 100u;
        }
        if (r.att_err == CN_ATT_OK) {
            last_ok = t + 100u;
        } else if (first_refused == 0u) {
            CN_ASSERT_EQ(r.att_err, CN_ATT_ERR_STATE);                          /* 0x84, not a spacing refusal */
            CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);                /* exactly the rest state 1 */
            first_refused = t + 100u;
        }
    }
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);
    {
        uint32_t age = 0;
        CN_ASSERT_EQ(cn_fsm_stop_age(&E.fsm, &age), (uint8_t)CN_STOP_BATCH_DONE);       /* the refusal record of the BLE task: reason and age of the last batch end */
        CN_ASSERT(age <= 12000u - 3700u + 200u && age >= 100u);
    }
    CN_ASSERT(first_polling != 0u && first_polling <= 400u);                    /* state 3 is visible within a few ticks of the start write */
    CN_ASSERT(E.tx_total - tx0 < 40u);                                          /* a short batch (the rows still due), not a full pass */
    CN_ASSERT(last_ok >= first_polling);                                        /* accepted while the batch runs and in the 2 s of state 2 after it */
    CN_ASSERT(first_refused != 0u && first_refused == last_ok + 100u);          /* then refused for good: the window is [start, first_refused) */
    CN_ASSERT(first_refused <= 4500u);                                          /* a 0x04 written more than about 4 s after the start write meets 0x84 (car log: 3.9 .. 7.1 s) */
    CN_ASSERT(first_refused >= 3000u);
    CN_ASSERT_EQ(penv_violations(&E), 0);
}
static void cellrange_validation(void)
{
    cr_reset();
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_OK);
    CN_ASSERT_EQ((uint32_t)g_cr_tab.cellrange.did_first, 0x1E40u);
    CN_ASSERT_EQ((uint32_t)g_cr_tab.cellrange.count, 108u);
    CN_ASSERT_EQ((uint32_t)g_cr_tab.cellrange.ecu, 0u);
    CN_ASSERT_EQ((uint32_t)g_cr_tab.cellrange.rsp_len, 2u);
    CN_ASSERT_EQ((uint32_t)g_cr_tab.cells.count, 108u);
    /* the count must be the cell count of the table, both ways */
    g_cr_tab.cells.count = 107;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    cr_reset();
    g_cr_tab.cellrange.count = 107;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    cr_reset();
    g_cr_tab.cells.count = 0;                                         /* a range without cells */
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    cr_reset();
    g_cr_tab.cellrange.count = 0;                                     /* cells without a range and without pages */
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    /* the limit CN_CELL_MAX = 112 and one more */
    cr_reset();
    g_cr_tab.cells.count = 112;
    g_cr_tab.cellrange.count = 112;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_OK);
    g_cr_tab.cells.count = 113;
    g_cr_tab.cellrange.count = 113;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    /* DID 0, wrap past 0xFFFE, the last range that still fits */
    cr_reset();
    g_cr_tab.cellrange.did_first = 0;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    g_cr_tab.cellrange.did_first = 0xFFF0u;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);          /* 108 cells wrap */
    g_cr_tab.cellrange.did_first = (uint16_t)(0xFFFEu - 107u);
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_OK);                  /* ends at 0xFFFE */
    g_cr_tab.cellrange.did_first = (uint16_t)(0xFFFEu - 106u);
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);          /* would reach 0xFFFF */
    /* a real ECU */
    cr_reset();
    g_cr_tab.cellrange.ecu = 5;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    g_cr_tab.cellrange.ecu = 4;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_OK);
    /* one cell per DID: the answer length is the rule's offset + len and nothing else */
    cr_reset();
    g_cr_tab.cellrange.rsp_len = 4;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    g_cr_tab.cellrange.rsp_len = 1;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    g_cr_tab.cellrange.rsp_len = 0;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    cr_reset();
    g_cr_tab.cells.rule.offset = 1;                                   /* rule 1 + 2 bytes, answer 2 bytes */
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_CELLS);
    g_cr_tab.cellrange.rsp_len = 3;                                   /* now consistent */
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_OK);
    /* an exact row inside the range (first, last, middle), and right next to it (fine) */
    static const uint16_t inside[3] = { 0x1E40u, 0x1EABu, 0x1E61u };
    for (unsigned i = 0; i < 3u; i++) {
        cr_reset();
        g_cr_dids[11].did = inside[i];
        CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_DID);
    }
    cr_reset();
    g_cr_dids[11].did = 0x1E3Fu;
    g_cr_dids[10].did = 0x1EACu;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_OK);
    /* provenance is checked like a row: TBM and MOCK never pass for a real table, MOCK only when mock data is allowed */
    cr_reset();
    g_cr_tab.cellrange.prov = (uint8_t)CN_PROV_TBM;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_TBM);
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, true), CN_DTAB_ERR_TBM);
    g_cr_tab.cellrange.prov = (uint8_t)CN_PROV_MOCK;
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_MOCK);
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, true), CN_DTAB_OK);
    g_cr_tab.cellrange.prov = 7;                                      /* any undefined value is TBM */
    CN_ASSERT_EQ(cn_dtab_validate(&g_cr_tab, false), CN_DTAB_ERR_TBM);
    /* a range AND CELLPAGE rows: refused (the mock table has 96 cells in pages) */
    static cn_dtab_t mt;
    mt = cn_poller_mock_dtab;
    CN_ASSERT_EQ(cn_dtab_validate(&mt, true), CN_DTAB_OK);
    mt.cellrange.did_first = 0x2000u;
    mt.cellrange.count = 96;
    mt.cellrange.ecu = 0;
    mt.cellrange.rsp_len = 2;
    mt.cellrange.prov = (uint8_t)CN_PROV_MOCK;
    CN_ASSERT_EQ(cn_dtab_validate(&mt, true), CN_DTAB_ERR_CELLS);
    /* the CSV loader has no keyword for a range: a range exists only as a compiled constant */
    static cn_dtab_store_t st;
    static const char csv[] = "# carnav-dtab proto=1\ncellrange,7744,96,0,2,MOCK\n";
    cn_dload_result_t lr = cn_dtab_load_csv(csv, sizeof csv - 1u, &st);
    CN_ASSERT_EQ(lr.err, CN_DLOAD_ERR_KIND);
    CN_ASSERT_EQ((uint32_t)st.tab.cellrange.count, 0u);
}

static void cellrange_reaches_the_gate_core_and_the_poller_checks_it(void)
{
    cn_did_t core[CN_MAX_DIDS];
    cn_tables_t ct;
    CN_ASSERT_EQ(cn_dtab_make_core(&cn_real_dtab, core, &ct), 0);
    CN_ASSERT_EQ((uint32_t)ct.range.did_first, 0x1E40u);
    CN_ASSERT_EQ((uint32_t)ct.range.count, 108u);
    CN_ASSERT_EQ((uint32_t)ct.range.ecu, 0u);
    CN_ASSERT(cn_tables_valid(&ct));
    /* a table without a range gives the core no range, whatever else the struct holds */
    CN_ASSERT_EQ(cn_dtab_make_core(&cn_poller_mock_dtab, core, &ct), 0);
    CN_ASSERT_EQ((uint32_t)ct.range.count, 0u);
    CN_ASSERT_EQ((uint32_t)ct.range.did_first, 0u);
    /* the whitelist built from the REAL table: edges, every other ECU, read-only mode */
    CN_ASSERT_EQ(cn_dtab_make_core(&cn_real_dtab, core, &ct), 0);
    static const struct { uint16_t did; bool in; } k[] = {
        { 0x1E3E, false }, { 0x1E3F, false }, { 0x1E40, true }, { 0x1E61, true }, { 0x1EAB, true }, { 0x1EAC, false }, { 0x1EAD, false },
        { 0x1EAE, false }, { 0x1EBD, false },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) {
        uint8_t rq[3] = { 0x22, (uint8_t)(k[i].did >> 8), (uint8_t)(k[i].did & 0xFFu) };
        for (uint8_t ecu = 0; ecu < 5u; ecu++) {
            cn_gate_result_t r = cn_uds_whitelist_check_ro(&ct, ecu, rq, 3, true);
            if (k[i].in && ecu == 0u) {
                CN_ASSERT_EQ(r, CN_GATE_OK);
            } else {
                CN_ASSERT_EQ(r, CN_GATE_DENY_DID);          /* outside the range, or the range DID on the wrong ECU: refused */
            }
        }
    }
    /* the polled rows next to it are still exact rows of their own ECUs */
    const uint8_t r3b[3] = { 0x22, 0x1E, 0x3B }, r1e[3] = { 0x22, 0x1E, 0x1B };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&ct, 0, r3b, 3, true), CN_GATE_OK);
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&ct, 0, r1e, 3, true), CN_GATE_OK);
    /* no write, no routine, not even a range DID in them */
    const uint8_t w[5] = { 0x2E, 0x1E, 0x61, 0x0B, 0x25 }, rc[4] = { 0x31, 0x01, 0x1E, 0x61 };
    CN_ASSERT(cn_uds_whitelist_check_ro(&ct, 0, w, sizeof w, true) != CN_GATE_OK);
    CN_ASSERT(cn_uds_whitelist_check_ro(&ct, 0, rc, sizeof rc, false) != CN_GATE_OK);

    /* the poller refuses a safety core whose gate range differs from the table's cell range (init is the check) */
    penv_init(&E, &cn_real_dtab, NULL);
    CN_ASSERT_EQ(E.init_rc, CN_POLLER_OK);
    CN_ASSERT_EQ((uint32_t)E.core.range.count, 108u);
    cn_poller_cfg_t cfg;
    cn_poller_cfg_default(&cfg);
    cfg.allow_mock = true;
    uint16_t f0 = E.core.range.did_first;
    uint8_t c0 = E.core.range.count, e0 = E.core.range.ecu;
    E.core.range.did_first = (uint16_t)(f0 + 1u);
    CN_ASSERT_EQ(cn_poller_init(&E.pl, &E.fsm, &cn_real_dtab, &E.store, &cfg), CN_POLLER_ERR_CORE_MISMATCH);
    E.core.range.did_first = f0;
    E.core.range.ecu = 1;
    CN_ASSERT_EQ(cn_poller_init(&E.pl, &E.fsm, &cn_real_dtab, &E.store, &cfg), CN_POLLER_ERR_CORE_MISMATCH);
    E.core.range.ecu = e0;
    E.core.range.count = 0;                                   /* the gate would refuse every cell */
    CN_ASSERT_EQ(cn_poller_init(&E.pl, &E.fsm, &cn_real_dtab, &E.store, &cfg), CN_POLLER_ERR_CORE_MISMATCH);
    E.core.range.count = 109;                                 /* the gate would allow a DID the table never reads */
    CN_ASSERT_EQ(cn_poller_init(&E.pl, &E.fsm, &cn_real_dtab, &E.store, &cfg), CN_POLLER_ERR_CORE_MISMATCH);
    E.core.range.count = c0;
    CN_ASSERT_EQ(cn_poller_init(&E.pl, &E.fsm, &cn_real_dtab, &E.store, &cfg), CN_POLLER_OK);
}

/* ---- the job ---- */

static cn_cellpager_t g_pg;
static uint32_t g_chunk_log0;                 /* index into the request log where the cells of the running chunk begin */

static bool cells_env(void)
{
    cn_poller_cfg_t cfg;
    cn_poller_cfg_default(&cfg);
    cfg.allow_mock = true;
    cfg.min_gap_ms = 500;                     /* as in the car */
    if (!batch_env_cfg(&cn_real_dtab, true, &cfg)) {
        return false;
    }
    cn_mock_set_bus(&E.mock, 400, 14200);     /* the car stays awake: no sleep cycle between the chunks */
    for (unsigned i = 0; i < CN_CELL_MAX; i++) {
        g_br.cell_raw[i] = (uint16_t)(0x0B25u + i % 7u);       /* 0B25 -> 3853 mV ... */
    }
    g_br.cell_raw[33] = 0x0B1C;                                /* cell 34 = DID 1E61 = 3844 mV, the lowest cell of the capture */
    cn_cellpager_init(&g_pg);
    return true;
}

static uint16_t exp_mv(unsigned i) { return (uint16_t)(1000u + g_br.cell_raw[i]); }

/* the app: SetPollProfile(DASHBOARD), wait for the polling session, RequestCellBlock */
static bool cells_chunk_begin(void)
{
    cn_fsm_set_ble(&E.fsm, true, true);
    if (!cn_fsm_set_profile(&E.fsm, (uint8_t)CN_PROFILE_DASHBOARD)) {
        return false;
    }
    g_br.n = 0;
    bool up = false;
    for (uint32_t t = 0; t < 10000u; t += 100u) {
        penv_step(&E);
        if (is_polling_now(&E) && E.pl.session) {
            up = true;
            break;
        }
    }
    if (!up) {
        return false;
    }
    g_chunk_log0 = g_br.n;
    return cn_poller_cells_start(&E.pl, &g_pg);
}

static bool cells_chunk_finish(uint32_t max_ms)
{
    for (uint32_t t = 0; t < max_ms; t += 100u) {
        penv_step(&E);
        if (!is_polling_now(&E)) {
            return true;
        }
    }
    return false;
}

typedef struct {
    uint8_t pages, count, attempted;
    bool complete;
    uint32_t t_ms;
    uint16_t cells[CN_CELL_MAX];
} chunk_t;

/* every page of a chunk: 42 bytes, 7 pages of 108 cells, the same trailer and time on all of them */
static void read_chunk(chunk_t *c)
{
    memset(c, 0, sizeof *c);
    uint8_t b[CN_CELLBLOCK_PAGE_LEN_TRAILER];
    while (cn_cellpager_active(&g_pg)) {
        CN_ASSERT_EQ(cn_cellpager_next(&g_pg, b, sizeof b), 42);
        CN_ASSERT_EQ(b[0], 1);
        CN_ASSERT_EQ(b[1], c->pages);
        CN_ASSERT_EQ(b[2], 7);
        CN_ASSERT_EQ(b[3], 108);
        if (c->pages == 0u) {
            c->attempted = b[40];
            c->complete = (b[41] & 1u) != 0u;
            c->t_ms = cn_get_u32(&b[4]);
        } else {
            CN_ASSERT_EQ(b[40], c->attempted);
            CN_ASSERT_EQ((b[41] & 1u) != 0u, c->complete);
            CN_ASSERT(cn_get_u32(&b[4]) == c->t_ms);
        }
        for (unsigned i = 0; i < 16u; i++) {
            unsigned idx = (unsigned)c->pages * 16u + i;
            if (idx < CN_CELL_MAX) {
                c->cells[idx] = cn_get_u16(&b[8 + 2u * i]);
            }
        }
        c->pages++;
        c->count = b[3];
    }
}

static bool did_in_cell_range(uint16_t did)
{
    return did >= 0x1E40u && did <= 0x1EABu;
}

/* one complete check: chunks of about 20 cells, one per requested batch, 2.1 s apart, 108 cells in 6 batches under the 15 s cap */
static void cellrange_full_pass_in_six_chunks(void)
{
    CN_ASSERT(cells_env());
    uint32_t chunks = 0, last_attempted = 0, t_first = 0;
    bool complete = false;
    while (!complete && chunks < 12u) {
        uint32_t t0 = E.now;
        CN_ASSERT(cells_chunk_begin());
        CN_ASSERT(cells_chunk_finish(20000));
        CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);            /* a normal end of the batch, no other stop */
        CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);
        CN_ASSERT(!E.fsm.fault_latched);
        CN_ASSERT(E.now - t0 < CN_BATCH_MAX_MS);                               /* every chunk is its own batch, under the 15 s cap */
        CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_DONE);
        /* while the job ran nothing periodic was read: every request after the start was a cell DID of the range */
        CN_ASSERT(g_br.n <= BR_MAX_LOG);
        for (uint32_t j = g_chunk_log0; j < g_br.n; j++) {
            CN_ASSERT(did_in_cell_range(g_br.log[j]));
        }
        chunk_t c;
        CN_ASSERT(cn_cellpager_active(&g_pg));
        read_chunk(&c);
        CN_ASSERT_EQ(c.pages, 7);
        CN_ASSERT_EQ(c.count, 108);
        CN_ASSERT(c.attempted > last_attempted);                               /* progress in every chunk */
        CN_ASSERT(c.attempted - last_attempted <= 21u);                        /* about 20 cells at 500 ms in 10 s */
        CN_ASSERT(c.attempted - last_attempted >= 8u);
        if (chunks == 0u) {
            t_first = c.t_ms;
        }
        CN_ASSERT(c.t_ms == t_first);                                          /* one pass: the same read time on every chunk */
        CN_ASSERT_EQ(g_br.n - g_chunk_log0, c.attempted - last_attempted);    /* one read per cell, the cursor continued where it stopped */
        CN_ASSERT_EQ(g_br.log[g_chunk_log0], (uint16_t)(0x1E40u + last_attempted));
        for (unsigned i = 0; i < 108u; i++) {                                  /* ALL cells of the pass so far, the rest unread */
            CN_ASSERT_EQ(c.cells[i], i < c.attempted ? exp_mv(i) : 0xFFFFu);
        }
        CN_ASSERT_EQ(c.cells[0], 3853);                                        /* the bytes 0B25 of the capture */
        if (c.attempted > 33u) {
            CN_ASSERT_EQ(c.cells[33], 3844);                                   /* 0B1C = cell 34 = DID 1E61, the lowest cell */
        } else {
            CN_ASSERT_EQ(c.cells[33], 0xFFFFu);
        }
        last_attempted = c.attempted;
        complete = c.complete;
        CN_ASSERT_EQ(complete, c.attempted == 108u);
        chunks++;
        penv_run(&E, 2100);                                                    /* the app waits >= 2.1 s between two cell requests */
    }
    CN_ASSERT(complete);
    CN_ASSERT_EQ(chunks, 6u);
    CN_ASSERT_EQ(E.pl.stats.cell_jobs_done, 6u);
    CN_ASSERT_EQ(E.pl.stats.cell_jobs_failed, 0u);
    CN_ASSERT_EQ(E.pl.stats.timeouts + E.pl.stats.nrc + E.pl.stats.malformed + E.pl.stats.isotp_errors, 0u);
    CN_ASSERT_EQ(penv_violations(&E), 0);
    /* the next request after a complete pass starts a NEW pass at cell 0 */
    CN_ASSERT(cells_chunk_begin());
    CN_ASSERT(cells_chunk_finish(20000));
    chunk_t c2;
    read_chunk(&c2);
    CN_ASSERT(c2.attempted >= 8u && c2.attempted <= 21u && !c2.complete);
    CN_ASSERT_EQ(g_br.log[g_chunk_log0], 0x1E40);
    CN_ASSERT_EQ(c2.cells[c2.attempted], 0xFFFFu);                             /* the cells of the finished pass are gone */
    CN_ASSERT_EQ(penv_violations(&E), 0);
}

/* a good answer outside 2500..4300 mV is "not read", not a failure; cell values come through the rule u16 + 1000 */
static void cellrange_values_and_implausible_cells(void)
{
    CN_ASSERT(cells_env());
    g_br.cell_raw[2] = 0x0001;           /* 1001 mV */
    g_br.cell_raw[3] = 0x2000;           /* 9192 mV */
    g_br.cell_raw[4] = 0xFFFF;           /* 66535 mV */
    g_br.cell_raw[5] = 0x05DC;           /* 2500 mV: the lower plausible edge */
    g_br.cell_raw[6] = 0x0C1C;           /* 4100 mV */
    g_br.cell_raw[7] = 0x0CE4;           /* 4300 mV: the upper edge */
    g_br.cell_raw[8] = 0x0CE5;           /* 4301 mV: out */
    g_br.cell_raw[9] = 0x05DB;           /* 2499 mV: out */
    CN_ASSERT(cells_chunk_begin());
    CN_ASSERT(cells_chunk_finish(20000));
    chunk_t c;
    read_chunk(&c);
    CN_ASSERT(c.attempted >= 10u);
    CN_ASSERT_EQ(c.cells[0], 3853);
    CN_ASSERT_EQ(c.cells[1], 3854);
    CN_ASSERT_EQ(c.cells[2], 0xFFFF);
    CN_ASSERT_EQ(c.cells[3], 0xFFFF);
    CN_ASSERT_EQ(c.cells[4], 0xFFFF);
    CN_ASSERT_EQ(c.cells[5], 2500);
    CN_ASSERT_EQ(c.cells[6], 4100);
    CN_ASSERT_EQ(c.cells[7], 4300);
    CN_ASSERT_EQ(c.cells[8], 0xFFFF);
    CN_ASSERT_EQ(c.cells[9], 0xFFFF);
    CN_ASSERT_EQ(c.cells[10], exp_mv(10));
    CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_DONE);                 /* none of that was a failure */
    CN_ASSERT_EQ(E.pl.stats.cell_jobs_failed, 0u);
}

/* a failed read (timeout, refusal, wrong length) leaves the cell unread and the pass goes on; three in a row fail the job */
static void cellrange_failed_reads_leave_cells_unread_and_three_in_a_row_fail_the_job(void)
{
    /* two failures of each kind in a row, then good answers: the chunk completes, the cells stay unread */
    for (unsigned kind = 1; kind <= 3u; kind++) {
        CN_ASSERT(cells_env());
        g_br.cell_fault_kind = (uint8_t)kind;             /* 1 silent, 2 refusal (NRC 0x31), 3 answer one byte too long */
        g_br.cell_fault_lo = 4;
        g_br.cell_fault_hi = 5;
        CN_ASSERT(cells_chunk_begin());
        if (kind == 1u || kind == 3u) {
            /* 10r: two SILENT reads (or two answers of the wrong length, which the poller counts like a timeout) in a row on an ECU that answered before stop the batch
             * (CN_STOP_ECU_SILENT, owner rule of 2026-12-14): the cell job ends as failed instead of skipping the two cells (a refusal, kind 2, is an answer: unchanged) */
            CN_ASSERT(cells_chunk_finish(30000));
            CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_FAILED);
            CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_ECU_SILENT);
            CN_ASSERT_EQ(penv_violations(&E), 0);
            continue;
        }
        CN_ASSERT(cells_chunk_finish(30000));
        CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_DONE);
        chunk_t c;
        read_chunk(&c);
        CN_ASSERT(c.attempted >= 8u);
        for (unsigned i = 0; i < c.attempted; i++) {
            CN_ASSERT_EQ(c.cells[i], (i == 4u || i == 5u) ? 0xFFFFu : exp_mv(i));
        }
        CN_ASSERT_EQ(E.pl.stats.cell_jobs_failed, 0u);
        CN_ASSERT_EQ(penv_violations(&E), 0);
    }
    /* a good read in between resets the run: failures 4,5 and 7,8 never make three in a row */
    CN_ASSERT(cells_env());
    g_br.cell_fault_kind = 2;
    g_br.cell_fault_lo = 4;
    g_br.cell_fault_hi = 5;
    g_br.cell_fault2_lo = 7;
    g_br.cell_fault2_hi = 8;
    CN_ASSERT(cells_chunk_begin());
    CN_ASSERT(cells_chunk_finish(30000));
    CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_DONE);
    /* three in a row, of each kind: FAILED, the pass is reset, nothing more is sent, no page for the app */
    for (unsigned kind = 1; kind <= 3u; kind++) {
        CN_ASSERT(cells_env());
        g_br.cell_fault_kind = (uint8_t)kind;
        g_br.cell_fault_lo = 6;
        g_br.cell_fault_hi = 8;
        CN_ASSERT(cells_chunk_begin());
        for (uint32_t t = 0; t < 30000u && cn_poller_cells_state(&E.pl) == CN_CELLS_RUNNING; t += 100u) {
            penv_step(&E);
        }
        CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_FAILED);
        CN_ASSERT(!E.pl.cells.pass_active);
        CN_ASSERT_EQ((uint32_t)E.pl.cells.cursor, 0u);
        CN_ASSERT(!cn_cellpager_active(&g_pg));                              /* nothing is delivered for a failed chunk */
        CN_ASSERT_EQ(E.pl.stats.cell_jobs_failed, 1u);
        CN_ASSERT(g_br.n - g_chunk_log0 <= 9u);                              /* cells 0..8 were asked, not one more */
        penv_run(&E, 3000);
        uint32_t tx = E.tx_total;
        uint32_t reqs = E.pl.stats.requests;
        penv_run(&E, 30000);                                                 /* the batch ends by itself, nothing continues */
        CN_ASSERT_EQ(E.tx_total, tx);
        CN_ASSERT_EQ(E.pl.stats.requests, reqs);
        CN_ASSERT(!is_polling_now(&E));
        CN_ASSERT_EQ(penv_violations(&E), 0);
    }
}

/* any stop in the middle of a chunk: the request is dropped without a frame, the job FAILS, the pass is reset, no page, nothing continues */
static void cellrange_stop_in_the_middle_fails_the_job_resets_the_pass_and_sends_nothing(void)
{
    enum { R_BLE, R_OFF, R_CAP, R_V12, R_LOCK, R_FOREIGN, R_QUIET, R_PARK, R_N };
    for (unsigned reason = 0; reason < (unsigned)R_N; reason++) {
        CN_ASSERT(cells_env());
        CN_ASSERT(cells_chunk_begin());
        for (uint32_t t = 0; t < 20000u && E.pl.cells.cursor < 3u; t += 100u) {
            penv_step(&E);
        }
        CN_ASSERT(E.pl.cells.cursor >= 3u);
        CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_RUNNING);
        switch (reason) {
        case R_BLE: cn_fsm_set_ble(&E.fsm, false, false); break;                           /* the app is gone */
        case R_OFF: CN_ASSERT(cn_fsm_set_profile(&E.fsm, (uint8_t)CN_PROFILE_OFF)); break;   /* the app says stop */
        case R_CAP: E.fsm.batch_until = E.now + 50u; break;                                /* the 15 s cap runs out mid-chunk */
        case R_V12: cn_mock_set_bus(&E.mock, 400, 6000); break;                            /* 12 V battery low */
        case R_LOCK: cn_gate_lock(&E.fsm.gate); break;                                      /* the gate is locked (fault path) */
        case R_QUIET: cn_fsm_set_silent_bus(&E.fsm, false); cn_mock_set_bus(&E.mock, 0, 14200); break;   /* the car falls asleep: the bus goes quiet mid-chunk (review 08b S2) */
        case R_PARK: E.fsm.park_acc_ms = CN_T_PARK_CAP_MS; break;                          /* parked for the park cap (10 min) mid-chunk */
        default:                                                                           /* another tester on the bus: the poller falls silent for the hold (M-2), */
            E.pl.hold_active = true;                                                      /* the chunk cannot go on and runs into the 15 s cap of the batch */
            E.pl.hold_until = E.now + 60000u;
            break;
        }
        for (uint32_t t = 0; t < 20000u && cn_poller_cells_state(&E.pl) == CN_CELLS_RUNNING; t += 100u) {
            penv_step(&E);
        }
        unsigned kept_cursor = 0;
        if (reason == (unsigned)R_BLE || reason == (unsigned)R_OFF) {
            /* 10n (10m E1): the app left or switched polling off: "stopped", the partial pass is KEPT, not a failure */
            CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_IDLE);
            cn_cells_view_t sv;
            CN_ASSERT(cn_poller_cells_view(&E.pl, &sv));
            CN_ASSERT(sv.stopped && sv.have_pass && !sv.complete && sv.attempted >= 3u);
            CN_ASSERT(E.pl.cells.pass_active);
            CN_ASSERT_EQ(E.pl.stats.cell_jobs_failed, 0u);
            kept_cursor = E.pl.cells.cursor;
        } else {
        CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_FAILED);
        CN_ASSERT(!E.pl.cells.pass_active);
        CN_ASSERT_EQ((uint32_t)E.pl.cells.cursor, 0u);
        CN_ASSERT(!cn_cellpager_active(&g_pg));
        CN_ASSERT_EQ(E.pl.stats.cell_jobs_failed, 1u);
        }
        CN_ASSERT_EQ(E.pl.stats.cell_jobs_done, 0u);
        penv_run(&E, 3000);
        uint32_t tx = E.tx_total;
        penv_run(&E, 40000);                                                 /* no frame after the stop, nothing resumes by itself */
        CN_ASSERT_EQ(E.tx_total, tx);
        if (reason != (unsigned)R_LOCK) {
            CN_ASSERT(!is_polling_now(&E));
        }
        CN_ASSERT_EQ(E.v_after_stop, 0u);
        CN_ASSERT_EQ(penv_violations(&E), 0);
        CN_ASSERT(!cn_cellpager_active(&g_pg));
        /* after a recoverable stop a new request starts a new pass at cell 0 */
        if (reason == (unsigned)R_BLE || reason == (unsigned)R_OFF || reason == (unsigned)R_CAP) {
            cn_mock_set_bus(&E.mock, 400, 14200);
            CN_ASSERT(cells_chunk_begin());
            CN_ASSERT(cells_chunk_finish(20000));
            chunk_t c;
            read_chunk(&c);
            if (reason == (unsigned)R_CAP) {
                CN_ASSERT(c.attempted >= 8u && c.attempted <= 21u);
                CN_ASSERT_EQ(g_br.log[g_chunk_log0], 0x1E40);
            } else {                                                         /* 10n: stopped, partial kept: the next chunk continues at the cursor */
                CN_ASSERT(c.attempted > kept_cursor);
                CN_ASSERT_EQ(g_br.log[g_chunk_log0], 0x1E40 + kept_cursor);
            }
        }
    }
}

/* a request without a running batch is refused and sends nothing */
static void cellrange_start_without_a_session_is_refused_and_sends_nothing(void)
{
    CN_ASSERT(cells_env());
    uint32_t tx = E.tx_total;
    CN_ASSERT(!cn_poller_cells_start(&E.pl, &g_pg));              /* no batch: no session */
    penv_run(&E, 10000);
    CN_ASSERT_EQ(E.tx_total, tx);
    CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_IDLE);
    CN_ASSERT(!cn_cellpager_active(&g_pg));
    /* ... and between two batches: the first chunk, then a request after its batch ended */
    CN_ASSERT(cells_chunk_begin());
    CN_ASSERT(cells_chunk_finish(20000));
    penv_run(&E, 3000);
    tx = E.tx_total;
    CN_ASSERT(!cn_poller_cells_start(&E.pl, &g_pg));
    penv_run(&E, 10000);
    CN_ASSERT_EQ(E.tx_total, tx);
    CN_ASSERT_EQ(penv_violations(&E), 0);
    /* the job does not start itself in a batch the app requested for something else */
    g_br.n = 0;
    CN_ASSERT(batch_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 30000));
    for (uint32_t j = 0; j < g_br.n && j < BR_MAX_LOG; j++) {
        CN_ASSERT(!did_in_cell_range(g_br.log[j]));
    }
}

/* a pass idle for more than 180 s starts again at cell 0; within 180 s of its last progress the next chunk continues at the cursor, however old the pass is (10m) */
static void cellrange_pass_age_and_cursor(void)
{
    CN_ASSERT(cells_env());
    CN_ASSERT(cells_chunk_begin());
    CN_ASSERT(cells_chunk_finish(20000));
    chunk_t c1;
    read_chunk(&c1);
    uint32_t a1 = c1.attempted;
    CN_ASSERT(a1 >= 8u);
    penv_run(&E, 100000);                                      /* 100 s later: the same pass */
    CN_ASSERT(cells_chunk_begin());
    CN_ASSERT(cells_chunk_finish(20000));
    chunk_t c2;
    read_chunk(&c2);
    CN_ASSERT(c2.attempted > a1);
    CN_ASSERT_EQ(g_br.log[g_chunk_log0], (uint16_t)(0x1E40u + a1));
    CN_ASSERT(c2.t_ms == c1.t_ms);
    penv_run(&E, 100000);                                      /* 10m: 200 s after the START of the pass but only 100 s idle: still the same pass, no mid-run reset */
    CN_ASSERT(cells_chunk_begin());
    CN_ASSERT(cells_chunk_finish(20000));
    chunk_t c2b;
    read_chunk(&c2b);
    CN_ASSERT(c2b.attempted > c2.attempted);
    CN_ASSERT_EQ(g_br.log[g_chunk_log0], (uint16_t)(0x1E40u + c2.attempted));
    CN_ASSERT(c2b.t_ms == c1.t_ms);
    penv_run(&E, 190000);                                      /* more than 180 s IDLE: a new pass from cell 0 */
    CN_ASSERT(cells_chunk_begin());
    CN_ASSERT(cells_chunk_finish(20000));
    chunk_t c3;
    read_chunk(&c3);
    CN_ASSERT_EQ(g_br.log[g_chunk_log0], 0x1E40);
    CN_ASSERT(c3.attempted >= 8u && c3.attempted <= 21u);
    CN_ASSERT(c3.t_ms != c1.t_ms);
    CN_ASSERT_EQ(c3.cells[c3.attempted], 0xFFFFu);
    /* the car sleeping (quiet bus) also ends the pass */
    penv_run(&E, 2100);
    cn_mock_set_bus(&E.mock, 0, 14200);
    penv_run(&E, 6000);
    CN_ASSERT_EQ(E.fsm.state, CN_ST_LISTEN_ONLY_ASLEEP);
    /* 2026-12-10i: the sleep does NOT end the pass any more (it did in 10h and broke the web check on the silent bus); only the idle age does (above) */
    CN_ASSERT(E.pl.cells.pass_active);
    CN_ASSERT_EQ((uint32_t)E.pl.cells.cursor, c3.attempted);
}

static void cellrange_chunk_end_margin_and_hard_bound(void)
{
    CN_ASSERT(cells_env());
    CN_ASSERT(cells_chunk_begin());
    for (uint32_t t = 0; t < 20000u && E.pl.cells.cursor < 3u; t += 100u) {
        penv_step(&E);
    }
    E.fsm.batch_until = E.now + 2900u;                          /* less than 3 s to the cap */
    CN_ASSERT(cells_chunk_finish(20000));
    CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_DONE);     /* a normal end of the chunk, not a stop */
    CN_ASSERT_EQ(E.fsm.last_stop, (uint8_t)CN_STOP_BATCH_DONE);
    chunk_t c;
    read_chunk(&c);
    CN_ASSERT(c.attempted >= 3u && c.attempted < 10u && !c.complete);
    CN_ASSERT_EQ(E.pl.stats.cell_jobs_failed, 0u);
    CN_ASSERT_EQ(penv_violations(&E), 0);
    /* the hard bound per chunk: shorter than the 10 s budget, so it fires first and the job fails */
    CN_ASSERT(cells_env());
    E.pl.cfg.cell_max_ms = 3000;
    CN_ASSERT(cells_chunk_begin());
    for (uint32_t t = 0; t < 8000u && cn_poller_cells_state(&E.pl) == CN_CELLS_RUNNING; t += 100u) {
        penv_step(&E);
    }
    CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_FAILED);
    CN_ASSERT(!E.pl.cells.pass_active);
    CN_ASSERT(!cn_cellpager_active(&g_pg));
}

/* ====================== 2026-12-10h: multi-frame answers need the flow control within the ECU's N_Bs (RX wake) ====================== */

/* the BMS (ECU 0, 29-bit) gives up when the flow control comes later than 75 ms after the first frame (ISO 15765-2 N_Bs); the gateway and the
 * OBC are modelled the same way here, which is stricter than the car. First frame 3 ms after the request, consecutive frames 2 ms after the FC. */
static bool mf_env(void)
{
    if (!batch_env(&cn_real_dtab, true)) {
        return false;
    }
    g_br.nbs_ms = 75u;
    g_br.ff_delay_ms = 3u;
    g_br.cf_delay_ms = 2u;
    E.early_steps = 0;
    return true;
}

/* one batch, 1 ms slices; wake = the RX wake of main.c's owner task. false when the batch never started or never ended */
static bool mf_request_and_run(uint8_t profile, uint32_t max_ms, bool wake)
{
    cn_fsm_set_ble(&E.fsm, true, true);
    if (!cn_fsm_set_profile(&E.fsm, profile)) {
        return false;
    }
    bool started = false;
    for (uint32_t t = 0; t < max_ms; t += 100u) {
        penv_step_fine(&E, wake);
        if (is_polling_now(&E)) {
            started = true;
        } else if (started) {
            return true;
        }
    }
    return false;
}

static void mf_set_bms_frames(void)
{
    /* the captured 1E3D answer: 10 08 62 1E 3D 00 02 4C | 21 D8 2D AA ..; 1E3B 05 A6 = 361.5 V */
    static const uint8_t chg[5] = { 0x00, 0x02, 0x4C, 0xD8, 0x2D };
    set_hv(0x05A6u, chg);
}

static void bms_multiframe_needs_fc_within_75ms(void)
{
    CN_ASSERT(mf_env());
    mf_set_bms_frames();
    CN_ASSERT(mf_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 60000, true));
    CN_ASSERT_EQ(g_br.nbs_drops, 0u);                                   /* no answer was dropped: every flow control was in time */
    CN_ASSERT(g_br.fc_lag_max <= 5u);                                   /* at most 5 ms after the first frame (it is 0 .. 1 here) */
    CN_ASSERT(E.early_steps > 0u);
    CN_ASSERT_EQ(E.store.e[0x04].state, CN_Q_VALID);                    /* HV_CURRENT 00 02 4C D8 = 150744 -> -7.4 A */
    CN_ASSERT_EQ(s16_of_store(0x04), -74);
    CN_ASSERT_EQ(E.store.e[0x05].state, CN_Q_VALID);                    /* HV_POWER and CHARGE_POWER come from it */
    CN_ASSERT_EQ(s16_of_store(0x05), -268);
    CN_ASSERT_EQ(E.store.e[0x14].state, CN_Q_VALID);
    CN_ASSERT_EQ(s16_of_store(0x14), 268);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

static void bms_1e32_and_obc_1dda_multiframe_decode_with_the_wake(void)
{
    /* 1E32: 16 data bytes, the answer is 19 bytes = first frame + two consecutive frames. ENERGY_IN_TOTAL = u32 at offset 8 (0082F79E = 8583070 =
     * 1000000 Wh), ENERGY_OUT_TOTAL = signed u32 at offset 12 (FF7D0862 = -8583070 -> +1000000 Wh) */
    CN_ASSERT(mf_env());
    mf_set_bms_frames();
    g_br.ovr[2].did = 0x1E32u;
    g_br.ovr[2].n = 16;
    static const uint8_t e32[16] = { 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x82, 0xF7, 0x9E, 0xFF, 0x7D, 0x08, 0x62 };
    memcpy(g_br.ovr[2].d, e32, sizeof e32);
    g_br.n_ovr = 3;
    CN_ASSERT(mf_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 60000, true));
    CN_ASSERT_EQ(g_br.nbs_drops, 0u);
    CN_ASSERT(g_br.fc_lag_max <= 5u);
    CN_ASSERT_EQ(E.store.e[0x16].state, CN_Q_VALID);
    CN_ASSERT_EQ((long)cn_get_u32(E.store.e[0x16].val), 1000000);
    CN_ASSERT_EQ(E.store.e[0x17].state, CN_Q_VALID);
    CN_ASSERT_EQ((long)cn_get_u32(E.store.e[0x17].val), 1000000);
    /* the OBC (ECU 4, 11-bit): 1DDA is 5 data bytes = 8 bytes = multi-frame; SOCKET_TEMP 300 (30.0 degC) */
    CN_ASSERT(mf_env());
    g_br.ovr[0].did = 0x1DDAu;
    g_br.ovr[0].n = 5;
    static const uint8_t o5[5] = { 0x46, 0x03, 0x52, 0x04, 0x48 };
    memcpy(g_br.ovr[0].d, o5, sizeof o5);
    g_br.n_ovr = 1;
    CN_ASSERT(mf_request_and_run((uint8_t)CN_PROFILE_CHARGING, 60000, true));
    CN_ASSERT_EQ(g_br.nbs_drops, 0u);
    CN_ASSERT(g_br.fc_lag_max <= 5u);
    CN_ASSERT_EQ(E.store.e[0x23].state, CN_Q_VALID);
    CN_ASSERT_EQ(s16_of_store(0x23), 300);
}

static void bms_multiframe_without_the_wake_fails_the_way_09g_did(void)
{
    /* the same scenario on the 100 ms grid only (the 09g owner task): the flow control leaves about 100 ms after the first frame, the BMS has
     * given up, the answer is lost: no HV current, no power, no charge power. This keeps the test above honest. */
    CN_ASSERT(mf_env());
    mf_set_bms_frames();
    CN_ASSERT(mf_request_and_run((uint8_t)CN_PROFILE_DASHBOARD, 120000, false));
    CN_ASSERT(g_br.nbs_drops > 0u);
    CN_ASSERT(g_br.fc_lag_max > 75u);
    CN_ASSERT_EQ(E.early_steps, 0u);
    CN_ASSERT(!E.store.e[0x04].seen);                                   /* no HV current at all */
    CN_ASSERT(!E.store.e[0x05].seen && !E.store.e[0x14].seen);          /* no power, no charge power */
}

/* ====================== 2026-12-10h: web jobs (cell chunk, fault codes) through cn_webjob: one job at a time, owner task only ====================== */

static cn_webjob_t g_wj;

static bool wj_env(void)
{
    if (!batch_env(&cn_real_dtab, true)) {
        return false;
    }
    cn_mock_set_bus(&E.mock, 400, 14200);                      /* the car stays awake, as in cells_env */
    cn_webjob_init(&g_wj, &E.pl);
    for (unsigned i = 0; i < CN_CELL_MAX; i++) {
        g_br.cell_raw[i] = (uint16_t)(2700u + i);              /* 3700 + i mV */
    }
    return true;
}

/* the owner loop: the grid step (tick + poller step), then the job step */
static void wj_run(uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 100u) {
        penv_step(&E);
        cn_webjob_step(&g_wj, E.now);
    }
}

static bool wj_run_until_idle(uint32_t max_ms)
{
    for (uint32_t t = 0; t < max_ms; t += 100u) {
        wj_run(100);
        if (atomic_load(&g_wj.active) == 0u && atomic_load(&g_wj.req) == 0u && !is_polling_now(&E)) {
            return true;
        }
    }
    return false;
}

static void webjob_dtc_read_starts_a_web_batch_and_keeps_the_records(void)
{
    CN_ASSERT(wj_env());
    static const uint8_t rec[8] = { 0x0A, 0x7F, 0x00, 0x08, 0x12, 0x34, 0x56, 0x04 };
    memcpy(g_br.dtc_rec, rec, sizeof rec);
    g_br.dtc_n = sizeof rec;
    CN_ASSERT_EQ(E.fsm.profile, (uint8_t)CN_PROFILE_OFF);                    /* no batch runs */
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 1), CN_WJ_OK);
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 2), CN_WJ_BUSY);               /* one job at a time, also while it is only queued */
    CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_BUSY);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_DONE);
    CN_ASSERT_EQ(g_wj.dtc.ecu, 1);
    CN_ASSERT_EQ(g_wj.dtc.src, (uint8_t)CN_WJ_SRC_WEB);
    CN_ASSERT_EQ(g_wj.dtc.n, 2);
    CN_ASSERT(memcmp(g_wj.dtc.rec, rec, sizeof rec) == 0);
    CN_ASSERT_EQ(g_br.dtc_reqs, 1u);                                          /* exactly one 19 02 0C */
    CN_ASSERT_EQ(g_br.dtc_ecu, 1);                                            /* to ECU 1 of the table (the cluster) */
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 0), CN_WJ_OK);                  /* free again */
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

/* 10r: the car_locked_or_sleeping gate with the REAL poller and the real table: a cell check, a fault-code read, a Charge batch and a plain batch asked while the
 * 12 V is at the locked plateau never put a frame on the bus (the stop mask refuses at try_open, the permit and the gate); the same requests at 14.8 V do. */
static void webjob_lock_gate_refuses_cells_dtc_charge_and_batch_and_sends_nothing(void)
{
    CN_ASSERT(wj_env());
    cn_mock_set_bus(&E.mock, 400, 13200);                      /* the car was locked: 14.2 V -> 13.2 V */
    penv_run(&E, 500);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_LOW);
    uint32_t tx = E.mock.tx_count;
    uint32_t auth = E.fsm.gate.stats.requests_authorised;
    CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_OK);    /* the flag is taken; the batch it needs is refused by the core */
    wj_run(30000);
    CN_ASSERT(!is_polling_now(&E));
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    cn_webjob_stop(&g_wj);
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 1), CN_WJ_OK);
    wj_run(30000);
    CN_ASSERT(!is_polling_now(&E));
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    cn_webjob_stop(&g_wj);
    cn_fsm_post_web_poll_chg(&E.fsm);                          /* the web page's Start Charge */
    wj_run(5000);
    cn_fsm_post_web_poll(&E.fsm, true);                        /* plain Start */
    wj_run(5000);
    cn_fsm_post_ble_batch(&E.fsm);                             /* the BLE fault-code read's own batch */
    wj_run(5000);
    cn_fsm_set_ble(&E.fsm, true, true);
    CN_ASSERT(!cn_fsm_set_profile(&E.fsm, CN_PROFILE_CHARGING));   /* the BLE batch request */
    wj_run(5000);
    CN_ASSERT(!is_polling_now(&E));
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT_EQ(E.fsm.gate.stats.requests_authorised, auth);
    CN_ASSERT_EQ(penv_violations(&E), 0);
    /* the 12 V comes back: after the 2 s hold a new cell check runs (nothing asked earlier opens late) */
    cn_mock_set_bus(&E.mock, 400, 14800);
    wj_run(4000);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&E.fsm), CN_LG_OPEN);
    CN_ASSERT_EQ(E.mock.tx_count, tx);
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 1), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT(E.mock.tx_count > tx);
}

static void webjob_dtc_failures_and_bad_input(void)
{
    CN_ASSERT(wj_env());
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 3), CN_WJ_BAD);                 /* only 0, 1, 2 */
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 255), CN_WJ_BAD);
    CN_ASSERT_EQ(atomic_load(&g_wj.req), 0u);
    wj_run(3000);
    CN_ASSERT_EQ(g_br.n, 0u);                                                 /* nothing was sent */
    /* a negative response is "failed" */
    g_br.nrc_did = 0x19FFu;
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 0), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_FAILED);
    /* the BMS does not answer at all: failed, nrc 0 */
    CN_ASSERT(wj_env());
    g_br.silent_did = 0x19FFu;
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 0), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_FAILED);
    CN_ASSERT_EQ(g_wj.dtc.nrc, 0);
}

/* 2026-12-10i (car test C4): the cluster answers 03 59 02 FF (the status availability mask 0xFF, no codes) and the gateway 59 02 FF + 25 records
 * (a 103-byte reply). Byte 2 is the ECU's mask, not an echo of the request mask 0x0C: both are good answers. */
static void webjob_dtc_status_mask_ff_is_a_good_answer_empty_or_with_25_codes(void)
{
    CN_ASSERT(wj_env());
    g_br.dtc_mask = 0xFF;
    g_br.dtc_n = 0;
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 1), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_DONE);                                /* 10h: failed, nrc 0 */
    CN_ASSERT_EQ(g_wj.dtc.n, 0);
    CN_ASSERT_EQ(g_wj.dtc.nrc, 0);
    CN_ASSERT(!g_wj.dtc.more);
    CN_ASSERT(wj_env());
    g_br.dtc_mask = 0xFF;
    for (unsigned i = 0; i < 100u; i++) {
        g_br.dtc_rec[i] = (uint8_t)(0x10u + i);
    }
    g_br.dtc_n = 100;                                                         /* 59 02 FF + 100 bytes = 103 */
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 2), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_DONE);
    CN_ASSERT_EQ(g_wj.dtc.n, 25);
    CN_ASSERT_EQ(g_wj.dtc.total, 25);
    CN_ASSERT(!g_wj.dtc.more);
    CN_ASSERT(memcmp(g_wj.dtc.rec, g_br.dtc_rec, 100) == 0);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
    CN_ASSERT(wj_env());                                                      /* a malformed list (not whole records) is still refused */
    g_br.dtc_mask = 0xFF;
    g_br.dtc_n = 6;
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 2), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_FAILED);
}

/* 2026-12-10j: the exact reply of Car Scanner's gateway scan (wican-session-20261208-095842.log, 734.065 s: 19 02 AE answered 10 6F 59 02 FF ... frames 21..2F,
 * 111 bytes = 27 records). The request must be 19 02 AE (the fake ECU answers no other), all 27 records arrive, the 2 history-only ones (status 0x20) included. */
/* ====================== 2026-12-10l: cancel of the web jobs (Stop button, switching the ECU): nothing more is requested, a late answer is ignored ====================== */

static void webjob_cancel_dtc_before_the_request_sends_nothing_and_a_new_read_follows(void)
{
    CN_ASSERT(wj_env());
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 1), CN_WJ_OK);
    for (unsigned i = 0; i < 100u && g_wj.phase != (uint8_t)CN_WJ_RUN; i++) {
        wj_run(100);
    }
    CN_ASSERT_EQ(g_wj.phase, (uint8_t)CN_WJ_RUN);
    uint32_t reqs = E.pl.stats.requests;
    CN_ASSERT_EQ(g_br.dtc_reqs, 0u);
    CN_ASSERT_EQ(cn_webjob_request_cancel(&g_wj), CN_WJ_OK);
    wj_run(100);
    CN_ASSERT_EQ(g_wj.phase, (uint8_t)CN_WJ_IDLE);
    CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_IDLE);
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_IDLE);
    wj_run(20000);
    CN_ASSERT_EQ(g_br.dtc_reqs, 0u);                                          /* the 19 02 .. request was never sent */
    CN_ASSERT_EQ(E.pl.stats.requests, reqs);                                  /* and nothing else either: the web batch was cancelled with it */
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 2), CN_WJ_OK);                  /* free again at once: the next read (the other ECU) */
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_DONE);
    CN_ASSERT_EQ(g_wj.dtc.ecu, 2);
    CN_ASSERT_EQ(g_br.dtc_reqs, 1u);
    CN_ASSERT_EQ(g_br.dtc_ecu, 2);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

static void webjob_cancel_dtc_while_the_answer_is_on_its_way_ignores_the_late_answer(void)
{
    CN_ASSERT(wj_env());
    static const uint8_t rec[4] = { 0x0A, 0x7F, 0x00, 0x08 };
    memcpy(g_br.dtc_rec, rec, sizeof rec);
    g_br.dtc_n = sizeof rec;
    g_br.ff_delay_ms = 600u;                                                  /* the ECU answers 0.6 s after the request */
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 0), CN_WJ_OK);
    for (unsigned i = 0; i < 300u && g_br.dtc_reqs == 0u; i++) {
        wj_run(100);
    }
    CN_ASSERT_EQ(g_br.dtc_reqs, 1u);                                          /* the request is on the bus ... */
    CN_ASSERT_EQ(cn_webjob_request_cancel(&g_wj), CN_WJ_OK);                  /* ... the user switches the ECU */
    wj_run(100);
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_IDLE);
    wj_run(10000);                                                            /* the late answer arrives and is dropped */
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_IDLE);
    CN_ASSERT_EQ(g_wj.dtc.n, 0);
    CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_IDLE);
    CN_ASSERT_EQ(g_br.dtc_reqs, 1u);                                          /* no second request */
    CN_ASSERT(!is_polling_now(&E));
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

/* 10m: a second BLE fault-code request (no cancel opcode) while a slow read runs supersedes it: the old read is cancelled without a frame, its late answer is
 * dropped, the new read runs to its own result; never the old result kept */
static void webjob_supersede_dtc_cancels_the_running_read_for_a_new_ble_request(void)
{
    for (unsigned web = 0; web < 2u; web++) {
        CN_ASSERT(wj_env());
        static const uint8_t rec[4] = { 0x0A, 0x7F, 0x00, 0x08 };
        memcpy(g_br.dtc_rec, rec, sizeof rec);
        g_br.dtc_n = sizeof rec;
        g_br.ff_delay_ms = 3000u;                                             /* a slow ECU */
        if (web != 0u) {
            CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 0), CN_WJ_OK);
        } else {
            cn_fsm_post_web_poll(E.pl.fsm, true);                              /* a batch is running (the BLE profile of the app) */
            for (unsigned i = 0; i < 300u && !cn_poller_dtc_start(&E.pl, 0); i++) {
                wj_run(100);
            }
            cn_webjob_note_ble_dtc(&g_wj);
        }
        for (unsigned i = 0; i < 300u && g_br.dtc_reqs == 0u; i++) {
            wj_run(100);
        }
        CN_ASSERT_EQ(g_br.dtc_reqs, 1u);
        CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_RUNNING);
        cn_webjob_supersede_dtc(&g_wj);                                       /* what main.c does for the second request */
        CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_IDLE);
        CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_IDLE);
        if (web == 0u) {
            cn_fsm_post_web_poll(E.pl.fsm, false);                             /* the BLE profile of the app ends */
            wj_run(3000);
        }
        wj_run(10000);                                                        /* the late answer of the old read is dropped */
        CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_IDLE);
        CN_ASSERT_EQ(g_wj.dtc.n, 0);
        CN_ASSERT_EQ(g_br.dtc_reqs, 1u);                                      /* nothing else was sent */
        g_br.ff_delay_ms = 0;
        CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 1), CN_WJ_OK);              /* the new request (its own batch) */
        CN_ASSERT(wj_run_until_idle(20000));
        CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_DONE);                /* the new read has its own result */
        CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_DONE);
        CN_ASSERT_EQ(g_wj.dtc.ecu, 1);
        CN_ASSERT_EQ(g_br.dtc_reqs, 2u);
        CN_ASSERT_EQ(penv_violations(&E), 0u);
    }
}

static void webjob_cancel_cell_check_keeps_the_partial_pass_and_sends_nothing_more(void)
{
    CN_ASSERT(wj_env());
    CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_OK);
    for (unsigned i = 0; i < 600u && E.pl.cells.cursor < 5u; i++) {
        wj_run(100);
    }
    CN_ASSERT(E.pl.cells.cursor >= 5u && E.pl.cells.cursor < 108u);
    CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_RUNNING);
    CN_ASSERT_EQ(cn_webjob_request_cancel(&g_wj), CN_WJ_OK);
    wj_run(100);
    uint32_t reqs = E.pl.stats.requests;
    uint8_t cur = E.pl.cells.cursor;
    CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_IDLE);
    CN_ASSERT_EQ(cn_webjob_cells_code(&g_wj), CN_WJ_CELLS_STOPPED);          /* "stopped", not "failed" */
    cn_cells_view_t v;
    CN_ASSERT(cn_poller_cells_view(&E.pl, &v));
    CN_ASSERT(v.have_pass && !v.complete && v.attempted == cur);              /* the partial result stays, flagged incomplete */
    CN_ASSERT(v.mv[0] != CN_CELL_NOT_READ && v.mv[(unsigned)cur + 1u] == CN_CELL_NOT_READ);
    wj_run(30000);
    CN_ASSERT_EQ(E.pl.stats.requests, reqs);                                  /* no request after the cancel */
    CN_ASSERT_EQ(E.pl.cells.cursor, cur);                                     /* a late answer did not move the pass */
    CN_ASSERT(!is_polling_now(&E));
    CN_ASSERT_EQ(atomic_load(&g_wj.active), 0u);
    CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_OK);                   /* the next Check continues at the cursor */
    CN_ASSERT_EQ(cn_webjob_cells_code(&g_wj), CN_WJ_CELLS_STOPPED);           /* (until the owner step picks the request up) */
    wj_run(100);
    CN_ASSERT(cn_webjob_cells_code(&g_wj) != CN_WJ_CELLS_STOPPED);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT(E.pl.cells.cursor > cur);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

/* 10m (car test C10): a stop in the middle, then a resumed check that takes longer than 180 s from the START of the pass must go on from the cells already read:
 * the cursor never goes back until the pass is complete */
static void webjob_resumed_check_after_a_cancel_never_resets_the_pass_mid_run(void)
{
    CN_ASSERT(wj_env());
    CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_OK);
    for (unsigned i = 0; i < 600u && E.pl.cells.cursor < 5u; i++) {
        wj_run(100);
    }
    CN_ASSERT_EQ(cn_webjob_request_cancel(&g_wj), CN_WJ_OK);
    wj_run(100);
    uint32_t t0 = E.pl.cells.pass_t0;
    uint8_t last = E.pl.cells.cursor;
    CN_ASSERT(last >= 5u && last < 108u);
    for (unsigned n = 0; n < 12u && last < 108u; n++) {
        wj_run(100000);                                                       /* 100 s of idle between two requests: the pass is long over 180 s old after 2 rounds */
        CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_OK);
        CN_ASSERT(wj_run_until_idle(60000));
        CN_ASSERT(E.pl.cells.cursor > last);                                  /* progress, never back to a small number */
        CN_ASSERT_EQ(E.pl.cells.pass_t0, t0);                                 /* the same pass all along */
        last = E.pl.cells.cursor;
    }
    CN_ASSERT_EQ((uint32_t)last, 108u);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

static void webjob_cancel_with_nothing_running_and_a_queued_request(void)
{
    CN_ASSERT(wj_env());
    CN_ASSERT_EQ(cn_webjob_request_cancel(&g_wj), CN_WJ_OK);                  /* nothing to stop: harmless */
    wj_run(500);
    CN_ASSERT_EQ(g_wj.phase, (uint8_t)CN_WJ_IDLE);
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 1), CN_WJ_OK);                  /* queued, not started: dropped by the cancel */
    CN_ASSERT_EQ(cn_webjob_request_cancel(&g_wj), CN_WJ_OK);
    wj_run(10000);
    CN_ASSERT_EQ(g_br.dtc_reqs, 0u);
    CN_ASSERT_EQ(E.pl.stats.requests, 0u);
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 1), CN_WJ_OK);
}


/* 10n helper: a BLE cell chunk (what main.c does for opcode 0x03): the app's batch runs, the chunk starts through the poller, the web side notes it */
static bool wj_ble_cells_running(void)
{
    cn_fsm_post_web_poll(E.pl.fsm, true);                                     /* the BLE profile of the app: a batch runs */
    for (unsigned i = 0; i < 300u && !cn_poller_cells_start(&E.pl, &g_wj.sink); i++) {
        wj_run(100);
    }
    if (cn_poller_cells_state(&E.pl) != CN_CELLS_RUNNING) {
        return false;
    }
    cn_webjob_note_ble_cells(&g_wj);
    for (unsigned i = 0; i < 600u && E.pl.cells.cursor < 5u; i++) {
        wj_run(100);
    }
    return E.pl.cells.cursor >= 5u && E.pl.cells.cursor < 108u && cn_poller_cells_state(&E.pl) == CN_CELLS_RUNNING;
}

/* 10n STOP_JOB (0x05): a stopped BLE cell job is "stopped" with the partial cells kept (attempted / mv), complete = false, nothing more is sent; idempotent */
static void stop_job_ble_cell_check_is_stopped_with_the_partial_cells_kept(void)
{
    CN_ASSERT(wj_env());
    CN_ASSERT_EQ(cn_webjob_stop(&g_wj), 0u);                                  /* nothing runs: harmless, idempotent */
    CN_ASSERT(wj_ble_cells_running());
    uint8_t cur = E.pl.cells.cursor;
    CN_ASSERT_EQ(cn_webjob_stop(&g_wj), 1u);                                  /* one cell job was running */
    CN_ASSERT_EQ(cn_poller_cells_state(&E.pl), CN_CELLS_IDLE);
    CN_ASSERT_EQ(cn_webjob_cells_code(&g_wj), CN_WJ_CELLS_STOPPED);           /* "stopped", NOT "failed" (10m result E1) */
    cn_cells_view_t v;
    CN_ASSERT(cn_poller_cells_view(&E.pl, &v));
    CN_ASSERT(v.have_pass && v.stopped && !v.complete && v.attempted == cur);
    CN_ASSERT(v.mv[0] != CN_CELL_NOT_READ && v.mv[(unsigned)cur + 1u] == CN_CELL_NOT_READ);
    CN_ASSERT_EQ(cn_webjob_stop(&g_wj), 0u);                                  /* the second stop does nothing */
    uint32_t reqs = E.pl.stats.requests;
    cn_fsm_post_web_poll(E.pl.fsm, false);
    wj_run(30000);
    CN_ASSERT_EQ(E.pl.stats.requests, reqs);                                  /* no CAN request after the stop */
    CN_ASSERT_EQ(E.pl.cells.cursor, cur);
    CN_ASSERT_EQ(cn_webjob_cells_code(&g_wj), CN_WJ_CELLS_STOPPED);
    CN_ASSERT(cn_poller_cells_view(&E.pl, &v));
    CN_ASSERT(v.have_pass && v.attempted == cur);                             /* the partial pass is still there */
    CN_ASSERT_EQ(penv_violations(&E), 0u);
    CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_OK);                   /* a new Check continues at the cursor */
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT(E.pl.cells.cursor > cur);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

/* 10n (10m result E1): the app leaves (its batch / link ends) while a BLE cell chunk runs: the pass is kept, the state is "stopped", never "failed" with attempted 0 */
static void a_session_that_ends_under_a_cell_job_ends_stopped_with_the_partial_kept(void)
{
    CN_ASSERT(wj_env());
    CN_ASSERT(wj_ble_cells_running());
    uint8_t cur = E.pl.cells.cursor;
    cn_fsm_post_web_poll(E.pl.fsm, false);                                    /* the app's Back: polling is switched off under the running chunk */
    wj_run(3000);
    CN_ASSERT(!is_polling_now(&E));
    CN_ASSERT(cn_poller_cells_state(&E.pl) != CN_CELLS_FAILED);
    CN_ASSERT_EQ(cn_webjob_cells_code(&g_wj), CN_WJ_CELLS_STOPPED);
    cn_cells_view_t v;
    CN_ASSERT(cn_poller_cells_view(&E.pl, &v));
    CN_ASSERT(v.have_pass && !v.complete && v.attempted >= cur && v.attempted < 108u);
    CN_ASSERT(v.mv[0] != CN_CELL_NOT_READ);
    CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_OK);                   /* and the next Check resumes */
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT(E.pl.cells.cursor > v.attempted);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

/* 10n STOP_JOB on a running BLE fault-code read: the slot is cleared, the late answer is ignored, nothing is sent, idempotent; stop_mask(cells) leaves it alone */
static void stop_job_ble_dtc_read_clears_the_slot_and_ignores_the_late_answer(void)
{
    CN_ASSERT(wj_env());
    static const uint8_t rec[4] = { 0x0A, 0x7F, 0x00, 0x08 };
    memcpy(g_br.dtc_rec, rec, sizeof rec);
    g_br.dtc_n = sizeof rec;
    g_br.ff_delay_ms = 3000u;
    cn_fsm_post_web_poll(E.pl.fsm, true);
    for (unsigned i = 0; i < 300u && !cn_poller_dtc_start(&E.pl, 0); i++) {
        wj_run(100);
    }
    cn_webjob_note_ble_dtc(&g_wj);
    for (unsigned i = 0; i < 300u && g_br.dtc_reqs == 0u; i++) {
        wj_run(100);
    }
    CN_ASSERT_EQ(g_br.dtc_reqs, 1u);
    CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_RUNNING);
    CN_ASSERT_EQ(cn_webjob_stop_mask(&g_wj, 1u), 0u);                         /* a new cell request does not touch a fault-code read here */
    CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_RUNNING);
    CN_ASSERT_EQ(cn_webjob_stop(&g_wj), 2u);
    CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_IDLE);
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_IDLE);
    CN_ASSERT_EQ(cn_webjob_stop(&g_wj), 0u);
    cn_fsm_post_web_poll(E.pl.fsm, false);
    wj_run(15000);                                                            /* the late answer of the old read is dropped */
    CN_ASSERT_EQ(cn_poller_dtc_state(&E.pl), CN_DTC_IDLE);
    CN_ASSERT_EQ(g_wj.dtc.n, 0);
    CN_ASSERT_EQ(g_br.dtc_reqs, 1u);                                          /* nothing else was sent */
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

/* 10n: a new fault-code request while a BLE cell check runs supersedes it (stop_mask 1): partial kept, stopped, then the fault-code read runs to its own result */
static void a_new_dtc_request_supersedes_a_running_cell_check(void)
{
    CN_ASSERT(wj_env());
    CN_ASSERT(wj_ble_cells_running());
    uint8_t cur = E.pl.cells.cursor;
    CN_ASSERT_EQ(cn_webjob_stop_mask(&g_wj, 1u), 1u);
    CN_ASSERT_EQ(cn_webjob_cells_code(&g_wj), CN_WJ_CELLS_STOPPED);
    cn_cells_view_t v;
    CN_ASSERT(cn_poller_cells_view(&E.pl, &v));
    CN_ASSERT(v.have_pass && v.attempted == cur && !v.complete);
    cn_fsm_post_web_poll(E.pl.fsm, false);
    wj_run(3000);
    static const uint8_t rec[4] = { 0x0A, 0x7F, 0x00, 0x08 };
    memcpy(g_br.dtc_rec, rec, sizeof rec);
    g_br.dtc_n = sizeof rec;
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 1), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(30000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_DONE);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

static const uint8_t k_cs_gateway_records[108] = { 0x10, 0x02, 0xA2, 0x2C, 0x26, 0x30, 0xBA, 0x20, 0x80, 0x23, 0x01, 0x2C, 0x80, 0x23, 0x03, 0x24, 0x81, 0x45, 0x06, 0x2E, 0x82, 0x51, 0x01, 0x2C, 0x71, 0xF2, 0x01, 0x2F, 0x71, 0xF2, 0x02, 0x2F, 0x81, 0x91, 0x02, 0x2F, 0x8F, 0x01, 0x0A, 0x2E, 0x82, 0x91, 0x01, 0x24, 0x82, 0x93, 0x02, 0x24, 0x10, 0x01, 0x54, 0x24, 0x04, 0x13, 0x18, 0x24, 0x26, 0x10, 0x69, 0x28, 0x81, 0xF1, 0x06, 0x64, 0x81, 0xF1, 0x18, 0x6C, 0x81, 0xF3, 0x02, 0x64, 0x81, 0xF3, 0x0A, 0x6C, 0x22, 0x40, 0x73, 0x20, 0x81, 0xF0, 0x56, 0x6C, 0x71, 0xF2, 0x06, 0x2F, 0x71, 0xF2, 0x04, 0x2F, 0x26, 0x21, 0x08, 0x28, 0x81, 0xF5, 0x09, 0x64, 0x81, 0xF5, 0x05, 0x6C, 0x80, 0x27, 0x22, 0x2F };
static void webjob_dtc_car_scanner_gateway_reply_27_records_with_mask_ae(void)
{
    CN_ASSERT(wj_env());
    g_br.dtc_mask = 0xFF;
    memcpy(g_br.dtc_rec, k_cs_gateway_records, sizeof k_cs_gateway_records);
    g_br.dtc_n = sizeof k_cs_gateway_records;
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 2), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_DONE);                                /* 10i: the request was 19 02 0C: the 25-record list, here nothing (gate) */
    CN_ASSERT_EQ(g_wj.dtc.n, 27);
    CN_ASSERT_EQ(g_wj.dtc.total, 27);
    CN_ASSERT(!g_wj.dtc.more);
    CN_ASSERT(memcmp(g_wj.dtc.rec, k_cs_gateway_records, sizeof k_cs_gateway_records) == 0);
    CN_ASSERT_EQ(g_wj.dtc.rec[4u * 1u + 3u], 0x20);                           /* 26 30 BA: history only */
    CN_ASSERT_EQ(g_wj.dtc.rec[4u * 19u + 3u], 0x20);                          /* 22 40 73: history only */
    CN_ASSERT_EQ(g_br.dtc_reqs, 1u);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

/* a list longer than the ISO-TP buffer (31 records): the first 31 are kept with the total and the "more" flag; one request on the bus */
static void webjob_dtc_list_longer_than_the_buffer_is_cut_with_a_count_and_more(void)
{
    static const unsigned recs[] = { 32, 50, 100 };
    for (unsigned k = 0; k < sizeof recs / sizeof recs[0]; k++) {
        CN_ASSERT(wj_env());
        g_br.dtc_mask = 0xFF;
        for (unsigned i = 0; i < 4u * recs[k]; i++) {
            g_br.dtc_rec[i] = (uint8_t)(i * 7u + 1u);
        }
        g_br.dtc_n = (uint16_t)(4u * recs[k]);
        CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 2), CN_WJ_OK);
        CN_ASSERT(wj_run_until_idle(60000));
        CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_DONE);
        CN_ASSERT_EQ(g_wj.dtc.n, 31);
        CN_ASSERT_EQ(g_wj.dtc.total, recs[k]);
        CN_ASSERT(g_wj.dtc.more);
        CN_ASSERT(memcmp(g_wj.dtc.rec, g_br.dtc_rec, 124) == 0);
        CN_ASSERT_EQ(g_br.dtc_reqs, 1u);
        CN_ASSERT_EQ(penv_violations(&E), 0u);
    }
}

/* ISO 14229 response pending for the DTC read (car test C4, battery: nrc 0x78 was reported as the final answer): wait, never resend, bounded */
static void webjob_dtc_response_pending_is_waited_for_and_bounded(void)
{
    CN_ASSERT(wj_env());
    g_br.dtc_mask = 0xFF;
    g_br.dtc_pend = 3;
    static const uint8_t rec[4] = { 0x0A, 0x7F, 0x00, 0x08 };
    memcpy(g_br.dtc_rec, rec, sizeof rec);
    g_br.dtc_n = sizeof rec;
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 0), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_DONE);                                /* 10h: failed, nrc 120 */
    CN_ASSERT_EQ(g_wj.dtc.n, 1);
    CN_ASSERT_EQ(g_br.dtc_reqs, 1u);                                          /* never repeated while the ECU says pending */
    CN_ASSERT_EQ(E.pl.stats.pending78, 3u);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
    CN_ASSERT(wj_env());                                                      /* slow ECU: 3 pending frames 2.5 s apart (7.5 s in all): P2* restarts at each, the read still ends well */
    g_br.dtc_mask = 0xFF;
    g_br.dtc_pend = 3;
    g_br.dtc_pend_gap = 2500;
    memcpy(g_br.dtc_rec, rec, sizeof rec);
    g_br.dtc_n = sizeof rec;
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 0), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_DONE);                                /* 10h rules: P2* from the first pending only, cap 6 s: timeout */
    CN_ASSERT_EQ(g_br.dtc_reqs, 1u);
    CN_ASSERT(wj_env());                                                      /* an ECU that keeps saying pending: the wait ends, still one request */
    g_br.dtc_pend = 40;
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 0), CN_WJ_OK);
    CN_ASSERT(wj_run_until_idle(60000));
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_FAILED);
    CN_ASSERT_EQ(g_br.dtc_reqs, 1u);
    CN_ASSERT(E.pl.stats.pending78 <= (uint32_t)E.cfg.max_pending78 + 2u);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

/* 2026-12-10i (car test C3): on the silent bus of the car every batch end passes through LISTEN_ONLY_ASLEEP (new_cycle) between two chunks. The pass must
 * survive it: the 10h poller reset the pass there and the check went back to attempted 0 after every chunk. */
static void webjob_cell_check_survives_the_sleep_between_chunks_and_reaches_108(void)
{
    CN_ASSERT(wj_env());
    cn_mock_set_bus(&E.mock, 0, 14900);                                       /* no foreign frame at all, 14.9 V (the car, charging) */
    uint32_t chunks = 0, last = 0;
    cn_cells_view_t v;
    do {
        CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_OK);
        CN_ASSERT(wj_run_until_idle(60000));
        wj_run(3000);                                                         /* the page asks again about 2 s later */
        CN_ASSERT(cn_poller_cells_view(&E.pl, &v));
        CN_ASSERT_EQ(v.state, CN_CELLS_DONE);
        CN_ASSERT(v.attempted > last);                                        /* 10h: back to 0 */
        last = v.attempted;
        chunks++;
    } while (!v.complete && chunks < 12u);
    CN_ASSERT(v.complete);
    CN_ASSERT_EQ(v.attempted, 108);
    CN_ASSERT(chunks >= 2u && chunks <= 8u);
    for (unsigned i = 0; i < 108u; i++) {
        CN_ASSERT_EQ(v.mv[i], 3700 + i);
    }
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

static void webjob_cell_check_runs_the_chunks_of_the_ble_job_and_stores_cell_count(void)
{
    CN_ASSERT(wj_env());
    uint32_t chunks = 0;
    cn_cells_view_t v;
    do {
        CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_OK);
        CN_ASSERT(wj_run_until_idle(60000));
        CN_ASSERT(cn_poller_cells_view(&E.pl, &v));
        CN_ASSERT_EQ(v.state, CN_CELLS_DONE);
        CN_ASSERT(v.attempted > 0u);
        chunks++;
    } while (!v.complete && chunks < 12u);
    CN_ASSERT(v.complete);
    CN_ASSERT(chunks >= 2u && chunks <= 12u);
    CN_ASSERT_EQ(v.attempted, 108);
    CN_ASSERT_EQ(v.count, 108);
    for (unsigned i = 0; i < 108u; i++) {
        CN_ASSERT_EQ(v.mv[i], 3700 + i);
    }
    CN_ASSERT_EQ(g_wj.cells_src, (uint8_t)CN_WJ_SRC_WEB);
    CN_ASSERT_EQ(cn_webjob_cells_state(&g_wj), CN_CELLS_DONE);
    /* the cell-range reads in the log (it keeps the first 64 requests) come in order, one cell per request, as in a BLE chunk; a few periodic rows */
    /* of the web batch may be read before the job starts, nothing else */
    unsigned next_cell = 0;
    for (unsigned i = 0; i < g_br.n && i < BR_MAX_LOG; i++) {
        if (g_br.log[i] >= 0x1E40u && g_br.log[i] < 0x1E40u + 108u) {
            CN_ASSERT_EQ(g_br.log[i], 0x1E40u + next_cell);
            next_cell++;
        }
    }
    CN_ASSERT(next_cell >= 40u);
    CN_ASSERT(g_br.n >= 108u && g_br.n <= 108u + 3u * chunks);
    CN_ASSERT_EQ(E.store.e[0x19].state, CN_Q_VALID);                         /* CELL_COUNT: cells read in the complete pass */
    CN_ASSERT_EQ(E.store.e[0x19].val[0], 108);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

static void webjob_job_without_a_polling_session_fails_after_3s_and_sends_nothing(void)
{
    CN_ASSERT(wj_env());
    cn_mock_set_bus(&E.mock, 0, 11000);                                      /* 12 V low: the core will not poll */
    penv_run(&E, 3000);
    CN_ASSERT_EQ(cn_webjob_request_cells(&g_wj), CN_WJ_OK);
    wj_run(2000);
    CN_ASSERT_EQ(atomic_load(&g_wj.active), 1u);                             /* still waiting for the session */
    wj_run(2500);
    CN_ASSERT_EQ(atomic_load(&g_wj.active), 0u);
    CN_ASSERT_EQ(cn_webjob_cells_state(&g_wj), CN_CELLS_FAILED);
    CN_ASSERT_EQ(g_br.n, 0u);
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
    CN_ASSERT_EQ(cn_webjob_request_dtc(&g_wj, 0), CN_WJ_OK);
    wj_run(5500);
    CN_ASSERT_EQ(g_wj.dtc.state, CN_DTC_FAILED);
    CN_ASSERT_EQ(E.mock.tx_count, 0u);
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

/* INV-11 for the web jobs: whatever the web asks (a fuzz of requests, bad ECU numbers, repeated, during batches), every frame on the bus is a service
 * 0x22 read of a table DID or of a cell-range DID, or 19 02 0C to ECU 0 / 1 / 2: nothing else can be made to leave. */
static void webjob_fuzz_only_table_reads_and_the_three_dtc_ecus_ever_leave(void)
{
    CN_ASSERT(wj_env());
    g_br.dtc_n = 4;
    g_br.dtc_rec[0] = 0x01; g_br.dtc_rec[1] = 0x02; g_br.dtc_rec[2] = 0x03; g_br.dtc_rec[3] = 0x08;
    uint32_t x = 12345u;
    uint32_t dtc_to[8] = { 0 };
    for (unsigned it = 0; it < 400u; it++) {
        x = x * 1664525u + 1013904223u;
        unsigned c = (x >> 16) % 6u;
        if (c == 0u) {
            (void)cn_webjob_request_cells(&g_wj);
        } else if (c == 1u) {
            (void)cn_webjob_request_dtc(&g_wj, (uint8_t)((x >> 8) % 8u));       /* 3..7 are refused */
        } else if (c == 2u) {
            cn_fsm_post_web_poll_chg(&E.fsm);
        } else if (c == 3u) {
            cn_fsm_post_web_poll(&E.fsm, (x & 0x100u) != 0u);
        }
        wj_run(100);
        if (g_br.dtc_reqs != 0u && g_br.dtc_ecu < 8u) {
            dtc_to[g_br.dtc_ecu] = 1u;
        }
    }
    for (uint32_t i = 0; i < g_br.n && i < BR_MAX_LOG; i++) {
        uint16_t d = g_br.log[i];
        bool tab = false;
        for (uint8_t k = 0; k < cn_real_dtab.n_dids; k++) {
            tab = tab || cn_real_dtab.dids[k].did == d;
        }
        bool cell = d >= 0x1E40u && d < 0x1E40u + 108u;
        CN_ASSERT(tab || cell || d == 0x19FFu);
    }
    CN_ASSERT(g_br.n > 20u);
    CN_ASSERT(g_br.dtc_reqs > 0u);
    for (unsigned k = 3; k < 8u; k++) {
        CN_ASSERT_EQ(dtc_to[k], 0u);
    }
    CN_ASSERT(E.mock.tx_count == E.fsm.gate.stats.frames_sent);              /* every frame went through the gate */
    CN_ASSERT_EQ(penv_violations(&E), 0u);
}

const cn_test_case_t cn_suite_poller[] = {
    { "dtab_mock_validates", dtab_mock_validates },
    { "dtab_tbm_never_pollable", dtab_tbm_never_pollable },
    { "dtab_rejects_bad_tables", dtab_rejects_bad_tables },
    { "dec_rules", dec_rules },
    { "real_dtab_every_listed_signal_has_a_source", real_dtab_every_listed_signal_has_a_source },
    { "real_dtab_decodes_the_captured_car_frames", real_dtab_decodes_the_captured_car_frames },
    { "real_dtab_new_rows_decode_the_documented_formulas", real_dtab_new_rows_decode_the_documented_formulas },
    { "real_dtab_new_rows_decode_the_pinned_raw_frames_of_2026_12_08", real_dtab_new_rows_decode_the_pinned_raw_frames_of_2026_12_08 },
    { "real_dtab_table_of_2026_12_08_is_the_spec_table", real_dtab_table_of_2026_12_08_is_the_spec_table },
    { "real_dtab_is_pollable_in_fixed_profile_mode_and_whitelists_only_the_measured_dids", real_dtab_is_pollable_in_fixed_profile_mode_and_whitelists_only_the_measured_dids },
    { "dtab_fixed_profile_validation", dtab_fixed_profile_validation },
    { "scn_fixed_profile_polls_without_state_dids_and_stays_safe", scn_fixed_profile_polls_without_state_dids_and_stays_safe },
    { "csv_loads_and_validates", csv_loads_and_validates },
    { "csv_rejects_garbage", csv_rejects_garbage },
    { "csv_tbm_is_loadable_not_pollable", csv_tbm_is_loadable_not_pollable },
    { "scn_full_run_values_decoded", scn_full_run_values_decoded },
    { "scn_age_never_fresher_than_receive", scn_age_never_fresher_than_receive },
    { "scn_intervals_and_state_refresh", scn_intervals_and_state_refresh },
    { "scn_charging_profile_skips_speed", scn_charging_profile_skips_speed },
    { "scn_stop_on_lock_no_frames_after", scn_stop_on_lock_no_frames_after },
    { "scn_stop_mid_transaction_is_silent", scn_stop_mid_transaction_is_silent },
    { "scn_profile_off_stops_polling", scn_profile_off_stops_polling },
    { "scn_ecu_frames_ignored_while_idle", scn_ecu_frames_ignored_while_idle },
    { "err_silent_ecu_bounded", err_silent_ecu_bounded },
    { "err_nrc31_marks_unsupported", err_nrc31_marks_unsupported },
    { "err_nrc22_backoff_grows", err_nrc22_backoff_grows },
    { "err_pending78_flood_bounded", err_pending78_flood_bounded },
    { "err_pending78_then_answer_ok", err_pending78_then_answer_ok },
    { "err_wrong_length_not_stored", err_wrong_length_not_stored },
    { "err_wrong_echo_not_stored", err_wrong_echo_not_stored },
    { "err_malformed_did_dropped_after_n", err_malformed_did_dropped_after_n },
    { "err_isotp_junk_pci", err_isotp_junk_pci },
    { "err_bus_off_stops", err_bus_off_stops },
    { "err_state_did_failure_clears_state", err_state_did_failure_clears_state },
    { "err_hard_gate_reject_halts", err_hard_gate_reject_halts },
    { "err_queue_bounded_and_dedup", err_queue_bounded_and_dedup },
    { "cells_full_block", cells_full_block },
    { "cells_implausible_not_read", cells_implausible_not_read },
    { "cells_abort_on_stop", cells_abort_on_stop },
    { "cells_explicit_abort_and_restart", cells_explicit_abort_and_restart },
    { "cells_truncated_multiframe_bounded", cells_truncated_multiframe_bounded },
    { "cells_wrong_sn_fails", cells_wrong_sn_fails },
    { "cells_time_bounded", cells_time_bounded },
    { "dtc_bad_ecu_and_busy_refused", dtc_bad_ecu_and_busy_refused },
    { "dtc_one_pending_record", dtc_one_pending_record },
    { "dtc_zero_records_is_ok", dtc_zero_records_is_ok },
    { "dtc_nrc_is_failed_not_crash", dtc_nrc_is_failed_not_crash },
    { "dtc_timeout_is_failed", dtc_timeout_is_failed },
    { "dtc_malformed_reply_is_failed", dtc_malformed_reply_is_failed },
    { "dtc_abort_on_stop", dtc_abort_on_stop },
    { "dtc_explicit_abort_and_restart", dtc_explicit_abort_and_restart },
    { "dtc_never_served_while_read_only_gate_denies", dtc_never_served_while_read_only_gate_denies },
    { "dec_out_of_range_invalid_not_number", dec_out_of_range_invalid_not_number },
    { "dec_na_marker", dec_na_marker },
    { "dec_cross_check_min_max", dec_cross_check_min_max },
    { "dc_loose_gap_gives_delta", dc_loose_gap_gives_delta },
    { "dc_far_apart_keeps_last_delta", dc_far_apart_keeps_last_delta },
    { "dc_invalid_or_na_input_keeps_last_delta", dc_invalid_or_na_input_keeps_last_delta },
    { "dc_min_above_max_within_1s_keeps_last_delta", dc_min_above_max_within_1s_keeps_last_delta },
    { "fuzz_decode_rule_random", fuzz_decode_rule_random },
    { "fuzz_random_truth_full_stack", fuzz_random_truth_full_stack },
    { "fuzz_random_frames_and_faults", fuzz_random_frames_and_faults },
    { "fuzz_csv_loader_random", fuzz_csv_loader_random },
    { "h1_keyoff_state_na_bounded_tx", h1_keyoff_state_na_bounded_tx },
    { "h1_keyoff_nrc_and_silent_bounded_tx", h1_keyoff_nrc_and_silent_bounded_tx },
    { "h1_fast_unknown_cfg_total_below_40", h1_fast_unknown_cfg_total_below_40 },
    { "h1_reduced_mode_state_dids_only_and_5s_gap", h1_reduced_mode_state_dids_only_and_5s_gap },
    { "h1_reduced_mode_aborts_cell_job_and_queue_reads", h1_reduced_mode_aborts_cell_job_and_queue_reads },
    { "h1_known_ready_resumes_normal_polling", h1_known_ready_resumes_normal_polling },
    { "h1_cap_stop_idles_until_hold_ends_then_recovers", h1_cap_stop_idles_until_hold_ends_then_recovers },
    { "h1_state_did_nrc_is_not_dropped_for_good", h1_state_did_nrc_is_not_dropped_for_good },
    { "h1_charging_with_unknown_drive_state_is_not_unknown", h1_charging_with_unknown_drive_state_is_not_unknown },
    { "m1_repeated_first_frame_no_second_fc_no_hard_reject", m1_repeated_first_frame_no_second_fc_no_hard_reject },
    { "m2_unsolicited_frames_halt_polling_60s", m2_unsolicited_frames_halt_polling_60s },
    { "m2_conservative_no_halt_for_two_or_slow_frames", m2_conservative_no_halt_for_two_or_slow_frames },
    { "m2_frames_right_after_our_transaction_or_while_waiting_are_not_counted", m2_frames_right_after_our_transaction_or_while_waiting_are_not_counted },
    { "m3_poller_checks_stop_before_sending", m3_poller_checks_stop_before_sending },
    { "m3_poller_halts_after_hard_reject_without_fsm_lock", m3_poller_halts_after_hard_reject_without_fsm_lock },
    { "m3_idle_poller_never_feeds_isotp", m3_idle_poller_never_feeds_isotp },
    { "m3_sink_ignores_frames_with_gate_closed_or_nothing_outstanding", m3_sink_ignores_frames_with_gate_closed_or_nothing_outstanding },
    { "m3_service_wait_aborts_when_nothing_outstanding", m3_service_wait_aborts_when_nothing_outstanding },
    { "m3_state_dids_served_first_under_heavy_load", m3_state_dids_served_first_under_heavy_load },
    { "m4_value_outside_state_map_is_unknown", m4_value_outside_state_map_is_unknown },
    { "m4_constant_wrong_state_does_not_defeat_park_cap_and_drive_off", m4_constant_wrong_state_does_not_defeat_park_cap_and_drive_off },
    { "m4_table_needs_a_complete_state_map", m4_table_needs_a_complete_state_map },
    { "m4_csv_state_map", m4_csv_state_map },
    { "l1_verified_rows_with_placeholder_ids_rejected", l1_verified_rows_with_placeholder_ids_rejected },
    { "l2_poller_gate_is_22_only_by_default_and_denies_every_other_service", l2_poller_gate_is_22_only_by_default_and_denies_every_other_service },
    { "l3_state_age_window_follows_active_profile", l3_state_age_window_follows_active_profile },
    { "txdis_poller_with_refusing_hal_is_bounded_and_never_faults", txdis_poller_with_refusing_hal_is_bounded_and_never_faults },
    { "txdis_poller_with_tx_disabled_hal_never_requests", txdis_poller_with_tx_disabled_hal_never_requests },
    { "batch_real_dashboard_reads_every_did_once_then_polling_ends", batch_real_dashboard_reads_every_did_once_then_polling_ends },
    { "batch_real_soc_overshoot_is_100_percent_and_speed_ff_is_not_available", batch_real_soc_overshoot_is_100_percent_and_speed_ff_is_not_available },
    { "batch_real_driving_reads_only_the_ev_trip_set", batch_real_driving_reads_only_the_ev_trip_set },
    { "batch_real_driving_order_is_soc_speed_first_temperatures_last", batch_real_driving_order_is_soc_speed_first_temperatures_last },
    { "batch_real_dashboard_order_is_not_ranked", batch_real_dashboard_order_is_not_ranked },
    { "batch_real_charging_reads_the_charging_column", batch_real_charging_reads_the_charging_column },
    { "batch_a_refused_or_silent_did_does_not_hold_the_batch_open", batch_a_refused_or_silent_did_does_not_hold_the_batch_open },
    { "batch_mock_table_batch_ends_by_itself_and_a_new_request_starts_a_new_batch", batch_mock_table_batch_ends_by_itself_and_a_new_request_starts_a_new_batch },
    { "batch_cell_job_keeps_the_batch_open_until_done", batch_cell_job_keeps_the_batch_open_until_done },
    { "batch_dtc_job_keeps_the_batch_open_until_done", batch_dtc_job_keeps_the_batch_open_until_done },
    { "batch_dtc_0x04_window_after_a_start_that_reads_nothing_new_closes_in_seconds", batch_dtc_0x04_window_after_a_start_that_reads_nothing_new_closes_in_seconds },
    { "cellrange_validation", cellrange_validation },
    { "cellrange_reaches_the_gate_core_and_the_poller_checks_it", cellrange_reaches_the_gate_core_and_the_poller_checks_it },
    { "cellrange_full_pass_in_six_chunks", cellrange_full_pass_in_six_chunks },
    { "cellrange_values_and_implausible_cells", cellrange_values_and_implausible_cells },
    { "cellrange_failed_reads_leave_cells_unread_and_three_in_a_row_fail_the_job", cellrange_failed_reads_leave_cells_unread_and_three_in_a_row_fail_the_job },
    { "cellrange_stop_in_the_middle_fails_the_job_resets_the_pass_and_sends_nothing", cellrange_stop_in_the_middle_fails_the_job_resets_the_pass_and_sends_nothing },
    { "cellrange_start_without_a_session_is_refused_and_sends_nothing", cellrange_start_without_a_session_is_refused_and_sends_nothing },
    { "cellrange_pass_age_and_cursor", cellrange_pass_age_and_cursor },
    { "cellrange_chunk_end_margin_and_hard_bound", cellrange_chunk_end_margin_and_hard_bound },
    { "honour_property_no_early_read_and_no_missed_due_row", honour_property_no_early_read_and_no_missed_due_row },
    { "honour_slow_rows_are_read_every_ten_minutes", honour_slow_rows_are_read_every_ten_minutes },
    { "honour_times_survive_batches_profiles_and_off_and_reset_only_by_sleep", honour_times_survive_batches_profiles_and_off_and_reset_only_by_sleep },
    { "honour_a_silent_ecu_costs_one_timeout_per_batch", honour_a_silent_ecu_costs_one_timeout_per_batch },
    { "honour_a_refused_row_does_not_silence_its_ecu", honour_a_refused_row_does_not_silence_its_ecu },
    { "power_never_invalid_when_v_and_i_are_apart_or_the_batch_stops", power_never_invalid_when_v_and_i_are_apart_or_the_batch_stops },
    { "honour_hv_voltage_and_current_are_read_as_a_pair_at_the_5s_tick", honour_hv_voltage_and_current_are_read_as_a_pair_at_the_5s_tick },
    { "honour_state_dids_are_read_in_every_batch_and_never_silenced", honour_state_dids_are_read_in_every_batch_and_never_silenced },
    { "derive_charge_power_is_max_zero_minus_hv_power", derive_charge_power_is_max_zero_minus_hv_power },
    { "bms_multiframe_needs_fc_within_75ms", bms_multiframe_needs_fc_within_75ms },
    { "bms_1e32_and_obc_1dda_multiframe_decode_with_the_wake", bms_1e32_and_obc_1dda_multiframe_decode_with_the_wake },
    { "bms_multiframe_without_the_wake_fails_the_way_09g_did", bms_multiframe_without_the_wake_fails_the_way_09g_did },
    { "webjob_dtc_read_starts_a_web_batch_and_keeps_the_records", webjob_dtc_read_starts_a_web_batch_and_keeps_the_records },
    { "webjob_lock_gate_refuses_cells_dtc_charge_and_batch_and_sends_nothing", webjob_lock_gate_refuses_cells_dtc_charge_and_batch_and_sends_nothing },
    { "webjob_dtc_failures_and_bad_input", webjob_dtc_failures_and_bad_input },
    { "webjob_dtc_status_mask_ff_is_a_good_answer_empty_or_with_25_codes", webjob_dtc_status_mask_ff_is_a_good_answer_empty_or_with_25_codes },
    { "webjob_dtc_car_scanner_gateway_reply_27_records_with_mask_ae", webjob_dtc_car_scanner_gateway_reply_27_records_with_mask_ae },
    { "webjob_dtc_list_longer_than_the_buffer_is_cut_with_a_count_and_more", webjob_dtc_list_longer_than_the_buffer_is_cut_with_a_count_and_more },
    { "webjob_dtc_response_pending_is_waited_for_and_bounded", webjob_dtc_response_pending_is_waited_for_and_bounded },
    { "webjob_cell_check_survives_the_sleep_between_chunks_and_reaches_108", webjob_cell_check_survives_the_sleep_between_chunks_and_reaches_108 },
    { "webjob_cancel_dtc_before_the_request_sends_nothing_and_a_new_read_follows", webjob_cancel_dtc_before_the_request_sends_nothing_and_a_new_read_follows },
    { "webjob_cancel_dtc_while_the_answer_is_on_its_way_ignores_the_late_answer", webjob_cancel_dtc_while_the_answer_is_on_its_way_ignores_the_late_answer },
    { "webjob_supersede_dtc_cancels_the_running_read_for_a_new_ble_request", webjob_supersede_dtc_cancels_the_running_read_for_a_new_ble_request },
    { "webjob_cancel_cell_check_keeps_the_partial_pass_and_sends_nothing_more", webjob_cancel_cell_check_keeps_the_partial_pass_and_sends_nothing_more },
    { "webjob_resumed_check_after_a_cancel_never_resets_the_pass_mid_run", webjob_resumed_check_after_a_cancel_never_resets_the_pass_mid_run },
    { "webjob_cancel_with_nothing_running_and_a_queued_request", webjob_cancel_with_nothing_running_and_a_queued_request },
    { "stop_job_ble_cell_check_is_stopped_with_the_partial_cells_kept", stop_job_ble_cell_check_is_stopped_with_the_partial_cells_kept },
    { "a_session_that_ends_under_a_cell_job_ends_stopped_with_the_partial_kept", a_session_that_ends_under_a_cell_job_ends_stopped_with_the_partial_kept },
    { "stop_job_ble_dtc_read_clears_the_slot_and_ignores_the_late_answer", stop_job_ble_dtc_read_clears_the_slot_and_ignores_the_late_answer },
    { "a_new_dtc_request_supersedes_a_running_cell_check", a_new_dtc_request_supersedes_a_running_cell_check },
    { "webjob_cell_check_runs_the_chunks_of_the_ble_job_and_stores_cell_count", webjob_cell_check_runs_the_chunks_of_the_ble_job_and_stores_cell_count },
    { "webjob_job_without_a_polling_session_fails_after_3s_and_sends_nothing", webjob_job_without_a_polling_session_fails_after_3s_and_sends_nothing },
    { "webjob_fuzz_only_table_reads_and_the_three_dtc_ecus_ever_leave", webjob_fuzz_only_table_reads_and_the_three_dtc_ecus_ever_leave },
};
const size_t cn_suite_poller_n = sizeof cn_suite_poller / sizeof cn_suite_poller[0];

#include <signal.h>
#include <unistd.h>
static const char *volatile g_cur;
static void on_alarm(int s)
{
    (void)s;
    (void)!write(1, "TIMEOUT in test: ", 17);
    (void)!write(1, g_cur, strlen(g_cur));
    (void)!write(1, "\n", 1);
    _exit(3);
}
static void arm(const char *n) { fflush(stdout); g_cur = n; (void)alarm(60); }
static void disarm(void) { (void)alarm(0); }
static void out(const char *s) { fputs(s, stdout); }
int main(int argc, char **argv)
{
    const cn_test_case_t *suites[] = { cn_suite_poller };
    size_t counts[] = { cn_suite_poller_n };
    signal(SIGALRM, on_alarm);
    cn_test_set_out(out);
    cn_test_set_watch(arm, disarm);
    return cn_test_run(suites, counts, 1, argc > 1 ? argv[1] : NULL) == 0 ? 0 : 1;
}
