/* SPDX-License-Identifier: Apache-2.0 - scenario parser and generator */
#include <string.h>

#include "cn_mock_can.h"
#include "cn_test.h"

static cn_scenario_t g_scn;      /* ~8 KB: keep off the stack */

static cn_scn_result_t parse(const char *s)
{
    return cn_scn_parse(s, strlen(s), &g_scn);
}

#define HDR "# carnav-scenario proto=1.0\n"

static const char k_wake_up[] =
    HDR
    "t_s,mode,bus_fps,v12_mV,uds,SPEED,SOC_DISPLAY,expect_state\n"
    "0,step,0,12450,ok,0,64.0,LISTEN_ONLY_ASLEEP\n"
    "10,step,400,14200,ok,0,64.0,CAR_AWAKE_PASSIVE\n"
    "41,step,400,14200,ok,0,64.0,ACTIVE_POLLING\n"
    "60,ramp,400,14200,ok,50,63.9,ACTIVE_POLLING\n";

static void scn_parses_spec_example(void)
{
    cn_scn_result_t r = parse(k_wake_up);
    CN_ASSERT_EQ(r.err, CN_SCN_OK);
    CN_ASSERT_EQ(g_scn.proto_major, 1);
    CN_ASSERT_EQ(g_scn.proto_minor, 0);
    CN_ASSERT_EQ(g_scn.n_rows, 4);
    CN_ASSERT_EQ(g_scn.n_sig, 2);
    CN_ASSERT(strcmp(g_scn.sig_name[0], "SPEED") == 0);
    CN_ASSERT(strcmp(g_scn.sig_name[1], "SOC_DISPLAY") == 0);
    CN_ASSERT_EQ(g_scn.rows[1].t_ms, 10000);
    CN_ASSERT_EQ(g_scn.rows[1].bus_fps, 400);
    CN_ASSERT_EQ(g_scn.rows[1].v12_mv, 14200);
    CN_ASSERT_EQ(g_scn.rows[0].sig[1], 64000);             /* 64.0 x 1000 */
    CN_ASSERT_EQ(g_scn.rows[3].sig[1], 63900);
    CN_ASSERT_EQ(g_scn.rows[3].sig[0], 50000);
    CN_ASSERT(g_scn.rows[3].ramp);
    CN_ASSERT(!g_scn.rows[0].ramp);
    CN_ASSERT_EQ(g_scn.rows[0].expect_state, CN_ST_LISTEN_ONLY_ASLEEP);
    CN_ASSERT_EQ(g_scn.rows[2].expect_state, CN_ST_ACTIVE_POLLING);
    CN_ASSERT_EQ(g_scn.rows[2].uds, CN_UDS_MODE_OK);
    CN_ASSERT(g_scn.rows[2].ble_up);
}

static void scn_optional_columns_and_defaults(void)
{
    cn_scn_result_t r = parse(HDR "bus_fps,t_s,v12_mV\n100,0,12000\n200,1.5,13000\n");
    CN_ASSERT_EQ(r.err, CN_SCN_OK);
    CN_ASSERT_EQ(g_scn.n_sig, 0);
    CN_ASSERT_EQ(g_scn.rows[1].t_ms, 1500);
    CN_ASSERT_EQ(g_scn.rows[0].expect_state, -1);
    CN_ASSERT(g_scn.rows[0].ble_up);
    CN_ASSERT_EQ(g_scn.rows[0].bus_err, 0);
    CN_ASSERT(!g_scn.rows[0].ramp);
}

static void scn_all_enum_values(void)
{
    cn_scn_result_t r = parse(HDR "t_s,bus_fps,v12_mV,bus_err,uds,ble,mode\n"
                                  "0,0,12000,0,ok,up,step\n1,0,12000,1,timeout,drop,ramp\n"
                                  "2,0,12000,0,nrc22,up,step\n3,0,12000,0,nrc31,up,step\n");
    CN_ASSERT_EQ(r.err, CN_SCN_OK);
    CN_ASSERT_EQ(g_scn.rows[1].bus_err, 1);
    CN_ASSERT_EQ(g_scn.rows[1].uds, CN_UDS_MODE_TIMEOUT);
    CN_ASSERT(!g_scn.rows[1].ble_up);
    CN_ASSERT_EQ(g_scn.rows[2].uds, CN_UDS_MODE_NRC22);
    CN_ASSERT_EQ(g_scn.rows[3].uds, CN_UDS_MODE_NRC31);
}

static void scn_comments_blank_lines_crlf(void)
{
    cn_scn_result_t r = parse("\n# carnav-scenario proto=1.3\r\n\r\n# a comment\r\nt_s,bus_fps,v12_mV\r\n"
                              "# another\r\n0,10,12000\r\n\r\n5,20,12100\r\n");
    CN_ASSERT_EQ(r.err, CN_SCN_OK);
    CN_ASSERT_EQ(g_scn.proto_minor, 3);                    /* newer minor is fine */
    CN_ASSERT_EQ(g_scn.n_rows, 2);
}

static void scn_signal_cells_hold_and_negative(void)
{
    cn_scn_result_t r = parse(HDR "t_s,bus_fps,v12_mV,TEMP\n0,1,12000,-5.25\n1,1,12000,\n2,1,12000,0.5\n");
    CN_ASSERT_EQ(r.err, CN_SCN_OK);
    CN_ASSERT_EQ(g_scn.rows[0].sig[0], -5250);
    CN_ASSERT_EQ(g_scn.rows[1].sig[0], -5250);             /* empty cell holds */
    CN_ASSERT_EQ(g_scn.rows[2].sig[0], 500);
}

static void scn_rejects_bad_input(void)
{
    CN_ASSERT_EQ(parse("").err, CN_SCN_ERR_HEADER);
    CN_ASSERT_EQ(parse("t_s,bus_fps,v12_mV\n0,1,2\n").err, CN_SCN_ERR_HEADER);
    CN_ASSERT_EQ(parse("# carnav-scenario proto=x.y\nt_s,bus_fps,v12_mV\n").err, CN_SCN_ERR_HEADER);
    CN_ASSERT_EQ(parse("# carnav-scenario proto=1\nt_s,bus_fps,v12_mV\n").err, CN_SCN_ERR_HEADER);
    CN_ASSERT_EQ(parse("# carnav-scenario proto=2.0\nt_s,bus_fps,v12_mV\n0,1,2\n").err, CN_SCN_ERR_VERSION);
    CN_ASSERT_EQ(parse("# carnav-scenario proto=99.0\n").err, CN_SCN_ERR_VERSION);
    CN_ASSERT_EQ(parse(HDR).err, CN_SCN_ERR_COLUMNS);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n").err, CN_SCN_ERR_EMPTY);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps\n0,1\n").err, CN_SCN_ERR_COLUMNS);          /* v12 missing */
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,t_s\n").err, CN_SCN_ERR_COLUMNS);    /* duplicate */
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,X,X\n").err, CN_SCN_ERR_COLUMNS);    /* duplicate signal */
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,bad name\n").err, CN_SCN_ERR_COLUMNS);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,A,B,C,D,E,F,G,H,I\n").err, CN_SCN_ERR_COLUMNS);
}

static void scn_rejects_bad_rows(void)
{
    cn_scn_result_t r = parse(HDR "t_s,bus_fps,v12_mV\n0,1,2\n0,1,2\n");
    CN_ASSERT_EQ(r.err, CN_SCN_ERR_ORDER);
    CN_ASSERT_EQ(r.line, 4);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n5,1,2\n3,1,2\n").err, CN_SCN_ERR_ORDER);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n-1,1,2\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n0,1\n").err, CN_SCN_ERR_FIELD);     /* too few */
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n0,1,2,3\n").err, CN_SCN_ERR_FIELD); /* too many */
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n0,1,2,\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n0,2001,2\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n0,1,20001\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n0,1.5,2\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n0,,2\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\nabc,1,2\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV\n1.2345,1,2\n").err, CN_SCN_ERR_FIELD);   /* > 3 decimals */
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,mode\n0,1,2,jump\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,uds\n0,1,2,maybe\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,ble\n0,1,2,sideways\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,bus_err\n0,1,2,2\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,expect_state\n0,1,2,TURBO\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,S\n0,1,2,1e5\n").err, CN_SCN_ERR_FIELD);
    CN_ASSERT_EQ(parse(HDR "t_s,bus_fps,v12_mV,S\n0,1,2,9999999999\n").err, CN_SCN_ERR_FIELD);
}

static void scn_row_limit_and_line_length(void)
{
    static char buf[CN_SCN_MAX_ROWS * 16u + 200u];
    size_t n = 0;
    const char *h = HDR "t_s,bus_fps,v12_mV\n";
    memcpy(buf, h, strlen(h));
    n = strlen(h);
    for (unsigned i = 0; i < CN_SCN_MAX_ROWS + 1u; i++) {
        char row[16];
        size_t k = 0;
        unsigned v = i;
        char dig[6];
        int nd = 0;
        do { dig[nd++] = (char)('0' + v % 10u); v /= 10u; } while (v != 0u);
        while (nd > 0) { row[k++] = dig[--nd]; }
        memcpy(&row[k], ",1,2\n", 5);
        k += 5;
        memcpy(&buf[n], row, k);
        n += k;
        if (i == CN_SCN_MAX_ROWS - 1u) {
            CN_ASSERT_EQ(cn_scn_parse(buf, n, &g_scn).err, CN_SCN_OK);          /* exactly full */
            CN_ASSERT_EQ(g_scn.n_rows, CN_SCN_MAX_ROWS);
        }
    }
    cn_scn_result_t r = cn_scn_parse(buf, n, &g_scn);
    CN_ASSERT_EQ(r.err, CN_SCN_ERR_TOO_MANY_ROWS);

    static char longline[CN_SCN_MAX_LINE + 100];
    const char *p = HDR "t_s,bus_fps,v12_mV,";
    size_t pl = strlen(p);
    memcpy(longline, p, pl);
    memset(&longline[pl], 'A', CN_SCN_MAX_LINE + 10u);
    longline[pl + CN_SCN_MAX_LINE + 10u] = '\n';
    r = cn_scn_parse(longline, pl + CN_SCN_MAX_LINE + 11u, &g_scn);
    CN_ASSERT_EQ(r.err, CN_SCN_ERR_LINE_TOO_LONG);
    CN_ASSERT_EQ(r.line, 2);
    CN_ASSERT_EQ(cn_scn_parse(NULL, 0, &g_scn).err, CN_SCN_ERR_ARG);
    CN_ASSERT_EQ(cn_scn_parse("x", 1, NULL).err, CN_SCN_ERR_ARG);
}

static void scn_not_nul_terminated_text(void)
{
    char buf[400];
    size_t l = strlen(k_wake_up);
    memset(buf, 'Z', sizeof buf);
    memcpy(buf, k_wake_up, l);                            /* text continues with garbage after len */
    CN_ASSERT_EQ(cn_scn_parse(buf, l, &g_scn).err, CN_SCN_OK);
    CN_ASSERT_EQ(g_scn.n_rows, 4);
}

typedef struct { uint32_t now; } clk_t;
static uint32_t gclk(void *c) { return ((clk_t *)c)->now; }

static void mock_generator_follows_scenario(void)
{
    CN_ASSERT_EQ(parse(HDR "t_s,mode,bus_fps,v12_mV,uds,ble,expect_state\n"
                           "0,step,100,12000,ok,up,BOOT\n"
                           "10,ramp,100,12000,timeout,drop,ACTIVE_POLLING\n"
                           "20,step,300,14000,nrc22,up,FAULT\n").err, CN_SCN_OK);
    clk_t c = { 1000 };
    cn_mock_t m;
    cn_mock_init(&m, gclk, &c, &cn_mock_tables);
    m.adc_jitter_mv = 0;                                          /* exact ADC values asserted below */
    cn_hal_t hal;
    cn_mock_hal(&m, &hal);
    cn_mock_play(&m, &g_scn, 1);
    CN_ASSERT_EQ(hal.adc_v12_mv(hal.ctx), 12000);
    CN_ASSERT_EQ(cn_mock_expect_state(&m), CN_ST_BOOT);
    /* count frames in 5 s at 100 fps */
    uint32_t n = 0;
    cn_can_frame_t f;
    for (int i = 0; i < 50; i++) {
        c.now += 100;
        while (hal.can_rx(hal.ctx, &f) != 0) {
            n++;
            CN_ASSERT(f.id >= CN_MOCK_FOREIGN_BASE && f.id < CN_MOCK_FOREIGN_BASE + 16u);
            CN_ASSERT(!cn_tables_is_own_id(&cn_mock_tables, f.id, f.ext));
        }
    }
    CN_ASSERT(n >= 499u && n <= 501u);
    /* ramp: halfway (t = 15 s) the voltage is the average of the row and the next row */
    c.now = 1000 + 15000;
    CN_ASSERT_EQ(hal.adc_v12_mv(hal.ctx), 13000);
    CN_ASSERT_EQ(m.fps, 200);
    CN_ASSERT_EQ(m.uds, CN_UDS_MODE_TIMEOUT);
    CN_ASSERT(!m.ble_up);
    CN_ASSERT_EQ(cn_mock_expect_state(&m), CN_ST_ACTIVE_POLLING);
    c.now = 1000 + 25000;
    CN_ASSERT_EQ(hal.adc_v12_mv(hal.ctx), 14000);
    CN_ASSERT_EQ(cn_mock_expect_state(&m), CN_ST_FAULT);
    /* x4 speed */
    cn_mock_play(&m, &g_scn, 4);
    c.now += 5000;                                         /* 5 s real = 20 s scenario */
    CN_ASSERT_EQ(hal.adc_v12_mv(hal.ctx), 14000);
}

static void mock_ecu_answers_and_modes(void)
{
    clk_t c = { 1000 };
    cn_mock_t m;
    cn_mock_init(&m, gclk, &c, &cn_mock_tables);
    cn_hal_t hal;
    cn_mock_hal(&m, &hal);
    cn_can_frame_t rq;
    memset(&rq, 0xAA, sizeof rq);
    rq.id = CN_MOCK_ECU0_REQ; rq.len = 8; rq.ext = false;
    rq.data[0] = 3; rq.data[1] = 0x22; rq.data[2] = 0xE0; rq.data[3] = 0x01;
    cn_can_frame_t f;
    CN_ASSERT_EQ(hal.can_tx(hal.ctx, &rq, true), 0);
    CN_ASSERT_EQ(hal.can_rx(hal.ctx, &f), 1);
    CN_ASSERT_EQ(f.id, CN_MOCK_ECU0_RESP);
    CN_ASSERT_EQ(f.data[1], 0x62);
    m.uds = CN_UDS_MODE_NRC22;
    CN_ASSERT_EQ(hal.can_tx(hal.ctx, &rq, true), 0);
    CN_ASSERT_EQ(hal.can_rx(hal.ctx, &f), 1);
    CN_ASSERT_EQ(f.data[1], 0x7F);
    CN_ASSERT_EQ(f.data[3], 0x22);
    m.uds = CN_UDS_MODE_NRC31;
    CN_ASSERT_EQ(hal.can_tx(hal.ctx, &rq, true), 0);
    CN_ASSERT_EQ(hal.can_rx(hal.ctx, &f), 1);
    CN_ASSERT_EQ(f.data[3], 0x31);
    m.uds = CN_UDS_MODE_TIMEOUT;
    CN_ASSERT_EQ(hal.can_tx(hal.ctx, &rq, true), 0);
    CN_ASSERT_EQ(hal.can_rx(hal.ctx, &f), 0);              /* silence */
    CN_ASSERT_EQ(m.tx_count, 4);
}

const cn_test_case_t cn_suite_scn[] = {
    { "scn_parses_spec_example", scn_parses_spec_example },
    { "scn_optional_columns_and_defaults", scn_optional_columns_and_defaults },
    { "scn_all_enum_values", scn_all_enum_values },
    { "scn_comments_blank_lines_crlf", scn_comments_blank_lines_crlf },
    { "scn_signal_cells_hold_and_negative", scn_signal_cells_hold_and_negative },
    { "scn_rejects_bad_input", scn_rejects_bad_input },
    { "scn_rejects_bad_rows", scn_rejects_bad_rows },
    { "scn_row_limit_and_line_length", scn_row_limit_and_line_length },
    { "scn_not_nul_terminated_text", scn_not_nul_terminated_text },
    { "mock_generator_follows_scenario", mock_generator_follows_scenario },
    { "mock_ecu_answers_and_modes", mock_ecu_answers_and_modes },
};
const size_t cn_suite_scn_n = sizeof cn_suite_scn / sizeof cn_suite_scn[0];
