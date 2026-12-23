/* SPDX-License-Identifier: Apache-2.0
 * Firmware mock (spec 5.3): replaces ONLY the TWAI HAL and the 12 V ADC. The state machine, TX
 * gate, whitelist and ISO-TP run unchanged against a mock ECU that itself speaks ISO-TP.
 * Also: scenario CSV parser (spec 5.1) and the frame generator driven by a scenario or by direct
 * control from tests. All ids and DIDs here are MOCK placeholders, NOT real vehicle values. */
#ifndef CN_MOCK_CAN_H
#define CN_MOCK_CAN_H

#include "cn_adapter_fsm.h"
#include "cn_isotp.h"

/* ---------- scenario format ---------- */
#define CN_SCN_PROTO_MAJOR 1u
#define CN_SCN_PROTO_MINOR 0u
#define CN_SCN_MAX_ROWS 128u
#define CN_SCN_MAX_SIG 8u
#define CN_SCN_SIG_NAME_LEN 20u
#define CN_SCN_MAX_LINE 256u
#define CN_SCN_MAX_BUS_FPS 2000u
#define CN_SCN_MAX_V12_MV 20000u

typedef enum { CN_UDS_MODE_OK = 0, CN_UDS_MODE_TIMEOUT, CN_UDS_MODE_NRC22, CN_UDS_MODE_NRC31 } cn_uds_mode_t;

typedef struct {
    uint32_t t_ms;
    bool ramp;                      /* interpolate bus_fps and v12 linearly to the next row */
    uint16_t bus_fps;
    uint16_t v12_mv;
    uint8_t bus_err;
    uint8_t uds;                    /* cn_uds_mode_t */
    bool ble_up;
    int8_t expect_state;            /* cn_state_t, -1 = not given */
    int32_t sig[CN_SCN_MAX_SIG];    /* physical value x 1000 (no floats) */
} cn_scn_row_t;

typedef struct {
    uint8_t proto_major, proto_minor;
    uint16_t n_rows;
    uint8_t n_sig;
    char sig_name[CN_SCN_MAX_SIG][CN_SCN_SIG_NAME_LEN];
    cn_scn_row_t rows[CN_SCN_MAX_ROWS];
} cn_scenario_t;

typedef enum {
    CN_SCN_OK = 0,
    CN_SCN_ERR_ARG,
    CN_SCN_ERR_HEADER,        /* missing "# carnav-scenario proto=MAJOR.MINOR" first line */
    CN_SCN_ERR_VERSION,       /* newer major than this build */
    CN_SCN_ERR_COLUMNS,       /* missing required / duplicate / too many columns */
    CN_SCN_ERR_FIELD,         /* bad value, wrong field count */
    CN_SCN_ERR_ORDER,         /* t_s not strictly increasing */
    CN_SCN_ERR_TOO_MANY_ROWS,
    CN_SCN_ERR_LINE_TOO_LONG,
    CN_SCN_ERR_EMPTY          /* no data rows */
} cn_scn_err_t;

typedef struct {
    cn_scn_err_t err;
    uint32_t line;            /* 1-based line of the error, 0 if not applicable */
} cn_scn_result_t;

cn_scn_result_t cn_scn_parse(const char *text, size_t len, cn_scenario_t *out);
const char *cn_scn_state_name(int state);

/* ---------- mock tables (MOCK placeholders) ---------- */
extern const cn_tables_t cn_mock_tables;
#define CN_MOCK_ECU0_REQ 0x5A1u
#define CN_MOCK_ECU0_RESP 0x5A9u
#define CN_MOCK_DID0 0xE001u
#define CN_MOCK_DID1 0xE002u
#define CN_MOCK_DID2 0xE003u
#define CN_MOCK_DID3 0xE004u
#define CN_MOCK_DID4 0xE005u
#define CN_MOCK_FOREIGN_BASE 0x200u

/* ---------- mock bus + ECU + HAL ---------- */
#define CN_MOCK_QSIZE 64u

typedef struct cn_mock {
    uint32_t (*clock)(void *ctx);
    void *clock_ctx;
    const cn_tables_t *tbl;

    /* scenario player (optional) */
    const cn_scenario_t *scn;
    uint32_t scn_start_ms;
    uint8_t scn_speed;

    /* current bus conditions: set by the scenario or directly by tests */
    uint16_t fps;                   /* foreign frames per second */
    uint16_t resp_noise_fps;        /* frames with an ECU response id and no ISO-TP meaning (INV-5) */
    uint16_t v12_mv;
    uint8_t bus_err;
    uint8_t uds;
    bool ble_up;

    /* one-shot error injection, consumed by can_status */
    bool inj_rx_error, inj_error_passive, inj_bus_off;
    uint8_t inj_tec;
    bool fail_set_mode;
    bool fail_tx;
    bool fail_hard_reset;           /* can_hard_reset returns an error */
    bool adc_stuck;                 /* ADC returns the same value forever (no jitter) */
    bool adc_force_on;              /* ADC returns adc_force instead of v12_mv (0xFFFF = rail) */
    uint16_t adc_force;
    uint8_t adc_jitter_mv;          /* alternating +0 / +jitter on every read (default 1): a real ADC is never constant */

    /* generator */
    uint32_t last_gen_ms;
    bool gen_started;
    uint32_t acc, acc_noise;
    uint32_t foreign_seq;

    /* mock ECU (ISO-TP server, ecu 0 of the table) */
    cn_isotp_t ecu;
    uint8_t ecu_did_len;            /* data bytes per DID in a positive answer (default 2) */
    cn_can_frame_t q[CN_MOCK_QSIZE];
    uint8_t q_head, q_tail, q_n;
    uint32_t q_dropped;
    uint32_t ecu_requests_seen;

    /* HAL records */
    cn_can_mode_t mode;
    uint32_t mode_sets;
    uint32_t tx_count, tx_not_single_shot;
    uint32_t sleep_calls;
    uint32_t reset_calls, hard_reset_calls;
    uint32_t owner_calls, crit_depth, crit_enters;
    void (*crit_hook)(void *ctx);            // called at the start of critical_enter (simulates pre-emption)
    void *crit_hook_ctx;
    void (*owner_hook)(void *ctx);           // called by assert_owner
    void *owner_hook_ctx;
    bool adc_toggle;
    bool last_sleep_timer_wake;
    uint32_t summary_calls;                  /* MED-C: wake_summary hook records (once per awake period) */
    cn_wake_summary_t last_summary;
    uint32_t ev_count[CN_EV_COUNT];
    uint32_t ev_last_arg[CN_EV_COUNT];
    void (*tx_hook)(void *ctx, const cn_can_frame_t *f);
    void *tx_hook_ctx;
    void (*mode_hook)(void *ctx, cn_can_mode_t requested);   /* called before a mode change is applied */
    void *mode_hook_ctx;
} cn_mock_t;

void cn_mock_init(cn_mock_t *m, uint32_t (*clock)(void *), void *clock_ctx, const cn_tables_t *tbl);
void cn_mock_hal(cn_mock_t *m, cn_hal_t *hal);
void cn_mock_play(cn_mock_t *m, const cn_scenario_t *scn, uint8_t speed);   /* start a scenario at "now" */
int cn_mock_expect_state(const cn_mock_t *m);                              /* -1 = none */
void cn_mock_set_bus(cn_mock_t *m, uint16_t fps, uint16_t v12_mv);
void cn_mock_set_ecu_did_len(cn_mock_t *m, uint8_t n);

#endif
