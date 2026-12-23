/* SPDX-License-Identifier: Apache-2.0
 * MED-A host glue tests: shared helpers. Each glue source is compiled exactly once, #included by one test file
 * (glue_hal.c includes hal_esp32s3.c, glue_ble.c includes ble_gatt.c, glue_main.c includes main.c), so the tests can see
 * the static state they check. The accessors below cross those files. */
#ifndef GLUE_H
#define GLUE_H

#include <setjmp.h>

#include "ble_gatt.h"
#include "cn_test.h"
#include "fake_idf.h"

/* Runs fn; returns 0 if it returned, else the fake's exit code: 1 esp_restart, 2 loop budget used up, 3 deep sleep. */
int glue_call(void (*fn)(void));

/* ---- hal_esp32s3.c side (glue_hal.c) ---- */
void glue_hal_reset(void);                 /* chip reset: RAM statics cleared, RTC no-init memory kept */
void glue_hal_rtc_garbage(void);           /* power-on: RTC no-init memory holds random data */
void glue_hal_rx(uint32_t frames);         /* the controller latches `frames` frames, one RX callback each */
bool glue_hal_node_alive(void);
int glue_hal_mode(void);                   /* the HAL's own idea of the controller mode */

/* ---- ble_gatt.c side (glue_ble.c) ---- */
void glue_ble_reset(void);                 /* chip reset of the BLE glue statics */
const ble_gatt_cfg_t *glue_ble_cfg(void);
void glue_ble_connect(uint16_t conn);
void glue_ble_enc(uint16_t conn, const ble_addr_t *peer, bool encrypted, bool bonded, unsigned key_size, bool authenticated);
void glue_ble_disconnect(uint16_t conn);
void glue_ble_connect_as(uint16_t conn, const ble_addr_t *peer);
void glue_ble_enc_status(uint16_t conn, const ble_addr_t *peer, int status);
void glue_ble_enc_ex(uint16_t conn, const ble_addr_t *peer, bool encrypted, bool bonded, unsigned key_size, bool authenticated, bool write_bond);
void glue_ble_subscribe_all(uint16_t conn);
int glue_ble_write_ctl(uint16_t conn, const uint8_t *b, uint16_t n);
void glue_ble_status(uint8_t out[CN_STATUS_LEN]);
void glue_ble_devinfo(uint8_t out[CN_DEVINFO_LEN]);
uint16_t glue_ble_vdata_handle(void);
uint16_t glue_ble_ota_ctl_handle(void);
int glue_ble_write_ota_ctl(uint16_t conn, const uint8_t *b, uint16_t n);
int glue_ble_write_ota_data(uint16_t conn, const uint8_t *b, uint16_t n);
int glue_ble_read_ota_info(uint16_t conn, uint8_t out[BLE_GATT_OTA_INFO_LEN]);
extern const ble_addr_t GLUE_PEER_A, GLUE_PEER_B;

/* ---- suites ---- */
extern const cn_test_case_t glue_suite_hal[];
extern const size_t glue_suite_hal_n;
extern const cn_test_case_t glue_suite_ble[];
extern const size_t glue_suite_ble_n;
extern const cn_test_case_t glue_suite_main[];
extern const size_t glue_suite_main_n;
extern const cn_test_case_t glue_suite_ota[];
extern const size_t glue_suite_ota_n;

/* ---- main.c side (glue_main.c), used by the OTA glue tests ---- */
void glue_main_world(int reset_reason, int v12_mv);
int glue_main_app(void);                   /* app_main through glue_call */
int glue_main_owner(int iterations);       /* owner-task iterations through glue_call */
void glue_main_phone_bonds(uint16_t conn);
uint8_t glue_main_profile(void);
int glue_main_sleep(void);                 /* the core's sleep entry (g_hal.enter_deep_sleep) through glue_call */
bool glue_main_reset_requested(void);      /* an OTA restart was posted to the owner task */
bool glue_main_hold_awake(void);           /* the core's hold_awake input (OTA session) */
uint8_t glue_main_state(void);

/* ---- ota_glue.c side (glue_ota.c) ---- */
void glue_ota_reset(void);

/* every gpio_* call in the log drives only these pins (TX, standby if >= 0); returns the first offending line or NULL */
const char *glue_gpio_offender(int tx_pin, int stby_pin);

#endif
