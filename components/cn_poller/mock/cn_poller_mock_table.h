/* SPDX-License-Identifier: Apache-2.0
 * MOCK DID table for the mock firmware and the host tests. Every id and DID here is a made-up placeholder
 * (provenance CN_PROV_MOCK), NOT a value of any real vehicle. A real-car build must not compile this file. */
#ifndef CN_POLLER_MOCK_TABLE_H
#define CN_POLLER_MOCK_TABLE_H

#include "cn_dtab.h"

extern const cn_dtab_t cn_poller_mock_dtab;

/* row indexes */
enum {
    CN_PM_DRIVE = 0, CN_PM_CHARGE, CN_PM_HV, CN_PM_SOC, CN_PM_SPEED, CN_PM_ODO, CN_PM_HVT, CN_PM_CELLV,
    CN_PM_V12, CN_PM_OUTT, CN_PM_RANGE, CN_PM_CELL0, CN_PM_N_FIXED = CN_PM_CELL0, CN_PM_N_CELLPAGES = 8,
    CN_PM_N_DIDS = CN_PM_CELL0 + CN_PM_N_CELLPAGES
};
#define CN_PM_DID_BASE 0xE001u       /* row i < CN_PM_CELL0 has DID CN_PM_DID_BASE + i */
#define CN_PM_CELL_DID_BASE 0xE100u  /* cell page k has DID CN_PM_CELL_DID_BASE + k, 12 cells of 2 bytes */

#endif
