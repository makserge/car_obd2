/* SPDX-License-Identifier: Apache-2.0 - TX gate, whitelist, tables */
#include <string.h>

#include "cn_adapter_fsm.h"
#include "cn_isotp.h"
#include "cn_mock_can.h"
#include "cn_test.h"

/* two ECUs, MOCK ids */
static const cn_ecu_t t2_ecus[2] = { { 0x5A1, 0x5A9, false }, { 0x5B1, 0x5B9, false } };
static const cn_did_t t2_dids[5] = {
    { 0xE001, 0, false, 1000 }, { 0xE002, 0, false, 1000 }, { 0xE003, 1, false, 1000 },
    { 0xE004, 0, false, 1000 }, { 0xE005, 0, false, 1000 },
};
static const cn_tables_t tbl2 = { t2_ecus, 2, t2_dids, 5, { 0u, 0u, 0u } };
/* DID 0xE001 needs the extended session */
static const cn_did_t text_dids[2] = { { 0xE001, 0, true, 1000 }, { 0xE003, 1, false, 1000 } };
static const cn_tables_t tbl_ext = { t2_ecus, 2, text_dids, 2, { 0u, 0u, 0u } };

typedef struct {
    uint32_t now;
    cn_mock_t mock;
    cn_hal_t hal;
    cn_car_awake_t aw;
    cn_gate_t g;
    uint32_t hard;
} ge_t;

static uint32_t ge_clk(void *c) { return ((ge_t *)c)->now; }
static void ge_hard(void *c, cn_gate_result_t r) { (void)r; ((ge_t *)c)->hard++; }

static void ge_init(ge_t *e, const cn_tables_t *tbl, bool qualify)
{
    memset(e, 0, sizeof *e);
    e->now = 1000;
    cn_mock_init(&e->mock, ge_clk, e, tbl);
    cn_mock_hal(&e->mock, &e->hal);
    cn_car_awake_init(&e->aw, tbl, e->now);
    cn_gate_init(&e->g, &e->hal, tbl, &e->aw);
    cn_gate_set_hard_cb(&e->g, ge_hard, e);
    if (qualify) {
        for (int i = 0; i < 600 && !cn_car_awake_qualified(&e->aw); i++) {
            e->now += 100;
            cn_car_awake_tick(&e->aw, e->now, 14200);
            for (uint32_t k = 0; k < 40; k++) {
                cn_can_frame_t f;
                memset(&f, 0, sizeof f);
                f.id = 0x200u + (k % 16u);
                f.len = 8;
                cn_car_awake_on_frame(&e->aw, &f, e->now);
            }
        }
        cn_gate_set_state(&e->g, 3);
        cn_gate_set_app(&e->g, true);
        (void)cn_gate_open(&e->g);
    }
}

static cn_can_frame_t sf(uint32_t id, const uint8_t *p, uint8_t n)
{
    cn_can_frame_t f;
    memset(&f, CN_ISOTP_PAD, sizeof f);
    f.id = id;
    f.ext = false;
    f.len = 8;
    f.data[0] = n;
    memcpy(&f.data[1], p, n);
    return f;
}

static const uint8_t rd1[3] = { 0x22, 0xE0, 0x01 };

static void gate_whitelist_all_sids(void)
{
    const cn_tables_t *t = &cn_mock_tables;
    for (unsigned sid = 0; sid < 256; sid++) {
        uint8_t p1[1] = { (uint8_t)sid };
        CN_ASSERT(cn_uds_whitelist_check(t, 0, p1, 1) != CN_GATE_OK);        /* a bare SID never passes */
        for (unsigned sub = 0; sub < 256; sub++) {
            uint8_t p2[2] = { (uint8_t)sid, (uint8_t)sub };
            bool allowed = (sid == 0x10u && sub == 0x01u) || (sid == 0x3Eu && sub == 0x80u);
            CN_ASSERT_EQ(cn_uds_whitelist_check(t, 0, p2, 2) == CN_GATE_OK, allowed);
            static const uint8_t third[] = { 0x00, 0x01, 0x05, 0x06, 0xFF };
            for (size_t k = 0; k < sizeof third; k++) {
                uint8_t p3[3] = { (uint8_t)sid, (uint8_t)sub, third[k] };
                uint16_t did = (uint16_t)((sub << 8) | third[k]);
                bool ok3 = sid == 0x22u && (did >= 0xE001u && did <= 0xE005u);
                CN_ASSERT_EQ(cn_uds_whitelist_check(t, 0, p3, 3) == CN_GATE_OK, ok3);
            }
        }
    }
}

static void gate_whitelist_all_dids(void)
{
    for (unsigned did = 0; did < 65536u; did++) {
        uint8_t p[3] = { 0x22, (uint8_t)(did >> 8), (uint8_t)did };
        bool known = did >= 0xE001u && did <= 0xE005u;
        CN_ASSERT_EQ(cn_uds_whitelist_check(&cn_mock_tables, 0, p, 3) == CN_GATE_OK, known);
    }
}

static void gate_forbidden_services_denied_by_name(void)
{
    struct { uint8_t sid; const char *name; } k[] = {
        { 0x2E, "WriteDataByIdentifier" }, { 0x2F, "IOControl" }, { 0x31, "RoutineControl" },
        { 0x27, "SecurityAccess" }, { 0x11, "ECUReset" }, { 0x28, "CommunicationControl" },
        { 0x85, "ControlDTCSetting" }, { 0x14, "ClearDTC" }, { 0x34, "RequestDownload" },
        { 0x35, "RequestUpload" }, { 0x36, "TransferData" }, { 0x37, "TransferExit" },
        { 0x3D, "WriteMemoryByAddress" }, { 0x23, "ReadMemoryByAddress" },
        { 0x01, "OBD01" }, { 0x02, "OBD02" }, { 0x03, "OBD03" }, { 0x04, "OBD04" }, { 0x05, "OBD05" },
        { 0x06, "OBD06" }, { 0x07, "OBD07" }, { 0x08, "OBD08" }, { 0x09, "OBD09" }, { 0x0A, "OBD0A" },
    };
    for (size_t i = 0; i < sizeof k / sizeof k[0]; i++) {
        uint8_t p[6] = { k[i].sid, 0xE0, 0x01, 0xAA, 0x55, 0x00 };
        for (size_t len = 1; len <= 6; len++) {
            CN_ASSERT_EQ(cn_uds_whitelist_check(&cn_mock_tables, 0, p, len), CN_GATE_DENY_FORBIDDEN_SID);
        }
        CN_ASSERT(cn_uds_sid_is_forbidden(k[i].sid));
        CN_ASSERT(cn_uds_forbidden_name(k[i].sid) != NULL);
    }
    CN_ASSERT(!cn_uds_sid_is_forbidden(0x22));
    CN_ASSERT(!cn_uds_sid_is_forbidden(0x10));
    CN_ASSERT(!cn_uds_sid_is_forbidden(0x3E));
    CN_ASSERT(!cn_uds_sid_is_forbidden(0x19));      /* 2026-12-02: removed from the hard-deny list, see below */
}

/* 2026-12-02 (DTC_CORE_SCOPE.md): 0x19 ReadDTCInformation is whitelisted for EXACTLY ONE 3-byte request
 * (19 02 0C, reportDTCByStatusMask, pending+confirmed mask) -- every other subfunction or mask is still denied,
 * and read-only mode (CARNAV_GATE_22_ONLY) must let this one exact pattern through without opening up 0x19 broadly. */
static void gate_dtc_read_exact_match_only(void)
{
    uint8_t good[3] = { 0x19, 0x02, 0xAE };   /* 2026-12-10j: the one mask (CN_UDS_DTC_STATUS_MASK) */
    uint8_t old_mask[3] = { 0x19, 0x02, 0x0C };    /* the 10i mask: not whitelisted any more */
    CN_ASSERT_EQ(cn_uds_whitelist_check(&cn_mock_tables, 0, old_mask, 3), CN_GATE_DENY_SUBFUNC);
    CN_ASSERT_EQ(cn_uds_whitelist_check(&cn_mock_tables, 0, good, 3), CN_GATE_OK);
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&cn_mock_tables, 0, good, 3, true), CN_GATE_OK);   /* read-only mode too */

    uint8_t wrong_mask[3] = { 0x19, 0x02, 0xFF };   /* the bench tool's broad mask: still refused by the core gate */
    CN_ASSERT_EQ(cn_uds_whitelist_check(&cn_mock_tables, 0, wrong_mask, 3), CN_GATE_DENY_SUBFUNC);
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&cn_mock_tables, 0, wrong_mask, 3, true), CN_GATE_DENY_SUBFUNC);

    uint8_t wrong_subfn[3] = { 0x19, 0x04, 0xAE };  /* reportDTCSnapshotRecordByDTCNumber: not this feature */
    CN_ASSERT_EQ(cn_uds_whitelist_check(&cn_mock_tables, 0, wrong_subfn, 3), CN_GATE_DENY_SUBFUNC);

    uint8_t too_short[2] = { 0x19, 0x02 };
    CN_ASSERT_EQ(cn_uds_whitelist_check(&cn_mock_tables, 0, too_short, 2), CN_GATE_DENY_SUBFUNC);
    uint8_t too_long[4] = { 0x19, 0x02, 0xAE, 0x00 };
    CN_ASSERT_EQ(cn_uds_whitelist_check(&cn_mock_tables, 0, too_long, 4), CN_GATE_DENY_SUBFUNC);

    CN_ASSERT_EQ(cn_uds_whitelist_check(&cn_mock_tables, 1, good, 3), CN_GATE_DENY_ARG);  /* ECU 1 does not exist in this table */

    /* read-only mode still blocks every other SID exactly as before, 0x19 is the only addition */
    uint8_t other_sid[3] = { 0x2E, 0x02, 0x0C };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&cn_mock_tables, 0, other_sid, 3, true), CN_GATE_DENY_FORBIDDEN_SID);
}

static void gate_did_rules(void)
{
    uint8_t p[1 + 2 * 6] = { 0x22, 0xE0, 0x01, 0xE0, 0x02, 0xE0, 0x04, 0xE0, 0x05, 0xE0, 0x01, 0xE0, 0x02 };
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, p, 1 + 2 * 4), CN_GATE_OK);        /* 4 DIDs */
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, p, 1 + 2 * 5), CN_GATE_DENY_LEN);  /* 5 DIDs */
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, p, 2), CN_GATE_DENY_LEN);
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, p, 4), CN_GATE_DENY_LEN);          /* odd DID bytes */
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, p, 1), CN_GATE_DENY_LEN);
    uint8_t other[3] = { 0x22, 0xE0, 0x03 };                                          /* DID of ECU 1 */
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, other, 3), CN_GATE_DENY_DID);
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 1, other, 3), CN_GATE_OK);
    uint8_t unknown[3] = { 0x22, 0xF1, 0x90 };
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, unknown, 3), CN_GATE_DENY_DID);
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 9, p, 3), CN_GATE_DENY_ARG);
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, NULL, 3), CN_GATE_DENY_ARG);
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, p, 0), CN_GATE_DENY_LEN);
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, p, CN_GATE_MAX_REQ_LEN + 1u), CN_GATE_DENY_LEN);
}

static void gate_session_control_limits(void)
{
    uint8_t d1[2] = { 0x10, 0x01 }, d3[2] = { 0x10, 0x03 };
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, d1, 2), CN_GATE_OK);
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, d3, 2), CN_GATE_DENY_SUBFUNC);     /* no DID needs it */
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl_ext, 0, d3, 2), CN_GATE_OK);            /* ECU 0 has a flagged DID */
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl_ext, 1, d3, 2), CN_GATE_DENY_SUBFUNC);  /* ECU 1 has none */
    for (unsigned s = 0; s < 256; s++) {
        uint8_t p[2] = { 0x10, (uint8_t)s };
        bool ok = s == 1u || s == 3u;
        CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl_ext, 0, p, 2) == CN_GATE_OK, ok);
        CN_ASSERT(cn_uds_whitelist_check(&tbl2, 0, p, 2) == CN_GATE_OK ? s == 1u : true);
    }
    uint8_t one[1] = { 0x10 }, three[3] = { 0x10, 0x01, 0x00 };
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, one, 1), CN_GATE_DENY_LEN);
    CN_ASSERT_EQ(cn_uds_whitelist_check(&tbl2, 0, three, 3), CN_GATE_DENY_LEN);
}

static void gate_tester_present_rules(void)
{
    ge_t e;
    ge_init(&e, &tbl_ext, true);
    uint8_t tp[2] = { 0x3E, 0x80 }, tp0[2] = { 0x3E, 0x00 }, s3[2] = { 0x10, 0x03 }, s1[2] = { 0x10, 0x01 };
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, tp0, 2, e.now), CN_GATE_DENY_SUBFUNC);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, tp, 2, e.now), CN_GATE_DENY_SESSION);      /* default session */
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, s3, 2, e.now), CN_GATE_OK);
    cn_gate_request_done(&e.g);
    e.now += 100;
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, tp, 2, e.now), CN_GATE_OK);
    cn_gate_request_done(&e.g);
    e.now += 1000;
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, tp, 2, e.now), CN_GATE_DENY_TP_RATE);      /* < 2 s */
    e.now += 1100;
    cn_gate_set_app(&e.g, false);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, tp, 2, e.now), CN_GATE_DENY_NO_APP);       /* never without app */
    cn_gate_set_app(&e.g, true);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, tp, 2, e.now), CN_GATE_OK);
    cn_gate_request_done(&e.g);
    e.now += 100;
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, s1, 2, e.now), CN_GATE_OK);                /* back to default */
    cn_gate_request_done(&e.g);
    e.now += 3000;
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, tp, 2, e.now), CN_GATE_DENY_SESSION);
}

static void gate_denies_when_not_ready(void)
{
    ge_t e;
    ge_init(&e, &tbl2, false);                       /* not qualified, closed, state 0 */
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now), CN_GATE_DENY_CLOSED);
    cn_gate_set_state(&e.g, 3);
    (void)cn_gate_open(&e.g);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now), CN_GATE_DENY_NOT_QUALIFIED);
    ge_t q;
    ge_init(&q, &tbl2, true);
    cn_gate_set_state(&q.g, 2);
    CN_ASSERT_EQ(cn_gate_request(&q.g, 0, rd1, 3, q.now), CN_GATE_DENY_STATE);
    cn_gate_set_state(&q.g, 5);
    CN_ASSERT_EQ(cn_gate_request(&q.g, 0, rd1, 3, q.now), CN_GATE_DENY_STATE);
    cn_gate_set_state(&q.g, 4);
    cn_gate_set_app(&q.g, false);
    CN_ASSERT_EQ(cn_gate_request(&q.g, 0, rd1, 3, q.now), CN_GATE_DENY_NO_APP);
    cn_gate_set_app(&q.g, true);
    cn_gate_lock(&q.g);
    CN_ASSERT_EQ(cn_gate_request(&q.g, 0, rd1, 3, q.now), CN_GATE_DENY_LOCKED);
    CN_ASSERT(!cn_gate_open(&q.g));                   /* a locked gate cannot be opened */
    cn_gate_unlock(&q.g);
    CN_ASSERT(cn_gate_open(&q.g));
    CN_ASSERT_EQ(cn_gate_request(&q.g, 0, rd1, 3, q.now), CN_GATE_OK);
    CN_ASSERT_EQ(q.hard, 0);                          /* none of these is a hard reject */
}

static void gate_rate_limits(void)
{
    ge_t e;
    ge_init(&e, &tbl2, true);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now), CN_GATE_OK);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now + 500), CN_GATE_DENY_BUSY);  /* 1 outstanding */
    cn_gate_request_done(&e.g);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now + 49), CN_GATE_DENY_RATE_GAP);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now + 50), CN_GATE_OK);
    cn_gate_request_done(&e.g);

    /* 10 per second */
    ge_init(&e, &tbl2, true);
    uint32_t t0 = e.now;
    for (uint32_t i = 0; i < 10; i++) {
        CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, t0 + i * 60u), CN_GATE_OK);
        cn_gate_request_done(&e.g);
    }
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, t0 + 600u), CN_GATE_DENY_RATE_WINDOW);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, t0 + 999u), CN_GATE_DENY_RATE_WINDOW);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, t0 + 1000u), CN_GATE_OK);
    cn_gate_request_done(&e.g);

    /* 2000 per wake cycle */
    ge_init(&e, &tbl2, true);
    e.g.cycle_count = CN_MAX_REQ_PER_CYCLE - 1u;
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now), CN_GATE_OK);
    cn_gate_request_done(&e.g);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now + 2000), CN_GATE_DENY_CYCLE_CAP);
    cn_gate_new_cycle(&e.g);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now + 2000), CN_GATE_OK);
    CN_ASSERT_EQ(e.hard, 0);
}

static void gate_single_frame_must_match_authorisation(void)
{
    ge_t e;
    ge_init(&e, &tbl2, true);
    cn_can_frame_t f = sf(0x5A1, rd1, 3);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &f), CN_GATE_DENY_MISMATCH);            /* no request yet */
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now), CN_GATE_OK);
    uint8_t other[3] = { 0x22, 0xE0, 0x02 };
    cn_can_frame_t g = sf(0x5A1, other, 3);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &g), CN_GATE_DENY_MISMATCH);            /* different payload */
    cn_can_frame_t w = sf(0x5B1, rd1, 3);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &w), CN_GATE_DENY_MISMATCH);            /* other ECU */
    cn_can_frame_t fn = sf(0x7DF, rd1, 3);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &fn), CN_GATE_DENY_ID);                 /* functional */
    cn_can_frame_t un = sf(0x123, rd1, 3);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &un), CN_GATE_DENY_ID);
    cn_can_frame_t x29 = sf(0x5A1, rd1, 3);
    x29.ext = true;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &x29), CN_GATE_DENY_ID);
    cn_can_frame_t sh = sf(0x5A1, rd1, 3);
    sh.len = 7;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &sh), CN_GATE_DENY_ISOTP_FORMAT);
    CN_ASSERT_EQ(e.mock.tx_count, 0);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &f), CN_GATE_OK);
    CN_ASSERT_EQ(e.mock.tx_count, 1);
    CN_ASSERT_EQ(e.mock.tx_not_single_shot, 0);                                      /* always single shot */
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &f), CN_GATE_DENY_MISMATCH);            /* authorisation consumed */
    CN_ASSERT_EQ(e.mock.tx_count, 1);
    CN_ASSERT(e.hard > 0);
}

static void gate_multi_frame_request_and_response_end_to_end(void)
{
    ge_t e;
    ge_init(&e, &tbl2, true);
    cn_mock_set_ecu_did_len(&e.mock, 6);                         /* long answer: multi-frame both ways */
    cn_isotp_t it;
    cn_isotp_init(&it, 0x5A1, 0x5A9, false, cn_gate_isotp_out, &e.g);
    uint8_t req[9] = { 0x22, 0xE0, 0x01, 0xE0, 0x02, 0xE0, 0x04, 0xE0, 0x05 };
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, req, sizeof req, e.now), CN_GATE_OK);
    CN_ASSERT_EQ(cn_isotp_send(&it, req, sizeof req, e.now), CN_ISOTP_OK);       /* FF through the gate */
    CN_ASSERT_EQ(e.mock.tx_count, 1);
    for (int i = 0; i < 100 && !cn_isotp_rx_ready(&it); i++) {
        cn_can_frame_t f;
        while (e.hal.can_rx(e.hal.ctx, &f) != 0) {
            cn_gate_on_rx(&e.g, &f);
            CN_ASSERT_EQ(cn_isotp_on_frame(&it, &f, e.now), CN_ISOTP_OK);
        }
        (void)cn_isotp_poll(&it, e.now);
        e.now += 10;
    }
    CN_ASSERT(cn_isotp_rx_ready(&it));
    uint8_t resp[CN_ISOTP_MAX_PAYLOAD];
    size_t n = cn_isotp_take(&it, resp, sizeof resp);
    CN_ASSERT_EQ(n, 1 + 4 * (2 + 6));
    CN_ASSERT_EQ(resp[0], 0x62);
    CN_ASSERT_EQ(e.mock.tx_count, 3);                            /* FF, CF, one FC */
    CN_ASSERT_EQ(e.hard, 0);
    cn_gate_request_done(&e.g);
}

static void gate_multi_frame_tampering_denied(void)
{
    ge_t e;
    ge_init(&e, &tbl2, true);
    uint8_t req[9] = { 0x22, 0xE0, 0x01, 0xE0, 0x02, 0xE0, 0x04, 0xE0, 0x05 };
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, req, sizeof req, e.now), CN_GATE_OK);
    cn_can_frame_t ff;
    memset(&ff, CN_ISOTP_PAD, sizeof ff);
    ff.id = 0x5A1; ff.ext = false; ff.len = 8; ff.data[0] = 0x10; ff.data[1] = 9;
    memcpy(&ff.data[2], req, 6);
    cn_can_frame_t bad = ff;
    bad.data[3] = 0x2E;                                           /* try to smuggle a WriteDataByIdentifier */
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &bad), CN_GATE_DENY_MISMATCH);
    bad = ff;
    bad.data[1] = 10;                                             /* wrong length */
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &bad), CN_GATE_DENY_MISMATCH);
    cn_can_frame_t cf0;
    memset(&cf0, CN_ISOTP_PAD, sizeof cf0);
    cf0.id = 0x5A1; cf0.ext = false; cf0.len = 8; cf0.data[0] = 0x21;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &cf0), CN_GATE_DENY_MISMATCH);   /* CF before FF */
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &ff), CN_GATE_OK);
    cn_can_frame_t cf = cf0;
    memcpy(&cf.data[1], &req[6], 3);
    cf.data[0] = 0x22;                                            /* wrong sequence number */
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &cf), CN_GATE_DENY_MISMATCH);
    cf.data[0] = 0x21;
    cf.data[2] = 0x00;                                            /* wrong content */
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &cf), CN_GATE_DENY_MISMATCH);
    cf.data[2] = req[7];
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &cf), CN_GATE_OK);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &cf), CN_GATE_DENY_MISMATCH);    /* nothing left to send */
    CN_ASSERT_EQ(e.mock.tx_count, 2);
}

static void gate_flow_control_needs_credit(void)
{
    ge_t e;
    ge_init(&e, &tbl2, true);
    cn_can_frame_t fc;
    memset(&fc, CN_ISOTP_PAD, sizeof fc);
    fc.id = 0x5A1; fc.ext = false; fc.len = 8; fc.data[0] = 0x30; fc.data[1] = 0; fc.data[2] = 0;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &fc), CN_GATE_DENY_NO_FC_CREDIT);        /* nothing outstanding */
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now), CN_GATE_OK);
    cn_can_frame_t req = sf(0x5A1, rd1, 3);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &req), CN_GATE_OK);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &fc), CN_GATE_DENY_NO_FC_CREDIT);        /* ECU sent no FF yet */
    cn_can_frame_t wrong;
    memset(&wrong, 0, sizeof wrong);
    wrong.id = 0x5B9; wrong.len = 8; wrong.data[0] = 0x10;                           /* FF from another ECU */
    cn_gate_on_rx(&e.g, &wrong);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &fc), CN_GATE_DENY_NO_FC_CREDIT);
    cn_can_frame_t ff = wrong;
    ff.id = 0x5A9;
    cn_gate_on_rx(&e.g, &ff);
    cn_can_frame_t bs = fc;
    bs.data[1] = 5;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &bs), CN_GATE_DENY_ISOTP_FORMAT);        /* only BS 0 */
    cn_can_frame_t wt = fc;
    wt.data[0] = 0x31;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &wt), CN_GATE_DENY_ISOTP_FORMAT);        /* never WAIT */
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &fc), CN_GATE_OK);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &fc), CN_GATE_DENY_NO_FC_CREDIT);        /* one credit, one FC */
    cn_can_frame_t pci4 = fc;
    pci4.data[0] = 0x40;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &pci4), CN_GATE_DENY_ISOTP_FORMAT);
}

static void gate_drain_and_close_behaviour(void)
{
    ge_t e;
    ge_init(&e, &tbl2, true);
    uint8_t req[9] = { 0x22, 0xE0, 0x01, 0xE0, 0x02, 0xE0, 0x04, 0xE0, 0x05 };
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, req, sizeof req, e.now), CN_GATE_OK);
    cn_gate_set_draining(&e.g, true);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now + 100), CN_GATE_DENY_DRAINING);
    cn_isotp_t it;
    cn_isotp_init(&it, 0x5A1, 0x5A9, false, cn_gate_isotp_out, &e.g);
    CN_ASSERT_EQ(cn_isotp_send(&it, req, sizeof req, e.now), CN_ISOTP_OK);   /* current transaction continues */
    cn_gate_close(&e.g);
    CN_ASSERT(!cn_gate_outstanding(&e.g));
    cn_can_frame_t cf;
    memset(&cf, 0, sizeof cf);
    cf.id = 0x5A1; cf.len = 8; cf.data[0] = 0x21;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &cf), CN_GATE_DENY_CLOSED);
    CN_ASSERT_EQ(e.mock.tx_count, 1);
    CN_ASSERT(!e.g.draining);
}

static void gate_hal_failure_is_soft(void)
{
    ge_t e;
    ge_init(&e, &tbl2, true);
    e.mock.fail_tx = true;
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, rd1, 3, e.now), CN_GATE_OK);
    cn_can_frame_t f = sf(0x5A1, rd1, 3);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &f), CN_GATE_TX_FAIL);
    CN_ASSERT_EQ(e.hard, 0);
    e.mock.fail_tx = false;
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &f), CN_GATE_OK);                       /* authorisation survived */
}

static void gate_reason_classification(void)
{
    for (int r = 0; r < (int)CN_GATE_REASON_COUNT; r++) {
        bool hard = r >= (int)CN_GATE_DENY_ARG && r != (int)CN_GATE_DENY_STOP;   /* STOP is a soft deny appended last */
        CN_ASSERT_EQ(cn_gate_deny_is_hard((cn_gate_result_t)r), hard);
        CN_ASSERT(cn_gate_reason_name((cn_gate_result_t)r)[0] != '?');
    }
    CN_ASSERT(!cn_gate_deny_is_hard(CN_GATE_TX_FAIL));
    CN_ASSERT(!cn_gate_deny_is_hard(CN_GATE_DENY_RATE_GAP));
    CN_ASSERT(cn_gate_deny_is_hard(CN_GATE_DENY_FORBIDDEN_SID));
}

static void gate_tables_validation(void)
{
    CN_ASSERT(cn_tables_valid(&cn_mock_tables));
    CN_ASSERT(cn_tables_valid(&tbl2));
    CN_ASSERT(cn_tables_valid(&tbl_ext));
    cn_ecu_t fe[1] = { { 0x7DF, 0x7E8, false } };
    cn_did_t d[1] = { { 0xE001, 0, false, 1000 } };
    cn_tables_t t = { fe, 1, d, 1, { 0u, 0u, 0u } };
    CN_ASSERT(!cn_tables_valid(&t));                                  /* functional request id */
    cn_ecu_t fr[1] = { { 0x5A1, 0x7DF, false } };
    t.ecus = fr;
    CN_ASSERT(!cn_tables_valid(&t));
    cn_ecu_t f29[1] = { { 0x18DB33F1u, 0x18DAF110u, true } };
    t.ecus = f29;
    CN_ASSERT(!cn_tables_valid(&t));
    cn_ecu_t dup[2] = { { 0x5A1, 0x5A9, false }, { 0x5A9, 0x5B9, false } };
    t.ecus = dup;
    t.n_ecus = 2;
    CN_ASSERT(!cn_tables_valid(&t));                                  /* id reuse */
    cn_ecu_t big[1] = { { 0x800, 0x801, false } };
    t.ecus = big;
    t.n_ecus = 1;
    CN_ASSERT(!cn_tables_valid(&t));                                  /* not 11 bit */
    cn_did_t bad[1] = { { 0xE001, 3, false, 1000 } };
    t.ecus = t2_ecus;
    t.dids = bad;
    CN_ASSERT(!cn_tables_valid(&t));                                  /* DID points to missing ECU */
    CN_ASSERT(!cn_tables_valid(NULL));
    CN_ASSERT(cn_tables_is_own_id(&tbl2, 0x5A9, false));
    CN_ASSERT(cn_tables_is_own_id(&tbl2, 0x5A1, false));
    CN_ASSERT(!cn_tables_is_own_id(&tbl2, 0x5A9, true));
    CN_ASSERT(!cn_tables_is_own_id(&tbl2, 0x200, false));
    CN_ASSERT(cn_id_is_functional(0x7DF, false));
    CN_ASSERT(!cn_id_is_functional(0x7DF, true));
}

/* ====================== 2026-12-08: the ONE constant DID range (BMS cell voltages 1E40..1EAB), service 0x22, ECU 0 only ====================== */

/* five ECUs like the car (BMS = 0); two exact rows next to the range, one on the BMS (1E3D) and one past it on another ECU (1EAE is NOT a row of ECU 0) */
static const cn_ecu_t rg_ecus[5] = {
    { 0x5A1, 0x5A9, false }, { 0x5B1, 0x5B9, false }, { 0x5C1, 0x5C9, false }, { 0x5D1, 0x5D9, false }, { 0x5E1, 0x5E9, false },
};
static const cn_did_t rg_dids[4] = {
    { 0x1E3D, 0, false, 1000 }, { 0x1E3B, 0, false, 1000 }, { 0xE002, 1, false, 1000 }, { 0x1EAE, 2, false, 1000 },
};
static const cn_tables_t rg_tbl = { rg_ecus, 5, rg_dids, 4, { 0x1E40u, 108u, 0u } };
static const cn_tables_t rg_none = { rg_ecus, 5, rg_dids, 4, { 0x1E40u, 0u, 0u } };       /* count 0 = no range */
static const cn_tables_t rg_unset = { rg_ecus, 5, rg_dids, 4, { 0u, 0u, 0u } };                           /* a table that does not name a range at all */

static bool rg_exact(uint8_t ecu, uint16_t did)
{
    for (unsigned i = 0; i < 4u; i++) {
        if (rg_dids[i].did == did && rg_dids[i].ecu == ecu) {
            return true;
        }
    }
    return false;
}

static cn_gate_result_t rd22(const cn_tables_t *t, uint8_t ecu, uint16_t did, bool ro)
{
    uint8_t p[3] = { 0x22, (uint8_t)(did >> 8), (uint8_t)(did & 0xFFu) };
    return cn_uds_whitelist_check_ro(t, ecu, p, 3, ro);
}

/* the edges: 1E3F and 1EAC are OUT, 1E40 and 1EAB are IN; 1EAD / 1EAE (the module temperatures follow) are OUT */
static void gate_range_edges_1e3f_1e40_1eab_1eac(void)
{
    static const struct { uint16_t did; bool in; } k[] = {
        { 0x1E3E, false }, { 0x1E3F, false }, { 0x1E40, true }, { 0x1E41, true }, { 0x1E61, true }, { 0x1EAA, true }, { 0x1EAB, true },
        { 0x1EAC, false }, { 0x1EAD, false }, { 0x1EAE, false }, { 0x1EAF, false }, { 0x0000, false }, { 0xFFFF, false }, { 0x1E00, false },
        { 0x1F40, false }, { 0x1E41 + 0x100, false },
    };
    for (unsigned i = 0; i < sizeof k / sizeof k[0]; i++) {
        for (int ro = 0; ro < 2; ro++) {
            cn_gate_result_t r = rd22(&rg_tbl, 0, k[i].did, ro != 0);
            CN_ASSERT_EQ(r, k[i].in ? CN_GATE_OK : CN_GATE_DENY_DID);
        }
    }
    /* 1EAE is a row of ECU 2 in this test table: still not readable on the BMS */
    CN_ASSERT_EQ(rd22(&rg_tbl, 2, 0x1EAE, true), CN_GATE_OK);
    CN_ASSERT_EQ(rd22(&rg_tbl, 0, 0x1EAE, true), CN_GATE_DENY_DID);
    /* the exact rows still work, and only on their own ECU */
    CN_ASSERT_EQ(rd22(&rg_tbl, 0, 0x1E3D, true), CN_GATE_OK);
    CN_ASSERT_EQ(rd22(&rg_tbl, 1, 0x1E3D, true), CN_GATE_DENY_DID);
    /* the validity of the table with the range */
    CN_ASSERT(cn_tables_valid(&rg_tbl));
    CN_ASSERT(cn_tables_valid(&rg_none));
    CN_ASSERT(cn_tables_valid(&rg_unset));
}

/* every DID, every ECU, normal and read-only mode: readable exactly when it is an exact row of that ECU or in the range of ECU 0 */
static void gate_range_exhaustive_every_did_on_every_ecu(void)
{
    for (unsigned did = 0; did < 65536u; did++) {
        for (uint8_t ecu = 0; ecu < 5u; ecu++) {
            bool in = did >= 0x1E40u && did <= 0x1EABu && ecu == 0u;
            bool want = in || rg_exact(ecu, (uint16_t)did);
            CN_ASSERT_EQ(rd22(&rg_tbl, ecu, (uint16_t)did, false) == CN_GATE_OK, want);
            CN_ASSERT_EQ(rd22(&rg_tbl, ecu, (uint16_t)did, true) == CN_GATE_OK, want);
            /* count 0 (and a table that never named a range): the range does not exist, only the exact rows */
            CN_ASSERT_EQ(rd22(&rg_none, ecu, (uint16_t)did, true) == CN_GATE_OK, rg_exact(ecu, (uint16_t)did));
            CN_ASSERT_EQ(rd22(&rg_unset, ecu, (uint16_t)did, false) == CN_GATE_OK, rg_exact(ecu, (uint16_t)did));
        }
    }
    /* an ECU index outside the table is refused before the DID is looked at */
    CN_ASSERT_EQ(rd22(&rg_tbl, 5, 0x1E40, true), CN_GATE_DENY_ARG);
    CN_ASSERT_EQ(rd22(&rg_tbl, 200, 0x1E40, true), CN_GATE_DENY_ARG);
}

/* a request with several DIDs: every one of them must be allowed on the addressed ECU */
static void gate_range_multi_did_requests(void)
{
    uint8_t ok4[9] = { 0x22, 0x1E, 0x40, 0x1E, 0x41, 0x1E, 0xAA, 0x1E, 0xAB };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&rg_tbl, 0, ok4, sizeof ok4, true), CN_GATE_OK);          /* 4 DIDs, all in the range */
    uint8_t mixed[9] = { 0x22, 0x1E, 0x3D, 0x1E, 0x40, 0x1E, 0x3B, 0x1E, 0xAB };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&rg_tbl, 0, mixed, sizeof mixed, true), CN_GATE_OK);      /* exact rows and range DIDs together */
    uint8_t one_out[9] = { 0x22, 0x1E, 0x40, 0x1E, 0x41, 0x1E, 0xAC, 0x1E, 0x42 };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&rg_tbl, 0, one_out, sizeof one_out, true), CN_GATE_DENY_DID);   /* 1EAC is out */
    uint8_t low_out[9] = { 0x22, 0x1E, 0x3F, 0x1E, 0x41, 0x1E, 0x42, 0x1E, 0x43 };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&rg_tbl, 0, low_out, sizeof low_out, true), CN_GATE_DENY_DID);   /* 1E3F is out */
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&rg_tbl, 1, ok4, sizeof ok4, true), CN_GATE_DENY_DID);           /* wrong ECU */
    uint8_t five[11] = { 0x22, 0x1E, 0x40, 0x1E, 0x41, 0x1E, 0x42, 0x1E, 0x43, 0x1E, 0x44 };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&rg_tbl, 0, five, sizeof five, true), CN_GATE_DENY_LEN);         /* 5 DIDs: unchanged limit */
    uint8_t odd[4] = { 0x22, 0x1E, 0x40, 0x1E };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&rg_tbl, 0, odd, sizeof odd, true), CN_GATE_DENY_LEN);
}

/* the range is for service 0x22 ONLY: with a range DID every other service stays denied, in normal and in read-only mode */
static void gate_range_service_22_only(void)
{
    static const uint8_t sids[] = { 0x2E, 0x2F, 0x31, 0x34, 0x35, 0x36, 0x37, 0x3D, 0x23, 0x27, 0x28, 0x11, 0x14, 0x85, 0x01 };
    for (unsigned i = 0; i < sizeof sids; i++) {
        uint8_t w[5] = { sids[i], 0x1E, 0x40, 0x00, 0x01 };
        for (size_t n = 1; n <= sizeof w; n++) {
            for (int ro = 0; ro < 2; ro++) {
                cn_gate_result_t r = cn_uds_whitelist_check_ro(&rg_tbl, 0, w, n, ro != 0);
                CN_ASSERT(r != CN_GATE_OK);
                if (n == 5u || n == 4u || n == 3u) {
                    CN_ASSERT_EQ(r, CN_GATE_DENY_FORBIDDEN_SID);
                }
            }
        }
    }
    /* 0x10 / 0x3E / 0x19 are not widened by the range either */
    uint8_t s10[3] = { 0x10, 0x1E, 0x40 };
    CN_ASSERT(cn_uds_whitelist_check_ro(&rg_tbl, 0, s10, 3, false) != CN_GATE_OK);
    uint8_t s19[3] = { 0x19, 0x1E, 0x40 };
    CN_ASSERT(cn_uds_whitelist_check_ro(&rg_tbl, 0, s19, 3, true) != CN_GATE_OK);
    /* read-only mode: 0x22 passes (also on the range), 10 01 / 3E 80 do not (they do in the normal mode) */
    CN_ASSERT_EQ(rd22(&rg_tbl, 0, 0x1E61, true), CN_GATE_OK);
    const uint8_t s1001[2] = { 0x10, 0x01 }, s3e80[2] = { 0x3E, 0x80 };
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&rg_tbl, 0, s1001, 2, true), CN_GATE_DENY_SID);
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&rg_tbl, 0, s3e80, 2, true), CN_GATE_DENY_SID);
    CN_ASSERT_EQ(cn_uds_whitelist_check_ro(&rg_tbl, 0, s1001, 2, false), CN_GATE_OK);
}

/* the table check refuses every malformed range */
static void gate_range_table_validation(void)
{
    cn_tables_t t = rg_tbl;
    t.range = (cn_did_range_t){ 0x2000u, 128u, 0u };
    CN_ASSERT(cn_tables_valid(&t));                                           /* 128 is the limit ... */
    t.range.count = 129;
    CN_ASSERT(!cn_tables_valid(&t));                                          /* ... 129 is refused */
    t.range.count = 255;
    CN_ASSERT(!cn_tables_valid(&t));
    t.range = (cn_did_range_t){ 0xFFF0u, 32u, 0u };
    CN_ASSERT(!cn_tables_valid(&t));                                          /* wraps past 0xFFFF */
    t.range = (cn_did_range_t){ 0xFFF0u, 15u, 0u };
    CN_ASSERT(cn_tables_valid(&t));                                           /* ends at 0xFFFE: fine */
    t.range = (cn_did_range_t){ 0xFFF0u, 16u, 0u };
    CN_ASSERT(!cn_tables_valid(&t));                                          /* would include 0xFFFF */
    t.range = (cn_did_range_t){ 0xFF80u, 128u, 0u };
    CN_ASSERT(!cn_tables_valid(&t));
    t.range = (cn_did_range_t){ 0xFF7Fu, 128u, 0u };
    CN_ASSERT(cn_tables_valid(&t));
    t.range = (cn_did_range_t){ 0x0000u, 5u, 0u };
    CN_ASSERT(!cn_tables_valid(&t));                                          /* DID 0 is never part of it */
    t.range = (cn_did_range_t){ 0x1E40u, 108u, 5u };
    CN_ASSERT(!cn_tables_valid(&t));                                          /* ECU index 5 does not exist (5 ECUs: 0..4) */
    t.range = (cn_did_range_t){ 0x1E40u, 108u, 4u };
    CN_ASSERT(cn_tables_valid(&t));
    /* overlap with an exact row: the first, the last and a middle DID of the range, and a row right next to it is fine */
    static const cn_did_t first_in[1] = { { 0x1E40, 0, false, 1000 } };
    static const cn_did_t last_in[1] = { { 0x1EAB, 1, false, 1000 } };
    static const cn_did_t mid_in[2] = { { 0xE002, 1, false, 1000 }, { 0x1E61, 0, false, 1000 } };
    static const cn_did_t next_to[2] = { { 0x1E3F, 0, false, 1000 }, { 0x1EAC, 0, false, 1000 } };
    t = rg_tbl;
    t.dids = first_in; t.n_dids = 1;
    CN_ASSERT(!cn_tables_valid(&t));
    t.dids = last_in;
    CN_ASSERT(!cn_tables_valid(&t));
    t.dids = mid_in; t.n_dids = 2;
    CN_ASSERT(!cn_tables_valid(&t));
    t.dids = next_to;
    CN_ASSERT(cn_tables_valid(&t));
    /* count 0 means no range: nothing else about the range is looked at */
    t = rg_tbl;
    t.range = (cn_did_range_t){ 0u, 0u, 99u };
    CN_ASSERT(cn_tables_valid(&t));
    CN_ASSERT(!cn_tables_in_range(&t, 0, 0x1E40));
    CN_ASSERT(!cn_tables_in_range(NULL, 0, 0x1E40));
    /* the helper itself: ECU and DID must both match */
    CN_ASSERT(cn_tables_in_range(&rg_tbl, 0, 0x1E40));
    CN_ASSERT(cn_tables_in_range(&rg_tbl, 0, 0x1EAB));
    CN_ASSERT(!cn_tables_in_range(&rg_tbl, 0, 0x1EAC));
    CN_ASSERT(!cn_tables_in_range(&rg_tbl, 0, 0x1E3F));
    CN_ASSERT(!cn_tables_in_range(&rg_tbl, 1, 0x1E50));
}

/* the whole gate: a range read passes the request check and the frame check, a DID next to the range is a HARD reject */
static void gate_range_through_the_full_gate(void)
{
    ge_t e;
    ge_init(&e, &rg_tbl, true);
    static const uint8_t in_lo[3] = { 0x22, 0x1E, 0x40 }, in_hi[3] = { 0x22, 0x1E, 0xAB }, out_lo[3] = { 0x22, 0x1E, 0x3F },
                         out_hi[3] = { 0x22, 0x1E, 0xAC };
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, in_lo, 3, e.now), CN_GATE_OK);
    cn_can_frame_t f = sf(0x5A1, in_lo, 3);
    CN_ASSERT_EQ(cn_can_tx_gate_submit(&e.g, &f), CN_GATE_OK);                /* the frame matches the authorised request */
    cn_gate_request_done(&e.g);
    e.now += 200;
    ge_init(&e, &rg_tbl, true);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, in_hi, 3, e.now), CN_GATE_OK);
    cn_gate_request_done(&e.g);
    e.now += 200;
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, out_hi, 3, e.now), CN_GATE_DENY_DID);          /* 1EAC */
    CN_ASSERT_EQ(e.hard, 1);                                                  /* a hard reject (counted, the FSM would latch FAULT) */
    e.now += 200;
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, out_lo, 3, e.now), CN_GATE_DENY_DID);          /* 1E3F */
    CN_ASSERT_EQ(e.hard, 2);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 1, in_lo, 3, e.now + 200), CN_GATE_DENY_DID);     /* the range on another ECU */
    CN_ASSERT_EQ(e.hard, 3);
    /* the same payloads on a table without a range: all refused */
    ge_init(&e, &rg_none, true);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, in_lo, 3, e.now), CN_GATE_DENY_DID);
    CN_ASSERT_EQ(cn_gate_request(&e.g, 0, in_hi, 3, e.now + 100), CN_GATE_DENY_DID);
}

const cn_test_case_t cn_suite_gate[] = {
    { "inv06_whitelist_all_sids_and_subfunctions", gate_whitelist_all_sids },
    { "inv06_whitelist_all_dids", gate_whitelist_all_dids },
    { "inv06_forbidden_services_denied_by_name", gate_forbidden_services_denied_by_name },
    { "gate_dtc_read_exact_match_only", gate_dtc_read_exact_match_only },
    { "gate_did_rules", gate_did_rules },
    { "gate_session_control_limits", gate_session_control_limits },
    { "gate_tester_present_rules", gate_tester_present_rules },
    { "gate_denies_when_not_ready", gate_denies_when_not_ready },
    { "gate_rate_limits", gate_rate_limits },
    { "inv06_single_frame_must_match_authorisation", gate_single_frame_must_match_authorisation },
    { "gate_multi_frame_request_and_response_end_to_end", gate_multi_frame_request_and_response_end_to_end },
    { "gate_multi_frame_tampering_denied", gate_multi_frame_tampering_denied },
    { "gate_flow_control_needs_credit", gate_flow_control_needs_credit },
    { "gate_drain_and_close_behaviour", gate_drain_and_close_behaviour },
    { "gate_hal_failure_is_soft", gate_hal_failure_is_soft },
    { "gate_reason_classification", gate_reason_classification },
    { "gate_tables_validation", gate_tables_validation },
    { "gate_range_edges_1e3f_1e40_1eab_1eac", gate_range_edges_1e3f_1e40_1eab_1eac },
    { "gate_range_exhaustive_every_did_on_every_ecu", gate_range_exhaustive_every_did_on_every_ecu },
    { "gate_range_multi_did_requests", gate_range_multi_did_requests },
    { "gate_range_service_22_only", gate_range_service_22_only },
    { "gate_range_table_validation", gate_range_table_validation },
    { "gate_range_through_the_full_gate", gate_range_through_the_full_gate },
};
const size_t cn_suite_gate_n = sizeof cn_suite_gate / sizeof cn_suite_gate[0];
