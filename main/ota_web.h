/* SPDX-License-Identifier: Apache-2.0
 * ESP-IDF glue of the adapter web UI (CONFIG_CARNAV_WEB_UI, OTA_WEB_DESIGN.md): own SoftAP + esp_http_server around the portable
 * core components/cn_web. It decides nothing: window / park rules, token, Host / Origin, limits, pages and JSON are cn_web; a signed
 * upload reaches the flash only as BEGIN / CHUNK / FINISH posted to the OTA task (ota_glue_web_*), i.e. through cn_ota; the raw
 * image of the permanent mode (POST /update) only through ota_glue_web_raw_* (the same flash writer, after cn_web's checks).
 *
 * Like ota_glue.* this file has NO path to the CAN side: no safety core, gate, ISO-TP, TWAI or HAL header; the adapter's state
 * arrives as plain-data snapshots (cn_web_in_t, cn_ota_env_t). No esp_ota_* / flash call here; NVS only for the owner's WiFi
 * passphrase of the permanent mode (namespace "cn_web", psk_load / psk_store; scripts/check_web.sh). */
#ifndef OTA_WEB_H
#define OTA_WEB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cn_ota.h"
#include "cn_web.h"
#include "esp_err.h"

typedef void (*ota_web_notify_fn)(void *ctx, const uint8_t *b, size_t n);

/* once in app_main after ota_glue_start. dlog: read-only access to the core debug log (may be NULL). gesture: the two-power-on-reset
 * boot gesture happened (it also opens the read-only web gate in the owner-accepted mode, where the OTA window never opens).
 * bt_mac: the adapter's Bluetooth MAC (SSID "CarNav-XXXX" = its last two bytes = Device Info hw_id[4..5]).
 * boot_awake: the boot was not a timer wake (power-on, CAN wake): in the permanent mode the AP comes up at once and the park hold
 * runs from the boot; after a timer wake it waits for the car (ignored in the windowed mode). */
/* the glue that may release the BLE bond (set by main before ota_web_start; permanent mode only; open or protected AP, policy 2026-12-09) */
void ota_web_set_release_hook(void (*fn)(void));
/* the web page's Start / Stop (POST /api/poll, /api/poll/stop): main.c hands them to the core mailbox (cn_fsm_post_web_poll) */
void ota_web_set_poll_hook(void (*fn)(uint8_t mode));   /* mode: CN_WEB_POLL_STOP / _DASH / _CHG (cn_web.h) */
/* the web page's cell check / fault-code request (POST /api/cells/check, /api/dtc?ecu=N): main.c leaves a flag for the owner task and answers 0 or CN_WEB_JOB_* */
void ota_web_set_job_hook(int (*fn)(uint8_t kind, uint8_t ecu));
/* repair_gesture: the 3-power-cycle gesture happened: the stored owner switch (NVS cn_web/woff) is erased, web ON (permanent mode). */
esp_err_t ota_web_start(const cn_web_dlog_src_t *dlog, bool gesture, const uint8_t bt_mac[6], bool boot_awake, bool repair_gesture);

/* Owner switch (BLE Control 0x24; these four exist in permanent-mode builds only): mode 0 off (stored), 1 on (stored), 2 on once (RAM).
 * ota_web_set_owner_mode only leaves the request for the web task (owner task, no lock); the web task applies it (cn_web_owner_apply), writes NVS
 * woff and calls the poll hook with false on OFF. ota_web_busy = a signed / raw upload runs (any task); owner_off = the stored setting is off;
 * ap_up = the AP is up now (the last two feed Status flags 0x40 / 0x80 in main.c wire_status). None of this has a path to the bus. */
void ota_web_set_owner_mode(uint8_t mode);
bool ota_web_busy(void);
bool ota_web_owner_off(void);
bool ota_web_ap_up(void);

/* owner task, every ~500 ms: plain-data snapshot of the adapter (signal store copy, status, firmware, OTA) for the pages */
void ota_web_post(const cn_web_in_t *in);

/* OTA task: BLE opcode WIFI_ON (OTA_PROTOCOL.md CONTRACT v4 5.6). Answers with RESP (op 6) and, if accepted, the 29-byte
 * credentials notification (type 0x86: ttl_s u16, token[16], WPA2 passphrase[10]) through notify. Permanent mode: RESP with
 * 0x0161 (CN_WEB_ERR_PERMANENT) and no credentials. */
void ota_web_on_wifi_on(const cn_ota_env_t *e, uint16_t mtu, uint32_t now_ms, bool ota_window_open, ota_web_notify_fn notify);
/* OTA task: every cn_ota notification (RESP / ACK / NAK / EVENT) is also copied here for a running web upload */
void ota_web_on_notify(const uint8_t *b, size_t n);

#endif
