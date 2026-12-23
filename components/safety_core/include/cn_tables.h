/* SPDX-License-Identifier: Apache-2.0
 * Compile-time ECU / DID tables (injected). Real ids are TBM (M7); the mock table lives in mock_can. */
#ifndef CN_TABLES_H
#define CN_TABLES_H

#include "cn_hal.h"

#define CN_MAX_ECUS 8u
#define CN_MAX_DIDS 32u
#define CN_FUNCTIONAL_ID_11 0x7DFu        /* OBD-II all-ECU request: forbidden */
#define CN_FUNCTIONAL_ID_29 0x18DB33F1u   /* OBD-II 29-bit functional: forbidden */

typedef struct {
    uint32_t req_id;    /* physical request id (we transmit) */
    uint32_t resp_id;   /* response id (the ECU transmits) */
    bool ext;
} cn_ecu_t;

typedef struct {
    uint16_t did;
    uint8_t ecu;                 /* index into ecus[] */
    bool needs_ext_session;      /* default false for every DID */
    uint32_t interval_ms;
} cn_did_t;

/* ONE constant range of DIDs on ONE ECU (2026-12-08: the 108 cell voltages 0x1E40..0x1EAB of the BMS). count 0 = no range, the default of every
 * table that does not set it. It extends the whitelist of service 0x22 only (cn_uds_whitelist_check_ro): a read of a DID in
 * [did_first, did_first + count) addressed to `ecu`. It is a compile-time constant of the DID table (cn_dtab_make_core copies it); nothing
 * at run time, no BLE write, web page or CSV can set it. */
#define CN_RANGE_MAX_COUNT 128u
typedef struct {
    uint16_t did_first;
    uint8_t count;
    uint8_t ecu;                 /* index into ecus[] */
} cn_did_range_t;

typedef struct {
    const cn_ecu_t *ecus;
    uint8_t n_ecus;
    const cn_did_t *dids;
    uint8_t n_dids;
    cn_did_range_t range;        /* zero-initialised when a table does not name it: no range */
} cn_tables_t;

bool cn_id_is_functional(uint32_t id, bool ext);
bool cn_tables_valid(const cn_tables_t *t);
int cn_tables_find_ecu_by_req(const cn_tables_t *t, uint32_t id, bool ext);
int cn_tables_find_did(const cn_tables_t *t, uint16_t did);
/* true when `did` is inside the table's range AND the request is addressed to the range's ECU. Exact rows are NOT looked at here. */
bool cn_tables_in_range(const cn_tables_t *t, uint8_t ecu_idx, uint16_t did);
/* true if (id,ext) is a response id or a request id of the table: "ours", never a foreign frame */
bool cn_tables_is_own_id(const cn_tables_t *t, uint32_t id, bool ext);
bool cn_tables_ecu_allows_ext_session(const cn_tables_t *t, uint8_t ecu);

#endif
