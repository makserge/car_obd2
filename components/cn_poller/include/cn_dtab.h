/* SPDX-License-Identifier: Apache-2.0
 * DID table format of the UDS poller: signal id -> ECU, DID (service 0x22), response decode rule.
 * Pure C11, no ESP-IDF. Static C tables are the production form; a compact CSV loader exists for host
 * tests and tooling (it fills caller-provided storage, no heap).
 *
 * PROVENANCE: every ECU id and DID carries a provenance. Zero (the default of a forgotten field) is
 * CN_PROV_TBM = "to be measured": such a table is NEVER pollable. CN_PROV_MOCK rows are test values and
 * are refused unless the caller explicitly allows mock data (mock firmware only). Only CN_PROV_VERIFIED
 * rows may talk to a real car. No real vehicle id appears in this repository (M7 supplies them).
 *
 * Decode rule (per signal): take `len` bytes at `offset` of the DID data (the bytes after the 2-byte DID
 * echo), little or big endian, signed or unsigned, compare with the NA marker, then
 *     codec_raw = round_half_away(ecu_raw * mul / div) + add
 * where codec_raw is in the units of the cn_codec catalogue (physical * raw_per_unit). */
#ifndef CN_DTAB_H
#define CN_DTAB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cn_codec.h"
#include "cn_tables.h"

#define CN_DTAB_MAX_SIGS 48u
#define CN_DTAB_MAX_LOAD_MRPS 8000u      /* requests per second x 1000 a profile may ask for (gate: 10/s) */
#define CN_DTAB_MIN_INTERVAL_MS 100u

typedef enum { CN_PL_DASH = 0, CN_PL_DRIVE = 1, CN_PL_CHG = 2 } cn_pl_profile_t;   /* DASHBOARD("IDLE"), DRIVING, CHARGING */
#define CN_PL_NPROF 3u

typedef enum { CN_PROV_TBM = 0, CN_PROV_MOCK = 1, CN_PROV_VERIFIED = 2 } cn_prov_t;

#define CN_DRF_SIGNED 0x01u
#define CN_DRF_BE     0x02u
#define CN_DRF_HAS_NA 0x04u

typedef struct {
    uint8_t offset;       /* byte offset inside the DID data */
    uint8_t len;          /* 1..4 */
    uint8_t flags;        /* CN_DRF_* */
    uint32_t na_raw;      /* ECU raw bit pattern (len bytes) meaning "not available" */
    int32_t mul, div, add; /* div >= 1 */
} cn_dtab_rule_t;

typedef struct {
    uint8_t sig_id;       /* cn_codec catalogue id */
    uint8_t did_idx;      /* index into dids[] */
    cn_dtab_rule_t rule;
    bool has_range;       /* plausibility range tighter than the catalogue (codec raw units) */
    int64_t min_raw, max_raw;
    uint32_t state_map;   /* DRIVE_STATE / CHARGE_STATE only (M-4): bit v set = the decoded value v (0..31) is a defined state;
                           * any other value is "unknown" (INVALID, 0xFF to the FSM). Validation requires a complete map for
                           * both state signals: DRIVE needs 0 (off) and 2 (ready), CHARGE needs 2 (AC), 3 (DC) and at least
                           * one not-charging value. Ignored for every other signal. */
} cn_dtab_sig_t;

#define CN_STATE_VALID(map, v) ((v) >= 0 && (v) <= 31 && ((((uint32_t)(map)) >> (unsigned)(v)) & 1u) != 0u)

#define CN_DIDF_EXT_SESSION 0x01u   /* needs session 0x03: NOT supported by this poller yet (validation error) */
#define CN_DIDF_CELLPAGE    0x02u   /* carries cells; read only by the cell block job, never periodically */
#define CN_DIDF_NO_BATCH    0x04u   /* always read alone */

typedef struct {
    uint16_t did;
    uint8_t ecu;                    /* index into ecus[] */
    uint8_t rsp_len;                /* data bytes after the DID echo in a positive answer (exact) */
    uint8_t flags;                  /* CN_DIDF_* */
    uint8_t prov;                   /* cn_prov_t */
    uint8_t cell_first;             /* CELLPAGE: index of the first cell in this DID */
    uint32_t interval_ms[CN_PL_NPROF]; /* DASH, DRIVE, CHG; 0 = not polled in that profile */
} cn_dtab_did_t;

typedef struct {
    uint8_t count;                  /* 0 = no cell block; 1..CN_CELL_MAX (112) */
    cn_dtab_rule_t rule;            /* decode of ONE cell; cell k of a page is at rule.offset + k * rule.len */
} cn_dtab_cells_t;

/* 2026-12-08: the cell voltages as ONE constant DID range instead of CELLPAGE rows: cell k (0 based) is the DID did_first + k, one cell per DID
 * (rsp_len = cells.rule.offset + cells.rule.len data bytes), on ECU `ecu`. The poller reads it one cell per request (cn_poller_cells_start);
 * cn_dtab_make_core copies it into the safety-core table, whose gate then allows service 0x22 for exactly these DIDs on exactly this ECU.
 * It exists only as a compiled constant: the CSV loader has no keyword for it. count 0 = none. cells.count must equal count. */
typedef struct {
    uint16_t did_first;
    uint8_t count;                  /* 0 = no range; 1..CN_CELL_MAX */
    uint8_t ecu;                    /* index into ecus[] */
    uint8_t rsp_len;                /* data bytes after the DID echo of ONE cell */
    uint8_t prov;                   /* cn_prov_t, checked like a row (TBM / MOCK refused) */
} cn_dtab_cellrange_t;

typedef struct {
    const cn_ecu_t *ecus;
    uint8_t n_ecus;
    uint8_t ecu_prov[CN_MAX_ECUS];
    const cn_dtab_did_t *dids;
    uint8_t n_dids;
    const cn_dtab_sig_t *sigs;
    uint8_t n_sigs;
    cn_dtab_cells_t cells;
    /* FIXED-PROFILE MODE (default false): the car offers no measured DRIVE_STATE / CHARGE_STATE DID. The table then must contain NEITHER
     * signal (cn_dtab_validate: CN_DTAB_ERR_STATE_DID otherwise), the poller binds no state DIDs and the safety core keeps its conservative
     * answers for an unknown car state: polling is capped by T_PARK_CAP (10 min, then a hold), a stop on a quiet bus and on low V12 stay
     * active, DRIVE_OFF / state-unknown stops never fire. The profile (dashboard / driving / charging) is the one the app selected. */
    bool no_state_dids;
    cn_dtab_cellrange_t cellrange;  /* 2026-12-08: see above; all zero = no range */
} cn_dtab_t;

typedef enum {
    CN_DTAB_OK = 0,
    CN_DTAB_ERR_ARG,
    CN_DTAB_ERR_LIMITS,       /* too many ecus / dids / sigs, or none */
    CN_DTAB_ERR_ECU,          /* bad ecu index, ids rejected by cn_tables_valid, or an ECU id of 0 */
    CN_DTAB_ERR_DID,          /* duplicate DID, DID 0x0000 / 0xFFFF, rsp_len 0 or too long for one ISO-TP answer */
    CN_DTAB_ERR_RULE,         /* len/offset/div/na out of bounds */
    CN_DTAB_ERR_SIG,          /* unknown catalogue id, bad did index, range outside the catalogue */
    CN_DTAB_ERR_SIG_DUP,      /* the same signal from two rows */
    CN_DTAB_ERR_TBM,          /* a TBM placeholder row: never pollable */
    CN_DTAB_ERR_MOCK,         /* a MOCK row while mock data is not allowed */
    CN_DTAB_ERR_INTERVAL,     /* interval below 100 ms */
    CN_DTAB_ERR_LOAD,         /* more requests per second than the gate allows (with margin) */
    CN_DTAB_ERR_STATE_DID,    /* DRIVE_STATE / CHARGE_STATE missing, not polled in every profile, or without a complete state map */
    CN_DTAB_ERR_CELLS,        /* cell pages inconsistent with the cell rule / count */
    CN_DTAB_ERR_EXT_SESSION,  /* extended session DIDs are not supported yet */
    CN_DTAB_ERR_CORE          /* the derived safety-core table is invalid */
} cn_dtab_err_t;

const char *cn_dtab_err_name(cn_dtab_err_t e);

/* Complete validation. allow_mock = false for any build that may talk to a real car. */
cn_dtab_err_t cn_dtab_validate(const cn_dtab_t *t, bool allow_mock);

/* Builds the safety-core table (cn_did_t array of CN_MAX_DIDS, same order as dids[]). The core's
 * interval_ms is the smallest non-zero interval of the row. Must be used for cn_fsm_boot so that the gate
 * whitelist, the FSM health arrays and the poller index the very same DIDs. 0 = ok. */
int cn_dtab_make_core(const cn_dtab_t *t, cn_did_t out[CN_MAX_DIDS], cn_tables_t *core);

int cn_dtab_find_did_by_signal(const cn_dtab_t *t, uint8_t sig_id);   /* row index or -1 */
uint32_t cn_dtab_load_mrps(const cn_dtab_t *t, uint8_t profile);       /* requests/s x 1000 */
uint32_t cn_dtab_max_interval(const cn_dtab_t *t, uint8_t did_idx);    /* largest non-zero interval */

/* ---------- response decoder ---------- */
typedef enum { CN_DEC_OK = 0, CN_DEC_NA, CN_DEC_SHORT, CN_DEC_BAD_RULE } cn_dec_t;
/* Pure function, no range judgement: only bounds, endianness, sign, NA marker and the linear map. */
cn_dec_t cn_dtab_decode(const cn_dtab_rule_t *r, const uint8_t *data, size_t n, int64_t *raw_out);

/* ---------- CSV loader (host tests, tooling) ----------
 * Text, '#' comments, blank lines ignored, first non-blank line "# carnav-dtab proto=1":
 *   ecu,<req_hex|TBM>,<resp_hex|TBM>,<std|ext>,<TBM|MOCK|VERIFIED>
 *   did,<did_hex|TBM>,<ecu_idx>,<rsp_len>,<dash_ms>,<drive_ms>,<chg_ms>,<-|ext|cell|nobatch joined by '+'>,<cell_first>,<prov>
 *   sig,<catalogue name|id>,<did_idx>,<offset>,<len>,<s|u>,<le|be>,<na_hex|->,<mul>,<div>,<add>,<min|->,<max|->[,<state map: values 0..31 joined by '+'>]
 *   cells,<count>,<offset>,<len>,<s|u>,<le|be>,<na_hex|->,<mul>,<div>,<add>
 * "TBM" in an id field stores 0 and forces provenance TBM: loadable (to document the catalogue), never pollable. */
typedef struct {
    cn_ecu_t ecus[CN_MAX_ECUS];
    cn_dtab_did_t dids[CN_MAX_DIDS];
    cn_dtab_sig_t sigs[CN_DTAB_MAX_SIGS];
    cn_dtab_t tab;
} cn_dtab_store_t;

typedef enum {
    CN_DLOAD_OK = 0,
    CN_DLOAD_ERR_ARG,
    CN_DLOAD_ERR_HEADER,
    CN_DLOAD_ERR_LINE_TOO_LONG,
    CN_DLOAD_ERR_KIND,
    CN_DLOAD_ERR_FIELD,
    CN_DLOAD_ERR_TOO_MANY,
    CN_DLOAD_ERR_REF
} cn_dload_err_t;
typedef struct { cn_dload_err_t err; uint32_t line; } cn_dload_result_t;
#define CN_DLOAD_MAX_LINE 200u
cn_dload_result_t cn_dtab_load_csv(const char *text, size_t len, cn_dtab_store_t *st);

#endif
