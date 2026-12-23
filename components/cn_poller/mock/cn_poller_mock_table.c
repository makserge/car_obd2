/* SPDX-License-Identifier: Apache-2.0 - MOCK values only, see the header */
#include "cn_poller_mock_table.h"

#define U_LE(off, len, mul, div, add) { off, len, 0, 0, mul, div, add }
#define S_LE(off, len, mul, div, add) { off, len, CN_DRF_SIGNED, 0, mul, div, add }
#define U_LE_NA(off, len, na, mul, div, add) { off, len, CN_DRF_HAS_NA, na, mul, div, add }
#define S_LE_NA(off, len, na, mul, div, add) { off, len, CN_DRF_SIGNED | CN_DRF_HAS_NA, na, mul, div, add }
#define U_BE(off, len, mul, div, add) { off, len, CN_DRF_BE, 0, mul, div, add }

static const cn_ecu_t k_ecus[1] = { { 0x5A1u, 0x5A9u, false } };

#define DID(n, len, fl, dash, drive, chg, cf) \
    { (uint16_t)(CN_PM_DID_BASE + (n)), 0, (len), (fl), (uint8_t)CN_PROV_MOCK, (cf), { (dash), (drive), (chg) } }
#define CELLPAGE(k) \
    { (uint16_t)(CN_PM_CELL_DID_BASE + (k)), 0, 24, CN_DIDF_CELLPAGE, (uint8_t)CN_PROV_MOCK, (uint8_t)((k) * 12u), { 0, 0, 0 } }

static const cn_dtab_did_t k_dids[CN_PM_N_DIDS] = {
    DID(0, 2, 0, 1000, 1000, 1000, 0),      /* DRIVE_STATE */
    DID(1, 2, 0, 5000, 5000, 5000, 0),      /* CHARGE_STATE */
    DID(2, 4, 0, 1000, 1000, 5000, 0),      /* HV voltage + current */
    DID(3, 2, 0, 5000, 5000, 10000, 0),     /* SOC_DISPLAY */
    DID(4, 2, 0, 500, 500, 0, 0),           /* SPEED: not polled while charging */
    DID(5, 4, 0, 60000, 60000, 60000, 0),   /* ODOMETER (big endian) */
    DID(6, 4, 0, 10000, 10000, 10000, 0),   /* HV temperature min + max */
    DID(7, 4, 0, 10000, 10000, 30000, 0),   /* cell voltage min + max */
    DID(8, 2, 0, 10000, 10000, 10000, 0),   /* V12_CAR */
    DID(9, 2, 0, 30000, 30000, 30000, 0),   /* OUTSIDE_TEMP (offset + scale rule) */
    DID(10, 2, 0, 30000, 30000, 30000, 0),  /* RANGE_REMAINING */
    CELLPAGE(0), CELLPAGE(1), CELLPAGE(2), CELLPAGE(3), CELLPAGE(4), CELLPAGE(5), CELLPAGE(6), CELLPAGE(7),
};

static const cn_dtab_sig_t k_sigs[] = {
    { 0x18, CN_PM_DRIVE, U_LE_NA(0, 1, 0xFF, 1, 1, 0), false, 0, 0, 0x7u },       /* 0 off, 1 accessory, 2 ready */
    { 0x13, CN_PM_CHARGE, U_LE_NA(0, 1, 0xFF, 1, 1, 0), false, 0, 0, 0xFu },     /* 0 none, 1 plugged, 2 AC, 3 DC */
    { 0x03, CN_PM_HV, U_LE_NA(0, 2, 0xFFFF, 1, 1, 0), true, 3000, 4400, 0 },
    { 0x04, CN_PM_HV, S_LE_NA(2, 2, 0x7FFF, 1, 1, 0), false, 0, 0, 0 },
    { 0x01, CN_PM_SOC, U_LE_NA(0, 2, 0xFFFF, 1, 1, 0), false, 0, 0, 0 },
    { 0x11, CN_PM_SPEED, U_LE_NA(0, 2, 0xFFFF, 1, 1, 0), true, 0, 18000, 0 },
    { 0x10, CN_PM_ODO, U_BE(0, 4, 1, 1, 0), false, 0, 0, 0 },
    { 0x06, CN_PM_HVT, S_LE_NA(0, 2, 0x7FFF, 1, 1, 0), false, 0, 0, 0 },
    { 0x07, CN_PM_HVT, S_LE_NA(2, 2, 0x7FFF, 1, 1, 0), false, 0, 0, 0 },
    { 0x08, CN_PM_CELLV, U_LE_NA(0, 2, 0xFFFF, 1, 1, 0), false, 0, 0, 0 },
    { 0x09, CN_PM_CELLV, U_LE_NA(2, 2, 0xFFFF, 1, 1, 0), false, 0, 0, 0 },
    { 0x0D, CN_PM_V12, U_LE_NA(0, 2, 0xFFFF, 1, 1, 0), false, 0, 0, 0 },
    { 0x12, CN_PM_OUTT, U_LE(0, 2, 5, 1, -400), false, 0, 0, 0 },     /* ecu raw: 0.5 degC steps, offset -40 degC */
    { 0x15, CN_PM_RANGE, U_LE_NA(0, 2, 0xFFFF, 1, 1, 0), false, 0, 0, 0 },
};

const cn_dtab_t cn_poller_mock_dtab = {
    k_ecus, 1, { (uint8_t)CN_PROV_MOCK }, k_dids, CN_PM_N_DIDS, k_sigs, (uint8_t)(sizeof k_sigs / sizeof k_sigs[0]),
    { 96, U_LE_NA(0, 2, 0xFFFF, 1, 1, 0) },
    false,                                        /* no_state_dids: the mock table carries the state DIDs */
    { 0, 0, 0, 0, 0 },                            /* no cell range: the mock cells come from the CELLPAGE rows */
};
