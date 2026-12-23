/* SPDX-License-Identifier: Apache-2.0
 * DID table of the REAL car (used only with CONFIG_CARNAV_REAL_POLLING).
 *
 * WP1 (2026-12-02): the three signals below were MEASURED on the owner's VW ID car with the bench probe (single frames, ISO-TP,
 * 500 kbit/s) and checked against the dashboard: SOC 47.8 % (dash 47 %), odometer 63789 km (dash ok), range 137 km (dash 139 km
 * a few minutes later). The request ids, DIDs and decode rules come from the owner's WiCAN fork (vehicle_profiles/vw/id.json);
 * the captured frames are pinned bit-exactly by test/poller/test_poller.c (real_dtab_decodes_the_captured_car_frames).
 *
 * WP1b: FIXED-PROFILE MODE (cn_dtab_t.no_state_dids). No DID for DRIVE_STATE / CHARGE_STATE has been measured, so the table carries
 * neither signal and the poller binds no state DIDs. The core then treats the car state as unknown: polling is capped at T_PARK_CAP
 * (10 min, then a hold), it still stops on a quiet bus and on low V12, and the profile is the one the app selected. With the TX of
 * hal_esp32s3.c still disabled nothing is transmitted by this table. (2026-12-08: HV capacity, DID 2AB2 on 710, is the signal
 * ENERGY_MAX now, see the rows at the end of the table.) Never copy mock values here. */
#include "cn_dtab.h"

/* 2026-12-04: the rows 3..7 and the ECU 3 below are NOT measured on the owner's car. They come from two independent open-source
 * projects that read the same DIDs on the ID.3 OBD port (codingABI/id3esp32obd2 with logged frames, nickn17/evDash CarVWID3.cpp;
 * the TUM uds-decoder ids.txt agrees for 028C). Their prov is VERIFIED only in the sense "stated by those sources", because the
 * table has no other value that may talk to a car. They are plain service 0x22 reads like the rows above (no new TX path), each
 * one is read alone (CN_DIDF_NO_BATCH: the measured rows were never batched, and id3esp32obd2 saw odd answers when polling fast).
 * A refused or silent DID is backed off by the poller like any other. Left out on purpose: DRIVE_STATE / CHARGE_STATE (7448, 210E,
 * 15D5) because a state signal switches the core out of fixed-profile mode (a safety decision of its own), cell and battery
 * temperatures, cell voltages and the 12 V DID 2AF7 (single unverified source or contradicting scales). */

/* ECUs: 0 = SOC (BMS), 1 = odometer (cluster), 2 = range / capacity (gateway 710), 3 = climate (outside temperature), 4 = OBC (charger, 744).
 * Physical request / response ids as in the fork. 2026-12-08: the OBC (744 / 7AE, name EV_OCCXPhase1KLOMEB01B) was read in the Car Scanner
 * captures of the owner's car (decode-bms-obc-gateway-2026-12-08.md); it answered with the ignition on and while AC charging. */
static const cn_ecu_t k_ecus[5] = {
    { 0x17FC007Bu, 0x17FE007Bu, true },
    { 0x17FC0076u, 0x17FE0076u, true },
    { 0x710u, 0x77Au, false },
    { 0x746u, 0x7B0u, false },
    { 0x744u, 0x7AEu, false },
};

static const cn_dtab_did_t k_dids[22] = {
    /* did, ecu, rsp_len, flags, prov, cell_first, interval_ms { DASHBOARD, DRIVING, CHARGING } */
    { 0x028Cu, 0, 1, 0, (uint8_t)CN_PROV_VERIFIED, 0, { 10000u, 5000u, 10000u } },   /* SOC: 1 data byte (04 62 02 8C 7A) */
    { 0x295Au, 1, 3, 0, (uint8_t)CN_PROV_VERIFIED, 0, { 60000u, 60000u, 0u } }, /* odometer: 3 data bytes, big endian (06 62 29 5A 00 F9 2D) */
    { 0x2AB6u, 2, 7, 0, (uint8_t)CN_PROV_VERIFIED, 0, { 30000u, 30000u, 0u } }, /* range: 7 data bytes, multi-frame (10 0A 62 2A B6 ... + 21 ..) */
    /* from open-source sources, see the note above; all read alone.
     * 2026-12-04: the polling is REQUESTED batch by batch (the app over BLE, or the web page). The profile of a request picks the set:
     * column [0] DASHBOARD = every value (the car-data screen), [1] DRIVING = the EV-trip set (SOC, odometer, range, speed), [2] CHARGING.
     * Only zero / non-zero matters: a batch reads each DID of its set once and ends by itself. */
    { 0x1E3Bu, 0, 2, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 5000u, 0u, 5000u } },        /* HV voltage: u16 / 4 V (05A6 = 361.5 V) */
    /* HV current: 5 data bytes (multi-frame). Bytes 0..3 = u32 big endian, A = (raw - 150000) / 100 as in the sources; byte 4 is not used.
     * 2026-12-08 (Car Scanner session via WiCAN): the answer carries 5 data bytes, not 4; with rsp_len 4 the poller counted every answer as
     * malformed and HV_CURRENT never had a value. Sign: the firmware NEGATES, so + = out of the pack (driving), - = into the pack (charging):
     * the charging log shows 00 02 4C D8 = 150744 -> -7.4 A. */
    { 0x1E3Du, 0, 5, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 5000u, 0u, 5000u } },
    { 0xF40Du, 0, 1, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 10000u, 5000u, 10000u } },     /* speed: 1 byte km/h */
    { 0x2609u, 3, 1, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 30000u, 60000u, 0u } },     /* outside temperature: 1 byte, B / 2 - 50 degC */
    { 0x1E32u, 0, 16, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 60000u, 0u, 0u } },    /* energy counters: 16 data bytes (19 byte answer), multi-frame */
    /* 2026-12-07: DIDs checked against four open sources (meinID thread #1/#22/#42, id3esp32obd2, navdy-hud ID.4 profile, OBDb
     * Volkswagen-ID3 signalset, spot2000 MEB list). NONE of the formulas below was compared with this car's display yet: the raw
     * frames of the next test decide. Plain service 0x22 reads, each alone, dashboard set only.
     * 1E0E = battery temperature MAX, 1E0F = MIN: signed u16 / 64 degC, then 2 bytes temperature point (meinID, OBDb, spot2000 agree).
     * 1E33 = cell with the HIGHEST voltage, 1E34 = LOWEST: first 2 bytes the voltage (scale u16 / 4096 V only from meinID #42), then a 2 byte
     * cell number. A wrong scale lands outside the plausible range and shows as invalid, never as a wrong value inside it.
     * 2AF7 on the 710 ECU = the 12 V battery block (OBDb and spot2000 agree on the DID; the scale differs a little: OBDb u16 / 1000 + 4 V,
     * spot2000 u16 / 1024 + 4.26 V): voltage u16 at offset 0, SoC byte 7 (OBDb only). Multi-frame; the length (20) is the end of OBDb's last field
     * and may be longer on the car: the raw first frame in the log tells. */
    { 0x1E0Eu, 0, 4, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 10000u, 60000u, 60000u } },      /* battery temperature max */
    { 0x1E0Fu, 0, 4, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 10000u, 60000u, 60000u } },      /* battery temperature min */
    { 0x1E33u, 0, 4, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 10000u, 0u, 0u } },      /* cell voltage max */
    { 0x1E34u, 0, 4, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 10000u, 0u, 0u } },      /* cell voltage min */
    /* 12 V battery block (710 ECU): 23 data bytes (2026-12-08, Car Scanner session via WiCAN; the earlier 20 was the end of OBDb's last field). */
    { 0x2AF7u, 2, 23, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 30000u, 0u, 0u } },
    /* 2026-12-08 (change spec B.2, decode-bms-obc-gateway-2026-12-08.md): rows 13..21, all read alone. The interval columns are the
     * DASHBOARD / DRIVING / CHARGING cadence inside a requested batch (a row is read when its last good answer is older than the
     * interval minus 1 s). 600 s rows are the slow rows: read in the first batch, then every 10 minutes. */
    { 0x2AB8u, 2, 8, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 10000u, 10000u, 10000u } },   /* energy content: u32 x 25 Wh + 4 more bytes (710) */
    { 0x1E1Bu, 0, 2, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 0u, 0u, 10000u } },           /* charge current limit: u16 x 0.2 A (BMS) */
    { 0x1E2Cu, 0, 4, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 600000u, 0u, 0u } },          /* highest cell SOC u16 x 0.01 % + cell number */
    { 0x1E2Du, 0, 4, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 600000u, 0u, 0u } },          /* lowest cell SOC */
    { 0x2AB2u, 2, 4, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 600000u, 0u, 0u } },          /* maximum traction battery energy: u16 x 50 Wh + u16 unknown */
    { 0x1DDAu, 4, 5, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 0u, 0u, 30000u } },           /* OBC: socket temperature (bytes 1..2) */
    { 0x1525u, 4, 2, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 0u, 0u, 30000u } },           /* OBC: cable proximity voltage, mV */
    { 0x103Du, 4, 2, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 0u, 0u, 30000u } },           /* OBC: DC output current, u16 x 0.1 A */
    { 0x1DA7u, 4, 2, CN_DIDF_NO_BATCH, (uint8_t)CN_PROV_VERIFIED, 0, { 0u, 0u, 30000u } },           /* OBC: HV output voltage, u16 x 0.1 V */
};

static const cn_dtab_sig_t k_sigs[29] = {
    /* SOC_DISPLAY (0.1 %): fork rule SOC = B * 0.4425 - 6.1947  ->  raw = round(B * 177 / 40) - 62  (61.947 rounded to 62) */
    { 0x01u, 0, { 0, 1, 0, 0, 177, 40, -62 }, false, 0, 0, 0 },
    /* ODOMETER (0.1 km, u32): big-endian u24 of the 3 data bytes, km * 10 */
    { 0x10u, 1, { 0, 3, CN_DRF_BE, 0, 10, 1, 0 }, false, 0, 0, 0 },
    /* RANGE_REMAINING (km): fork rule (B5 * 256) + B6 = big-endian u16 at data offset 2 */
    { 0x15u, 2, { 2, 2, CN_DRF_BE, 0, 1, 1, 0 }, false, 0, 0, 0 },
    /* HV_VOLTAGE (0.1 V): u16 / 4 V -> raw = u16 * 10 / 4 = u16 * 5 / 2 */
    { 0x03u, 3, { 0, 2, CN_DRF_BE, 0, 5, 2, 0 }, false, 0, 0, 0 },
    /* HV_CURRENT (0.1 A), sign A (+ = out of the pack): -(u32 - 150000) / 100 A -> raw = 15000 - u32 / 10 = u32 * (-1) / 10 + 15000 */
    { 0x04u, 4, { 0, 4, CN_DRF_BE, 0, -1, 10, 15000 }, false, 0, 0, 0 },
    /* SPEED (0.01 km/h): 1 byte km/h; 0xFF is the car's "not available" marker (seen parked on 2026-12-04), not 255 km/h */
    { 0x11u, 5, { 0, 1, CN_DRF_HAS_NA, 0xFFu, 100, 1, 0 }, false, 0, 0, 0 },
    /* OUTSIDE_TEMP (0.1 degC): B / 2 - 50 degC -> raw = B * 5 - 500 */
    { 0x12u, 6, { 0, 1, 0, 0, 5, 1, -500 }, false, 0, 0, 0 },
    /* ENERGY_IN_TOTAL (Wh): charged counter = u32 at data offset 8, kWh = raw / 8583.07 -> Wh = raw * 1000000 / 8583070 */
    { 0x16u, 7, { 8, 4, CN_DRF_BE, 0, 1000000, 8583070, 0 }, false, 0, 0, 0 },
    /* ENERGY_OUT_TOTAL (Wh): discharged counter = signed u32 at data offset 12 (negative in the car, the sources take the absolute value) */
    { 0x17u, 7, { 12, 4, CN_DRF_BE | CN_DRF_SIGNED, 0, -1000000, 8583070, 0 }, false, 0, 0, 0 },
    /* SOC_BMS (0.1 %): raw BMS SOC = B / 2.5 % (same DID 028C as the display value; meinID #22, id3esp32obd2, navdy-hud, spot2000) -> raw = B * 4 */
    { 0x02u, 0, { 0, 1, 0, 0, 4, 1, 0 }, false, 0, 0, 0 },
    /* HV_TEMP_MAX / MIN (0.1 degC): signed u16 / 64 degC -> raw = s16 * 10 / 64 = s16 * 5 / 32 */
    { 0x07u, 8, { 0, 2, CN_DRF_BE | CN_DRF_SIGNED, 0, 5, 32, 0 }, false, 0, 0, 0 },
    { 0x06u, 9, { 0, 2, CN_DRF_BE | CN_DRF_SIGNED, 0, 5, 32, 0 }, false, 0, 0, 0 },
    /* CELL_V_MAX / MIN (mV): u16 / 4096 V -> raw = u16 * 125 / 512 */
    { 0x09u, 10, { 0, 2, CN_DRF_BE, 0, 125, 512, 0 }, false, 0, 0, 0 },
    { 0x08u, 11, { 0, 2, CN_DRF_BE, 0, 125, 512, 0 }, false, 0, 0, 0 },
    /* V12_CAR (mV, catalogue 9000..16000): u16 + 4000 (OBDb: u16 / 1000 + 4 V); V12_SOC_EST (%): byte 7 */
    { 0x0Du, 12, { 0, 2, CN_DRF_BE, 0, 1, 1, 4000 }, false, 0, 0, 0 },
    { 0x0Eu, 12, { 7, 1, 0, 0, 1, 1, 0 }, false, 0, 0, 0 },
    /* 2026-12-08 (change spec B.3); every rule is pinned with the raw frames of the owner's car in test_poller.c.
     * ENERGY_NOW (0.01 kWh): u32 x 25 Wh -> raw = u32 * 5 / 2 (0000052B -> 3308 = 33.08 kWh) */
    { 0x1Au, 13, { 0, 4, CN_DRF_BE, 0, 5, 2, 0 }, false, 0, 0, 0 },
    /* CHG_LIMIT_A (0.1 A): u16 x 0.2 A -> raw = u16 * 2 (0244 -> 1160 = 116.0 A) */
    { 0x1Bu, 14, { 0, 2, CN_DRF_BE, 0, 2, 1, 0 }, false, 0, 0, 0 },
    /* V12_CURRENT (0.01 A): signed u32 mA at offset 2 of 2AF7 -> raw = mA / 10 (FFFFDBF0 -> -923 = -9.23 A) */
    { 0x1Cu, 12, { 2, 4, CN_DRF_BE | CN_DRF_SIGNED, 0, 1, 10, 0 }, false, 0, 0, 0 },
    /* V12_TEMP (0.1 degC): byte 8 of 2AF7 minus 40 degC -> raw = B * 10 - 400 (28 -> 0) */
    { 0x20u, 12, { 8, 1, 0, 0, 10, 1, -400 }, false, 0, 0, 0 },
    /* CELL_SOC_MAX / MIN (0.01 %): first u16 of 1E2C / 1E2D (1A13 -> 6675 = 66.75 %) */
    { 0x1Du, 15, { 0, 2, CN_DRF_BE, 0, 1, 1, 0 }, false, 0, 0, 0 },
    { 0x1Eu, 16, { 0, 2, CN_DRF_BE, 0, 1, 1, 0 }, false, 0, 0, 0 },
    /* ENERGY_MAX (0.01 kWh): first u16 of 2AB2 x 50 Wh -> raw = u16 * 5 (041F -> 5275 = 52.75 kWh) */
    { 0x1Fu, 17, { 0, 2, CN_DRF_BE, 0, 5, 1, 0 }, false, 0, 0, 0 },
    /* CELL_V_MIN_NO / MAX_NO: second u16 of 1E34 (lowest cell) / 1E33 (highest cell); cell n is DID 1E40 + n - 1 */
    { 0x21u, 11, { 2, 2, CN_DRF_BE, 0, 1, 1, 0 }, true, 1, 108, 0 },
    { 0x22u, 10, { 2, 2, CN_DRF_BE, 0, 1, 1, 0 }, true, 1, 108, 0 },
    /* SOCKET_TEMP (0.1 degC): u16 at byte 1 of 1DDA minus 55.0 degC (0352 -> 300) */
    { 0x23u, 18, { 1, 2, CN_DRF_BE, 0, 1, 1, -550 }, false, 0, 0, 0 },
    /* CABLE_PROX (mV), OBC_DC_CURRENT (0.1 A), OBC_OUT_VOLTAGE (0.1 V): the u16 as it is */
    { 0x24u, 19, { 0, 2, CN_DRF_BE, 0, 1, 1, 0 }, false, 0, 0, 0 },
    { 0x25u, 20, { 0, 2, CN_DRF_BE, 0, 1, 1, 0 }, false, 0, 0, 0 },
    { 0x26u, 21, { 0, 2, CN_DRF_BE, 0, 1, 1, 0 }, false, 0, 0, 0 },
};

const cn_dtab_t cn_real_dtab = {
    .ecus = k_ecus, .n_ecus = 5,
    .ecu_prov = { (uint8_t)CN_PROV_VERIFIED, (uint8_t)CN_PROV_VERIFIED, (uint8_t)CN_PROV_VERIFIED, (uint8_t)CN_PROV_VERIFIED,
                  (uint8_t)CN_PROV_VERIFIED },
    .dids = k_dids, .n_dids = 22,
    .sigs = k_sigs, .n_sigs = 29,
    .cells = { 108, { 0, 2, CN_DRF_BE, 0, 1, 1, 1000 } },
    .no_state_dids = true,
    /* 2026-12-08 (change spec B.6): the 108 cell voltages of the BMS, DID 1E40 + (n - 1), u16 + 1000 mV, one cell per DID. 1E61 = cell 34.
     * The same constant is the gate's ONE DID range (cn_dtab_make_core): 22 on ECU 0 for exactly 1E40..1EAB, nothing else. */
    .cellrange = { 0x1E40u, 108u, 0u, 2u, (uint8_t)CN_PROV_VERIFIED },
};
