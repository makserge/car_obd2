/* SPDX-License-Identifier: Apache-2.0
 * NimBLE GATT server for the CarNav protocol (spec sections 1 and 3).
 *
 * INV-11: this component has NO dependency on the CAN side (safety core, mock, hardware layer, ISO-TP, UDS)
 * code (checked by scripts/check_ble_deps.sh). Its only inputs from the central are Control writes, and
 * those go through cn_codec's parser, whose only output is a cn_ctl_request_t (a request, never a frame). */
#ifndef BLE_GATT_H
#define BLE_GATT_H

#include <stdbool.h>
#include <stdint.h>

#include "cn_codec.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

#define BLE_GATT_OTA_INFO_LEN 28u        /* OTA Info characteristic (OTA_PROTOCOL.md 4.1) */
#define BLE_GATT_OTA_MAX_WRITE 244u      /* ATT MTU 247 - 3 */

typedef struct {
    /* called in the BLE host task for every Control write, to fill the parser's context */
    void (*get_ctl_ctx)(cn_ctl_ctx_t *c);
    /* a parsed and accepted request (called in the BLE host task; must only queue it) */
    void (*on_request)(const cn_ctl_request_t *req);
    /* link state: connected, and "encrypted + authenticated (MITM) + bonded" */
    void (*on_link)(bool connected, bool secure_bonded);
    void (*on_auth_failure)(void);
    uint32_t (*clock_ms)(void);
    /* HIGH-3 automatic pairing policy (cn_pairing.h). pairing_window_ms 0 = the window never opens. */
    uint32_t pairing_window_ms;           /* default 10 min */
    bool power_on_reset;                  /* this boot is a real power-on reset (not deep-sleep wake, WDT, brownout) */
    bool wake_opens_window;               /* this boot is a real wake of the car (CAN activity, or the voltage poll confirmed V12): an adapter WITHOUT a bond
                                           * opens its pairing window as at a power-on reset (a bonded adapter is not affected) */
    bool repair_gesture;                  /* three power-on resets in a row (each boot < 60 s of uptime): delete the bond and open the window */
    /* 2026-12-09d R2, automatic bond replacement: with a bond a REPLACE window opens at a power-on reset (pairing_window_ms) and at every other
     * boot that is a PHYSICAL wake (replace_wake_opens) for replace_wake_ms; 0 = that trigger is off. Run-time: ble_gatt_open_replace_window (main.c: the V12 rise edge). */
    uint32_t replace_wake_ms;
    /* 2026-12-09f (review 09e B1'): this boot is a PHYSICAL car wake for the replace window: a CAN wake from deep sleep, or a timer wake whose voltage the
     * fast path confirmed AS A RISE (V12 low since the last window, now >= 14.0 V; a locked car rests at 13.2 V: no wake). Not true for a software reset, panic, watchdog, brownout, an OTA reboot or any other reset reason (wake_opens_window is true
     * for those, which is right for an adapter without a bond, but not a reason to let a stranger take a bond). When unsure: false. */
    bool replace_wake_opens;
    /* OTA service (OTA_PROTOCOL.md, CONTRACT v3). Raw bytes only: ble_gatt does not interpret them and has no link to the
     * OTA core or the CAN side (INV-11). All three may be NULL (OTA writes then fail with ATT 0x80, Info reads zeros). */
    uint8_t (*ota_ctl)(const uint8_t *b, size_t n, uint16_t mtu);   /* OTA Control write: ATT error to return, 0 = ok */
    void (*ota_data)(const uint8_t *b, size_t n);                    /* OTA Data write (without response) */
    void (*ota_info)(uint8_t out[BLE_GATT_OTA_INFO_LEN]);            /* OTA Info read */
} ble_gatt_cfg_t;

esp_err_t ble_gatt_start(const ble_gatt_cfg_t *cfg, const uint8_t hw_id[6], const uint8_t devinfo[CN_DEVINFO_LEN]);

/* attribute values and notifications */
void ble_gatt_set_status(const uint8_t status[CN_STATUS_LEN]);          /* stored for reads; notified on change, <= 2/s */
int ble_gatt_notify_vdata(const uint8_t *frame, size_t len);            /* 0 sent, < 0 not sent (no link, budget, size) */
int ble_gatt_notify_cell(const uint8_t *page, size_t len);              /* <= 7 pages per request is the pager's job */
int ble_gatt_notify_dtc(const uint8_t *b, size_t len);                  /* DTC read result (DTC_CORE_SCOPE.md 7); one shot */
int ble_gatt_notify_ota(const uint8_t *b, size_t len);                  /* OTA Control notification (subscribed, secure link) */
size_t ble_gatt_max_payload(void);                                      /* ATT MTU - 3, 0 when no secure link */
bool ble_gatt_link_secure(void);

/* BLE health for the post-update self-test (OTA_DESIGN.md 5, 2026-11-19 review M3). ble_gatt_start() returning ESP_OK only
 * means the stack was initialised; this reports what really happened since: the host synced (on_sync got an address),
 * total advertising time since boot (cumulative: a connection, e.g. a stranger connecting every few seconds, pauses but
 * never resets it; second review L4a), a secure bonded link was seen, the OTA service is registered (handle assigned and
 * all three OTA hooks present). */
typedef struct {
    bool synced;
    uint32_t adv_ms;
    bool secure_seen;
    bool ota_service;
} ble_gatt_health_t;
void ble_gatt_health(ble_gatt_health_t *h);
void ble_gatt_disconnect(void);
void ble_gatt_set_fast_connection(bool fast);                           /* 30-50 ms while polling, else 500-1000 ms */

/* security */
void ble_gatt_open_pairing_window(uint32_t duration_ms);                /* optional button; only while no bond exists */
/* 2026-12-09d: the car woke (car state rose from asleep / unknown to awake): open (or extend, never shorten) the replace window for duration_ms,
 * only with a known bond and only while the owner is NOT securely connected. 0 = off. Callable from the owner task. */
void ble_gatt_open_replace_window(uint32_t duration_ms);
bool ble_gatt_pairing_window_open(void);
void ble_gatt_delete_bond(void);
/* The owner releases the bond (Control opcode 0x23 on the secure bonded link, or the protected web page): after 300 ms (the answer
 * leaves first) the bond is deleted, the link ends and the pairing window opens for CARNAV_BLE_PAIRING_WINDOW_S. No CAN path. */
void ble_gatt_release_bond(void);

/* Read-only snapshot of the pairing state for /api/status and the web page (2026-12-09). Never touches NimBLE (policy state under a
 * lock), so the owner task may call it. release: 0 none since boot, 1 pending (asked, the wipe has not run), 2 done (the wipe ran and
 * succeeded), 3 failed (the wipe ran and the bond stays). */
typedef struct {
    bool bonded;
    bool window_open;
    bool blocked;                       /* window open but the failure counter is at its limit: every pairing is dropped */
    bool advertising;
    bool connected;
    bool secure;
    uint8_t fails;
    uint8_t gen;                        /* bond generation (also the last byte of the advertisement) */
    uint8_t release;
    uint16_t window_left_s;
    uint16_t refused;                   /* pairings refused because the one bond slot is taken (store full), since boot */
    bool replace_open;                  /* the replace window exists (bond, in time; with blocked set it takes no more pairings) */
    uint16_t replace_left_s;
    uint16_t replaced;                  /* bond replacements since boot */
    /* 2026-12-10i: link diagnostics since boot (never reset by a link, nothing here decides anything). A link that lasts under 1 s is counted in short_links:
     * the car box's Android stack reports GATT status 62 (0x3E, connection failed to be established) 0.2 s after the link came up. */
    uint16_t connects, conn_failed, disconnects, short_links;
    uint16_t last_disc_reason;          /* NimBLE reason: 0x08 supervision timeout, 0x13 remote terminated, 0x16 local, 0x3E failed to be established; 0x200 + n = host error n */
    uint16_t last_conn_status;          /* status of the last FAILED connect event */
    uint32_t last_link_ms;              /* duration of the last finished link */
    uint16_t conn_itvl, conn_latency, conn_timeout;   /* parameters of the last link: interval 1.25 ms units, latency in events, timeout 10 ms units */
    uint32_t adv_age_s;                 /* seconds since this advertising run started (0 when not advertising) */
    /* 10v: Control writes refused by the parser since boot (a 0x84 = wrong adapter state, a 0x83 = spacing / rate) and the last 0x84 in words: "op 0x04 st 1 stop 11 age 3900 ms job 0 lock 0" */
    uint16_t ctl_n84, ctl_n83;
    char ctl_last[64];
} ble_gatt_state_t;
void ble_gatt_get_state(ble_gatt_state_t *s);
void ble_gatt_repost_link(void);                                        /* report the current link state again (level, MED-1) */                                        /* button >= 10 s */

#ifdef __cplusplus
}
#endif
#endif
