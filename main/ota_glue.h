/* SPDX-License-Identifier: Apache-2.0
 * ESP-IDF glue of the OTA core (components/cn_ota): esp_ota_* flash writer, OTA task, NVS anti-rollback floor, self-test
 * of a PENDING_VERIFY image, and the byte hooks the BLE GATT server calls. OTA_DESIGN.md, OTA_PROTOCOL.md (CONTRACT v3).
 *
 * This file and ota_glue.c have NO path to the CAN side: no safety core, gate, ISO-TP or HAL transmit header is included
 * (scripts/check_ota.sh). The safety core's state reaches the OTA task only as a plain-data snapshot (cn_ota_env_t) that
 * main.c's owner task posts with ota_glue_set_env(). */
#ifndef OTA_GLUE_H
#define OTA_GLUE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cn_ota.h"
#include "esp_err.h"

/* Call once in app_main after hal_init and before the BLE start. fw_info = hal_fw_info() (the running image's record).
 * open_window: the local gesture of this boot opened the OTA window (cn_ota_window_from_boot). reboot: the HAL's reset
 * request (v3.1: it only POSTS the restart; the owner task then runs the HAL reset hook, TXD held recessive), used for the
 * REBOOT command and for the rollback of a failed self-test; may be NULL (plain esp_restart). */
esp_err_t ota_glue_start(const uint8_t *fw_info, bool open_window, void (*reboot)(void));
/* owner task, every tick: environment snapshot for the interlocks */
void ota_glue_set_env(const cn_ota_env_t *e);
/* a session exists: polling must stay off (main.c refuses poll profiles while true) */
bool ota_glue_busy(void);
/* owner task, once per loop before the core's tick: hold the core awake (defer quiet / requested deep sleep) while a session or a
 * queued BEGIN exists (bounded: OTA task heartbeat, session limit) and while a PENDING_VERIFY image is before its deadline
 * (round 3 M3 / L4 / L8). Replaces cn_fsm_set_hold_awake(.., ota_glue_busy()). */
bool ota_glue_hold_awake(void);
/* 2026-12-10i: the web UI part of the hold alone (AP wanted / raw write): its end (Wi-Fi switched off) starts a quiet-sleep grace in main.c */
bool ota_glue_ap_hold(void);
/* the running image is on trial (rollback armed) */
bool ota_glue_pending_verify(void);
/* an image was activated in this boot (FINISH ok): it starts at the next reset */
bool ota_glue_activated(void);
/* 2026-11-19 review M4: true while an entry into deep sleep would defeat the bootloader's rollback logic
 * (CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP boots the RTC-retained partition on a deep-sleep wake, skipping the
 * otadata selection): the running image is PENDING_VERIFY, or another image was activated in this boot. The sleep path
 * (main.c) then does a TXD-recessive reset through the HAL reset hook instead of sleeping. */
bool ota_glue_reset_instead_of_sleep(void);
/* owner task, every tick until it returns false: runs the self-test of this boot (cn_ota_selftest_eval); PASS confirms a
 * pending image (esp_ota_mark_app_valid_cancel_rollback) and raises the NVS floor; FAIL of a pending image rolls back. */
bool ota_glue_selftest_step(const cn_ota_selftest_in_t *in);
/* round 4 N3: every esp_task_wdt_add() result goes through here (owner task in main.c, OTA task). A failure is logged and makes
 * the self-test of a PENDING_VERIFY image fail (rollback): the hung-task reset half of the M3 protection is missing. */
void ota_glue_wdt_report(const char *who, esp_err_t err);
/* local window open (board button) */
void ota_glue_open_window(void);

/* BLE host task hooks (ble_gatt_cfg_t.ota_*). They copy the bytes into the OTA task's queue and return at once. */
uint8_t ota_glue_ble_ctl(const uint8_t *b, size_t n, uint16_t mtu);   /* ATT error (0 = queued) */
void ota_glue_ble_data(const uint8_t *b, size_t n);
void ota_glue_ble_info(uint8_t out[CN_OTA_INFO_LEN]);

/* Web transport (main/ota_web.c, CONFIG_CARNAV_WEB_UI; declared always, defined only with the option): one more byte source for the SAME cn_ota. Both post into the OTA task's queue
 * (0 = queued); the OTA task runs them with the web layer's transport_ok in place of the bonded-BLE-link input of the interlocks.
 * Only BEGIN / ABORT / FINISH / REBOOT may be posted as Control, ABORT / FINISH only for a session the web side opened. */
int ota_glue_web_ctl(const uint8_t *b, size_t n);
int ota_glue_web_data(const uint8_t *b, size_t n);
bool ota_glue_window_open(void);                   /* the OTA window is open (published by the OTA task) */
void ota_glue_get_env(cn_ota_env_t *e);            /* the latest environment snapshot (for the web window rules) */
const char *ota_glue_running_slot(void);           /* "ota_0" / "ota_1" / "factory" */
/* Permanent web UI (CONFIG_CARNAV_WEB_PERMANENT; declared always, defined only with the option):
 *  - set_web_hold: the web task says the AP must stay up (car awake or inside the park hold, OTA_WEB_DESIGN.md section 8);
 *    ota_glue_hold_awake() then also returns true, so the quiet / requested deep sleep waits. The undervoltage sleep is never
 *    held, and the web side drops the hold itself below 12.0 V and when the park hold ends.
 *  - web_raw_*: the raw application image of POST /update (owner decision 2026-12-03: no signature). The SAME flash writer as
 *    cn_ota (never the running slot, esp_ota_end validates the image, fl_activate is still the only boot switch), but without a
 *    cn_ota session: begin refuses while a cn_ota session exists or a BEGIN is queued, and while it runs cn_ota's BEGIN cannot open
 *    the flash. begin / write / finish: 0 = ok. finish = esp_ota_end + boot partition (the new image starts PENDING_VERIFY: the
 *    self-test confirms it or the bootloader rolls back). reboot: the same posted HAL-hook restart as the cn_ota REBOOT. */
void ota_glue_set_web_hold(bool hold);
int ota_glue_web_raw_begin(uint32_t len);
int ota_glue_web_raw_write(const uint8_t *d, size_t n);
int ota_glue_web_raw_finish(void);
void ota_glue_web_raw_abort(void);
void ota_glue_web_raw_reboot(void);

#endif
