/* SPDX-License-Identifier: Apache-2.0
 * Portable part of the adapter web UI (OTA_WEB_DESIGN.md, 2026-11-30): the rules, the pages and the JSON, with NO ESP-IDF,
 * FreeRTOS, WiFi, HTTP-server, safety-core, HAL or CAN dependency. The IDF glue (main/ota_web.c) only moves bytes between
 * esp_http_server / the SoftAP and these functions; everything that decides something lives here and is host-tested
 * (test/web/test_web.c).
 *
 * The web page is ONE MORE TRANSPORT of cn_ota: an upload is turned into the same BEGIN / CHUNK / FINISH messages the BLE
 * phone sends (cn_web_up_*), so signature, anti-rollback, interlocks, TX_BUILT and mock refusal are cn_ota's, unchanged.
 * Nothing here can reach the CAN bus: the module only sees plain-data snapshots (cn_web_in_t, cn_ota_env_t, cn_sigstore_t).
 * Everything here is single-owner: the glue calls it under one lock. */
#ifndef CN_WEB_H
#define CN_WEB_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cn_codec.h"
#include "cn_ota.h"

/* ---------------------------------------------------------------- limits (OTA_WEB_DESIGN.md sections 2, 5) */
#define CN_WEB_WINDOW_MS         (10u * 60u * 1000u)   /* WiFi window: at most 10 min (inside the 15 min OTA window) */
#define CN_WEB_V12_LOW_HOLD_MS   3000u                 /* 10r (F2): the low-12 V close needs this much CONTINUOUS low (single-sample outliers of 0.7 .. 1.7 V were seen 3 times in 24 min) */
#define CN_WEB_LEVEL_REOPEN_MS   3000u                 /* 10u: permanent mode, AP off while the radio-awake LEVEL has held this long without a wake edge: it opens (missed edge) */
#define CN_WEB_LOCKOUT_HOLD_MS   (10u * 60u * 1000u)   /* 10w: after 3 wrong tokens (LOCKOUT, AP down at once, no grace) the radio-awake level must hold this long before the AP reopens (10u/10v: 10 min, 10v had cut it by 5 s) */
#define CN_WEB_USER_REOPEN_GAP_MS 30000u               /* 10w: permanent mode, after a close from the page (USER) the AP reopens by the normal 3 s level rule (was a 10 min hold), but never earlier than this after its previous open: a close / reopen loop runs at most every 30 s */
#define CN_WEB_GRACE_MS          5000u                /* AP stays up this long after a close so the page can show why */
#define CN_WEB_DIAG_GATE_MS      (15u * 60u * 1000u)   /* read-only window gate of the boot gesture (owner-accepted mode) */
#define CN_WEB_MIN_HEAP          100000u               /* free internal heap needed to start WiFi */
#define CN_WEB_MAX_BAD_TOKENS    3u
#define CN_WEB_TOKEN_BYTES       16u
#define CN_WEB_TOKEN_HEX         32u
#define CN_WEB_PW_LEN            10u                   /* WPA2-PSK passphrase (random per window, delivered over bonded BLE) */
#define CN_WEB_RND_BYTES         (CN_WEB_PW_LEN + CN_WEB_TOKEN_BYTES)
#define CN_WEB_HOST_IP           "192.168.4.1"
#define CN_WEB_RESP_MAX          9216u                 /* response buffer of the dispatcher (log download needs the most) */
#define CN_WEB_UP_PREFIX         (CN_OTA_HDR_LEN + CN_OTA_SIG_LEN)                /* 192: header | signature | image */
#define CN_WEB_UP_MAX            (CN_WEB_UP_PREFIX + CN_OTA_SLOT_SIZE)            /* Content-Length above it: 413 */
#define CN_WEB_UP_IDLE_MS        CN_OTA_IDLE_MS
#define CN_WEB_UP_TOTAL_MS       CN_OTA_SESSION_MAX_MS

/* BLE opcode (OTA_PROTOCOL.md CONTRACT v4, section 5.6): not a cn_ota command, handled by the glue before cn_ota_on_control */
#define CN_WEB_OP_WIFI_ON        CN_OTA_OP_WIFI_ON
#define CN_WEB_N_WIFI            0x86u                 /* notification: type, ttl_s u16, token[16], passphrase[10] = 29 bytes */
#define CN_WEB_N_WIFI_LEN        29u
#define CN_WEB_WIFI_MIN_MTU      (CN_WEB_N_WIFI_LEN + 3u)
#define CN_WEB_ERR_NO_MEM        0x0160u               /* WIFI_ON: free heap below CN_WEB_MIN_HEAP */
#define CN_WEB_ERR_NOT_BUILT     CN_OTA_ERR_BAD_OPCODE /* web UI not compiled in (Kconfig): the opcode is unknown */
#define CN_WEB_ERR_PERMANENT     0x0161u               /* WIFI_ON in the permanent mode: the AP is not a window, there is no token */

/* ---------------------------------------------------------------- permanent mode (Kconfig CARNAV_WEB_PERMANENT, OTA_WEB_DESIGN.md
 * section 8). A RUNTIME flag of the window (cn_webwin_set_permanent, set once by the glue at start), so both modes are host-tested:
 *  - the AP is wanted while the car is awake (cn_web_car_awake) and for hold_ms after it was last seen awake (park hold, Kconfig
 *    CARNAV_WEB_PARK_HOLD_MIN, default 300 min); after that it comes back at the next wake (rising edge of "awake"). At boot it is
 *    wanted unless the boot was a timer wake (the glue passes held_at_boot).
 *  - V12 below 12.0 V (cn_web_v12_low) always wins: the AP goes down and the park hold is cancelled.
 *  - no token, no lockout, no 10 min limit; the Host / Origin / Referer checks of cn_web_authorize are unchanged.
 *  - WIFI_ON is answered with CN_WEB_ERR_PERMANENT (cn_webwin_open), nothing changes.
 *  - POST /update takes a raw application image (cn_web_raw_update_check), refused while the car is not parked. */
#define CN_WEB_PARK_HOLD_DEFAULT_MIN 300u
#define CN_WEB_PSK_MIN           8u                    /* owner WPA2 passphrase: 8 .. 63 printable ASCII, empty = open AP */
#define CN_WEB_PSK_MAX           63u
#define CN_WEB_RAW_MIN_IMAGE     4096u                 /* raw image (POST /update): smaller is refused (400) */
#define CN_WEB_RAW_MAX_IMAGE     CN_OTA_SLOT_SIZE      /* larger than one OTA slot: 413 */
#define CN_WEB_RAW_IMG_MAGIC     0xE9u                 /* first byte of an ESP32 application image */

/* ---------------------------------------------------------------- window manager + token */
typedef enum { CN_WEB_OFF = 0, CN_WEB_ON = 1, CN_WEB_CLOSING = 2 } cn_web_wstate_t;
typedef enum {
    CN_WEB_CLOSE_NONE = 0, CN_WEB_CLOSE_EXPIRED, CN_WEB_CLOSE_BUS, CN_WEB_CLOSE_CAR, CN_WEB_CLOSE_V12_RUNNING,
    CN_WEB_CLOSE_V12_LOW, CN_WEB_CLOSE_LOCKOUT, CN_WEB_CLOSE_GATE, CN_WEB_CLOSE_USER, CN_WEB_CLOSE_SESSION_END,
    CN_WEB_CLOSE_PARKED,                    /* permanent mode: the car was asleep for the whole park hold */
    CN_WEB_CLOSE_OWNER                      /* permanent mode: the owner switched the web off (BLE Control 0x24 mode 0) */
} cn_web_close_t;

typedef struct {
    cn_web_wstate_t st;
    uint8_t reason;                         /* cn_web_close_t of the last close */
    uint32_t end_ms;                        /* ON: expiry; CLOSING: end of the grace period */
    uint8_t bad_tries;
    char token[CN_WEB_TOKEN_HEX + 1u];      /* lower-case hex */
    char pw[CN_WEB_PW_LEN + 1u];
    uint32_t opened_n;                      /* windows opened since boot */
    /* permanent mode (cn_webwin_set_permanent) */
    bool permanent;
    bool ap_protected;                      /* glue: the AP runs with the owner WPA2 passphrase (false: open). Policy 2026-12-09: the bond release works either way */
    bool park_ref;                          /* the park hold runs from awake_ms */
    bool awake_prev;                        /* "car awake" of the previous tick (a wake = its rising edge); 10r (F1): cleared while closing / low 12 V after a V12_LOW or PARKED close, so the wake edge is not swallowed */
    bool v12_low_cand;                      /* 10r (F2): the 12 V has been below CN_OTA_V12_ABORT_MV since v12_low_since */
    uint32_t v12_low_since;
    uint32_t awake_ms;                      /* last tick the car was seen awake (or the boot) */
    uint32_t hold_ms;                       /* park hold */
    /* owner switch (2026-12-09d, BLE Control 0x24, glue: ota_web_set_owner_mode). owner_off = the STORED setting is "off" (NVS cn_web/woff),
     * once = "on once": RAM only, set by mode 2 and by the 2-power-cycle gesture, cleared when the window reaches OFF. While
     * owner_off && !once the AP is never wanted (no wake rise opens it, an ON window is closed with CN_WEB_CLOSE_OWNER). */
    bool owner_off;
    bool once;
    bool lvl_cand;                          /* 10u: the car has been radio-awake continuously since lvl_since while the AP was OFF (level check, not only the edge) */
    uint32_t lvl_since;
    uint16_t close_n;                       /* 10u diagnostics (RAM, since boot): AP closes, level reopens (no wake edge), failed AP starts (glue) */
    uint16_t lvl_open_n;
    uint16_t start_fail_n;
    uint8_t last_close;                     /* 10u: the reason of the last close; unlike `reason` it is not reset when the AP opens */
    bool want_open;                         /* the owner switched it on (mode 1 / 2): open at the next tick if the park rules want the AP */
    uint32_t open_ms;                       /* 10w: permanent mode, when the AP last opened (boot or perm_tick): CN_WEB_USER_REOPEN_GAP_MS counts from it */
    uint32_t close_ms;                      /* 10w: when the last counted close was requested (close_n) */
    uint32_t reopen_ms;                     /* 10w diagnostics: ms from the last close request to the next open decision (0 = no reopen yet) */
    uint32_t ap_start_ms;                   /* 10w diagnostics (glue): duration of the last successful AP start (Wi-Fi + HTTP server) */
    char ssid[16];                          /* glue: SSID of the AP (status page) */
} cn_webwin_t;

void cn_webwin_init(cn_webwin_t *w);
/* WIFI_ON: 0 or the CN_OTA_ERR_* / CN_WEB_ERR_* code. Rules (the BEGIN interlocks of cn_ota, nothing weaker): the gate (an open
 * OTA window, or the read-only gate of the boot gesture) is open; the request came over the secure bonded link (env.link_secure);
 * V12 not running and >= 12.2 V; core asleep, bus quiet >= 30 s, car not awake (cn_ota_interlock_begin); free heap >= 100 KB.
 * Already ON: returns 0 and keeps the credentials (the same bonded phone asks again). rnd = 26 fresh random bytes
 * (esp_random on target); a failed open consumes none of them. */
uint16_t cn_webwin_open(cn_webwin_t *w, uint32_t now, bool gate_open, const cn_ota_env_t *env, uint32_t free_heap,
                        const uint8_t rnd[CN_WEB_RND_BYTES]);
/* every ~200 ms: expiry (10 min), the gate closing, and the session interlocks (bus active / car awake / V12 >= 13 V / V12 < 12 V
 * or unusable): any of them closes the window at once. CLOSING ends after the grace period. */
void cn_webwin_tick(cn_webwin_t *w, uint32_t now, bool gate_open, const cn_ota_env_t *env);
/* close: grace period for a reason the page should still be told (immediate for LOCKOUT) */
void cn_webwin_close(cn_webwin_t *w, uint32_t now, cn_web_close_t reason);
bool cn_webwin_ap_wanted(const cn_webwin_t *w);                 /* AP + HTTP server must be up (ON or CLOSING) */
bool cn_webwin_sleep_hold(const cn_webwin_t *w);                /* 10v: the quiet deep sleep waits: AP wanted, or off by the page close / lockout while the radio-awake level runs */
uint32_t cn_webwin_left_s(const cn_webwin_t *w, uint32_t now);
const char *cn_web_close_name(uint8_t reason);
/* constant-time token compare; a wrong token counts, the 3rd closes the window at once (LOCKOUT, no grace) */
bool cn_webwin_token_check(cn_webwin_t *w, const char *tok, uint32_t now);

/* permanent mode: after cn_webwin_init. held_at_boot = the boot was not a timer wake: the AP is wanted from now on and the park
 * hold runs from now; else it waits for the first wake. From then on cn_webwin_tick applies the park rules (gate_open ignored). */
void cn_webwin_set_permanent(cn_webwin_t *w, uint32_t now, uint32_t hold_ms, bool held_at_boot);
/* BEFORE cn_webwin_set_permanent: the stored owner setting at boot (owner_off = NVS woff, once = the 2-power-cycle gesture). With owner_off
 * and no once the permanent mode starts OFF whatever held_at_boot says. */
void cn_webwin_owner_init(cn_webwin_t *w, bool owner_off, bool once);
/* BLE Control 0x24 (any time after set_permanent): CN_WEB_MODE_OFF = owner_off, once cleared, an ON window closes (CN_WEB_CLOSE_OWNER, normal
 * grace); CN_WEB_MODE_ON = owner_off cleared and, when the park rules want the AP (car awake, or inside the park hold, V12 not low), it opens
 * at the next tick; CN_WEB_MODE_ONCE = once set (owner_off stays), same opening rule. Returns false for a mode > 2. The caller stores woff. */
bool cn_webwin_set_owner(cn_webwin_t *w, uint32_t now, uint8_t mode);
/* "on" / "once" / "off" for /api/status ("owner") */
const char *cn_webwin_owner_name(const cn_webwin_t *w);

/* The decisions of the owner switch as pure functions (the glue main/ota_web.c only reads / writes NVS and calls them).
 * Boot: stored_off = NVS cn_web/woff, web_gesture = the 2-power-cycle gesture, repair_gesture = the 3-power-cycle gesture.
 *   repair  -> web ON, the stored setting is erased (erase_stored)
 *   gesture -> the stored setting stays, "on once" for this boot
 *   else    -> the stored setting */
typedef struct { bool owner_off, once, erase_stored; } cn_web_owner_boot_t;
cn_web_owner_boot_t cn_web_owner_boot(bool stored_off, bool web_gesture, bool repair_gesture);
/* A Control 0x24 request that reached the web task. busy = an upload / OTA session runs (a switch OFF is then refused, nothing changes: the
 * parser refused it already with 0x84 when it knew, this is the race guard). result: APPLIED (the window state was updated), BUSY or BAD
 * (mode > 2): nothing changed. store = write the stored setting (stored_off says which: OFF writes woff = 1, ON erases it); mode 2 never
 * stores. cancel_poll = call the poll hook with false (a batch started from the page is cancelled, the gate loses the web_poll permit). */
typedef enum { CN_WEB_OWN_APPLIED = 0, CN_WEB_OWN_BUSY, CN_WEB_OWN_BAD } cn_web_owner_res_t;
typedef struct { cn_web_owner_res_t res; bool store, stored_off, cancel_poll; } cn_web_owner_result_t;
cn_web_owner_result_t cn_web_owner_apply(cn_webwin_t *w, uint32_t now, uint8_t mode, bool busy);
/* the car counts as awake: the core says so (car_awake: the adapter state, which follows the silent-bus V12 rule when that is
 * built), it polls, the gate is open or foreign traffic >= CN_OTA_BUS_ACTIVE_FPS. 2026-12-14 (10r): a 12 V level never counts (the locked car rests at 13.2 V). */
bool cn_web_car_awake(const cn_ota_env_t *e);
/* 10r (F3): the car counts as awake for the RADIO (the Wi-Fi window, its park hold, the status text) ONLY: cn_web_car_awake OR "DC/DC on" by the lock gate
 * (valid 12 V reading, a car seen since boot, lock gate open = 12 V at or above 14.0 V for 2 s, no fall latch; closed with no reading). It is NOT a permit:
 * every request guard (409 car_asleep) keeps cn_web_car_awake and every request still passes the lock gate. */
bool cn_web_car_awake_radio(const cn_ota_env_t *e);
/* V12 valid, >= 6 V (a car battery) and below 12.0 V (CN_OTA_V12_ABORT_MV = the core's undervoltage level): the AP goes down */
bool cn_web_v12_low(const cn_ota_env_t *e);
/* seconds left of the park hold (0 when the AP is not ON; UINT32_MAX while the car is awake: no countdown) */
uint32_t cn_webwin_park_left_s(const cn_webwin_t *w, uint32_t now);
/* owner WPA2 passphrase: len 0 (open AP) or CN_WEB_PSK_MIN .. CN_WEB_PSK_MAX bytes of printable ASCII (0x20 .. 0x7E) */
bool cn_web_psk_valid(const char *s, size_t len);
/* raw update interlock: 0 = the car is parked, else the CN_OTA_ERR_* code. commit = true (before the upload, before the boot
 * switch, before the restart): cn_ota_interlock_commit (core asleep, bus quiet >= 30 s, nothing awake, V12 not running and
 * >= 12.2 V with a car). commit = false (every received block): cn_ota_interlock_session (bus activity, a waking car,
 * V12 >= 13 V or < 12.0 V abort it). */
uint16_t cn_web_raw_interlock(const cn_ota_env_t *e, bool commit);

/* ---------------------------------------------------------------- request authorisation (HTTP status or 0) */
typedef struct {
    const char *method;                     /* "GET", "POST", "PUT" */
    const char *path;                       /* without the query */
    const char *query;                      /* after '?', may be NULL */
    const char *host;                       /* Host: header or NULL */
    const char *origin;                     /* Origin: header or NULL */
    const char *referer;                    /* Referer: header or NULL */
    const char *token;                      /* X-CN-Token: header or NULL */
    const char *ctype;                      /* Content-Type: or NULL */
    bool has_clen;
    uint32_t clen;
    const char *body;                       /* small request body (POST /api/wifi/psk only), may be NULL */
    size_t body_len;
} cn_web_req_t;
/* 0 = ok, else: 403 bad Host / Origin / Referer / token, 401 token missing (need_token), 423 window not open or locked, 405 ... */
int cn_web_authorize(cn_webwin_t *w, const cn_web_req_t *rq, bool need_token, uint32_t now);

/* ---------------------------------------------------------------- debug log (switchable, RAM only, scrubbed) */
#define CN_WL_SLOTS      64u
#define CN_WL_TEXT       112u
#define CN_WL_OFF        0u
#define CN_WL_ERROR      1u
#define CN_WL_WARN       2u
#define CN_WL_INFO       3u
#define CN_WL_DEBUG      4u
#define CN_WL_CAT_CORE   0u
#define CN_WL_CAT_BLE    1u
#define CN_WL_CAT_OTA    2u
#define CN_WL_CAT_WEB    3u
#define CN_WL_CAT_HAL    4u
#define CN_WL_CAT_CAN    5u
#define CN_WL_CAT_OTHER  6u
#define CN_WL_CATS       7u
#define CN_WL_SECRETS    3u

typedef struct {
    uint32_t seq, ms;
    uint8_t level, cat;
    char text[CN_WL_TEXT];
} cn_wl_slot_t;

typedef struct {
    uint8_t level;                          /* capture AND display level: OFF = quiet (the default after every boot) */
    uint8_t cats;                           /* bit per category, all on by default */
    uint32_t next_seq;                      /* sequence of the next line (first line = 1) */
    uint32_t first_seq;                     /* lines below it were cleared */
    uint32_t dlog_next;                     /* absolute index of the next core debug-log (cn_dlog) entry to pull */
    uint32_t dropped;                       /* lines refused by the level / category switches (diagnostics) */
    char secret[CN_WL_SECRETS][CN_WEB_PSK_MAX + 1u];      /* token, window passphrase, owner passphrase (permanent mode) */
    cn_wl_slot_t s[CN_WL_SLOTS];
} cn_weblog_t;

void cn_weblog_init(cn_weblog_t *l);                            /* quiet: level OFF, every category on, ring empty */
void cn_weblog_set_level(cn_weblog_t *l, uint8_t level);
void cn_weblog_set_cat(cn_weblog_t *l, uint8_t cat, bool on);
void cn_weblog_set_secret(cn_weblog_t *l, uint8_t idx, const char *s);   /* exact strings that must never be shown */
/* in-place scrub of one line: registered secrets, 16+ hex digit runs (keys, tokens, hashes), the value after
 * key/token/passkey/password/psk/secret/pin = or : . Returns the new length. */
size_t cn_weblog_scrub(const cn_weblog_t *l, char *s, size_t cap);
/* add a line (captured only when level != OFF, line level <= level and its category is on); scrubbed on the way in */
bool cn_weblog_add(cn_weblog_t *l, uint32_t ms, uint8_t level, uint8_t cat, const char *text);
/* an ESP_LOG line "I (123) tag: text" (colour codes allowed): level and category from the line and its tag */
bool cn_weblog_add_esp(cn_weblog_t *l, uint32_t ms, const char *line);
uint8_t cn_weblog_cat_from_tag(const char *tag);
const char *cn_weblog_cat_name(uint8_t cat);
const char *cn_weblog_level_name(uint8_t level);
int cn_weblog_level_from_name(const char *name);                /* -1 unknown */
int cn_weblog_cat_from_name(const char *name);
void cn_weblog_clear(cn_weblog_t *l);                           /* RAM ring only; the RTC debug log is never touched */

typedef struct {                                                /* one entry of the core debug log (cn_dlog), as plain data */
    uint32_t ms, arg;
    uint16_t boot;
    uint8_t ev;
    char name[24];
} cn_web_dlogent_t;
typedef struct {
    void *ctx;
    uint32_t (*written)(void *ctx);                             /* entries ever written (absolute counter) */
    bool (*get)(void *ctx, uint32_t abs_idx, cn_web_dlogent_t *out);   /* false if overwritten / unknown */
} cn_web_dlog_src_t;
/* pull the new core debug-log entries into the ring (always kept, level / category switches apply when displayed) */
void cn_weblog_pull_dlog(cn_weblog_t *l, const cn_web_dlog_src_t *src);
/* text of the lines with seq >= since that pass the switches: "seq ms L cat text\n". *next = what to ask for next. */
size_t cn_weblog_read(const cn_weblog_t *l, uint32_t since, char *out, size_t cap, uint32_t *next);

/* ---------------------------------------------------------------- snapshot of the adapter (posted by the owner task) */
/* 2026-12-10h: the cell check (the poller's pass, GET /api/cells) and the fault-code read (GET /api/dtc). state: 0 idle, 1 running, 2 done, 3 failed, 4 stopped (cells only, 2026-12-10l).
 * source: 0 none, 1 web, 2 BLE (who asked). mv: 0xFFFF = not read. */
#define CN_WEB_CELLS_MAX CN_CELL_MAX
#define CN_WEB_DTC_MAX 31u                  /* records kept (3 + 4 x 31 = 127 bytes, the ISO-TP payload limit) */
typedef struct {
    uint8_t state, source, count, attempted;
    bool complete, have;                    /* have: a pass exists (mv / attempted / t_ms are valid) */
    uint32_t t_ms;                          /* adapter clock when the first cell of the pass was read */
    uint16_t mv[CN_WEB_CELLS_MAX];
} cn_web_cells_t;
typedef struct {
    uint8_t state, source, ecu, nrc, n;     /* n = records in rec[]; nrc 0 with state failed = no answer */
    bool more;                              /* 2026-12-10i: the ECU has more records than rec[] holds */
    uint16_t total;                         /* records the ECU announced */
    uint32_t t_ms;                          /* adapter clock when the read ended */
    uint8_t rec[4u * CN_WEB_DTC_MAX];       /* DTC[3] + status byte, as in the 0x59 02 0C answer */
} cn_web_dtc_t;

typedef struct {
    cn_sigstore_t sig;                      /* copy of the signal store (cn_codec) */
    uint32_t now_ms;                        /* adapter uptime clock of the snapshot */
    uint8_t poll_profile;                   /* 0 OFF, 1 DASHBOARD, 2 DRIVING, 3 CHARGING */
    bool mock;                              /* mock-CAN build: values come from the mock bus */
    bool bus_read;                          /* can_link says frames are being read (listening with traffic, or polling) */
    uint8_t can_link, car_state, adapter_state;
    uint16_t v12_mv;
    bool v12_valid;
    uint8_t lock_gate;                      /* 10r: 0 = the car_locked_or_sleeping gate is open, 1 = 12 V low, 2 = 12 V fell / not recovered, 3 = no 12 V reading (adapter.car then reads "locked/asleep (12 V low)" / "no 12 V reading") */
    uint16_t bus_fps;
    uint32_t bus_quiet_ms;
    uint32_t uptime_s;
    uint16_t last_error;
    uint8_t reset_reason, wake_cause;
    uint8_t reset_raw;                      /* 2026-12-10i: esp_reset_reason() raw (ESP-IDF numbers: 1 power-on, 3 software, 4 panic, 5 int WDT, 6 task WDT, 8 deep sleep); 0 in the mock */
    uint32_t sleep_why;                     /* 2026-12-10i: why the deep sleep before this boot was entered (see WIRE.md); 0 = none */
    uint32_t fw_version, board_id, min_version;
    char fw_str[33];
    char slot[16];
    bool pending_verify;
    bool tx_built;                          /* fw-info TX_BUILT of this image (the page shows "TX built: no") */
    bool ota_allowed;                       /* the OTA window can open in this build / mode (false: owner-accepted pins) */
    uint8_t ota_state;                      /* cn_ota_state_t */
    uint16_t ota_last_err;
    bool ota_window_open;
    uint32_t ota_window_left_s;
    /* Bluetooth pairing state (ble_gatt_get_state, 2026-12-09); ble_valid false = not filled (status shows "ble":null) */
    bool ble_valid;
    bool ble_bonded, ble_window_open, ble_blocked, ble_advertising, ble_connected, ble_secure;
    uint8_t ble_fails, ble_gen;
    uint8_t ble_release;                    /* 0 none, 1 pending, 2 done, 3 failed */
    uint16_t ble_window_left_s, ble_refused;
    bool ble_replace_open;                  /* 2026-12-09d: the replace window exists (a new central may take the bond over) */
    uint16_t ble_connects, ble_conn_failed, ble_disconnects, ble_short_links, ble_last_disc_reason, ble_last_conn_status;   /* 2026-12-10i: link diagnostics */
    uint16_t ble_conn_itvl, ble_conn_latency, ble_conn_timeout;
    uint32_t ble_last_link_ms, ble_adv_age_s;
    uint16_t ble_ctl_n84, ble_ctl_n83;       /* 10v: Control writes refused by the parser (0x84 wrong state, 0x83 spacing) since boot, and the last 0x84 in words */
    char ble_ctl_last[64];
    uint16_t ble_replace_left_s, ble_replaced;   /* seconds left; replacements since boot */
    /* 2026-12-10h (web EV parity): the running batch, the last cell check and the last fault-code read, copied by the owner task */
    bool batch_running;                     /* a batch of reads is requested / running (poll_profile != 0) */
    uint32_t batch_left_ms;                 /* until the 15 s batch cap (0 when none runs) */
    cn_web_cells_t cells;
    cn_web_dtc_t dtc;
} cn_web_in_t;

/* ---------------------------------------------------------------- JSON */
/* /api/values: the SAME signal list as the Android app's dashboard (SignalCatalogue.kt, VehicleDataStore.kt): every catalogue
 * signal with its label, unit, decimals, text (raw / divisor, fixed decimals), freshness (fresh | stale | invalid | unavailable,
 * stale after max(3 x interval, 12 s), CELL_COUNT 600 s as the app models it), age, source, enum label. When the bus is not read
 * (in->bus_read false) EVERY bus-derived signal is "no_data" with no number, whatever the store holds (never stale numbers as live);
 * V12_ADAPTER (0x0F) is the adapter's own ADC measurement, not read from the bus, and keeps the normal rules.
 * Returns the length, or 0 if cap is too small. */
size_t cn_web_values_json(const cn_web_in_t *in, uint32_t now_ms, char *out, size_t cap);
size_t cn_web_status_json(const cn_webwin_t *w, const cn_web_in_t *in, uint32_t now_ms, char *out, size_t cap);
const char *cn_web_can_link_name(uint8_t v);
const char *cn_web_adapter_state_name(uint8_t v);
const char *cn_web_car_state_name(uint8_t v);
/* 2026-12-10h: GET /api/cells and GET /api/dtc (shapes in web-ev-parity-spec-2026-12-10.md). Return the length, or 0 if cap is too small. */
size_t cn_web_cells_json(const cn_web_in_t *in, uint32_t now_ms, char *out, size_t cap);
size_t cn_web_dtc_json(const cn_web_in_t *in, uint32_t now_ms, char *out, size_t cap);

/* error code -> short name / HTTP status; the refusal codes are the BLE ones (OTA_PROTOCOL.md section 9) */
const char *cn_web_err_name(uint16_t code);
int cn_web_err_http(uint16_t code);

/* BLE side of WIFI_ON: the RESP (16 bytes, op 6) and the credentials notification (29 bytes) */
void cn_web_wifi_resp(uint16_t err, uint8_t state, uint8_t out[CN_OTA_RESP_LEN]);
void cn_web_wifi_notify(const cn_webwin_t *w, uint32_t now, uint8_t out[CN_WEB_N_WIFI_LEN]);

/* ---------------------------------------------------------------- upload adapter: PUT body -> cn_ota messages */
/* Body layout: header (128) | signature (64) | image (image_len). The .cnota file has the signature LAST; the page moves it to the
 * front (a BEGIN needs header and signature together, OTA_PROTOCOL.md 5.1). Content-Length must be exactly 192 + image_len. */
typedef struct {
    void *ctx;
    int (*ctl)(void *ctx, const uint8_t *b, size_t n);      /* post a Control message (BEGIN, FINISH, ABORT) to cn_ota; 0 = queued */
    int (*data)(void *ctx, const uint8_t *b, size_t n);     /* post a Data chunk to cn_ota */
} cn_web_up_io_t;
typedef enum { CN_UP_IDLE = 0, CN_UP_HDR, CN_UP_BEGIN_WAIT, CN_UP_SEND, CN_UP_FINISH_WAIT, CN_UP_DONE, CN_UP_FAIL } cn_up_state_t;
#define CN_UP_E_NONE        0
#define CN_UP_E_LENGTH      0x0201u     /* Content-Length / header image_len inconsistent (HTTP 400) */
#define CN_UP_E_TOOBIG      0x0202u     /* Content-Length above the slot + 192 (HTTP 413) */
#define CN_UP_E_SESSION     0x0203u     /* a session already exists (BLE) or resumes: the web upload never resumes */
#define CN_UP_E_IO          0x0204u     /* the OTA task queue refused the message */
typedef struct {
    cn_web_up_io_t io;
    cn_up_state_t st;
    uint16_t err;                           /* CN_OTA_ERR_* / CN_UP_E_* of the failure */
    uint32_t clen, got;                     /* Content-Length, body bytes consumed */
    uint8_t hdr[CN_WEB_UP_PREFIX];
    uint32_t image_len, sent, acked;        /* image bytes handed to cn_ota / acknowledged by it */
    uint16_t seq, chunk_max, window;
    uint8_t chunk[CN_OTA_CHUNK_PREFIX + CN_OTA_CHUNK_MAX];
    uint16_t fill;
    bool began;                             /* BEGIN accepted: a failure then sends ABORT */
    bool begin_pend, finish_pend;           /* BEGIN / FINISH built but the OTA task queue refused it: retried by the next feed/tick */
    bool abort_sent;
    bool ever_began;                        /* a cn_ota session was opened by this upload (the window then closes at its end) */
    uint32_t start_ms, last_ms;
} cn_web_up_t;
/* 0 or CN_UP_E_LENGTH / CN_UP_E_TOOBIG (Content-Length missing or short is LENGTH, above CN_WEB_UP_MAX is TOOBIG) */
uint16_t cn_web_up_start(cn_web_up_t *u, const cn_web_up_io_t *io, bool has_clen, uint32_t clen, uint32_t now);
/* feed body bytes. *used = bytes consumed (less than n while waiting for cn_ota). Returns the state. */
cn_up_state_t cn_web_up_feed(cn_web_up_t *u, const uint8_t *p, size_t n, size_t *used, uint32_t now);
void cn_web_up_on_notify(cn_web_up_t *u, const uint8_t *b, size_t n, uint32_t now);   /* RESP / ACK / NAK / EVENT of cn_ota */
void cn_web_up_tick(cn_web_up_t *u, uint32_t now);                                   /* idle 60 s / total 10 min; retries queued sends */
void cn_web_up_abort(cn_web_up_t *u, uint16_t err);                                  /* connection lost, window closed */
bool cn_web_up_waiting(const cn_web_up_t *u);                                        /* waiting for a notification */
/* result of the upload: HTTP status (200 on DONE, else the refusal's status) and the JSON body {"ok","code","name"} */
int cn_web_up_http(const cn_web_up_t *u);
size_t cn_web_up_json(const cn_web_up_t *u, char *buf, size_t cap);

/* ---------------------------------------------------------------- dispatcher (everything except the streaming upload) */
typedef struct {
    int status;
    const char *ctype;                      /* "text/html; charset=utf-8", ... */
    const char *body;                       /* static page or the caller's buffer */
    size_t len;
    bool attachment;                        /* Content-Disposition: attachment; filename=fname (NULL: "carnav-log.txt") */
    const char *fname;
    char x_next[16];                        /* X-CN-Next: value (log tail), empty = none */
} cn_web_resp_t;

#define CN_WEB_POLL_MIN_MS 2000u                            /* server side rate limit of POST /api/poll */
#define CN_WEB_CELLS_MIN_MS 2000u                           /* POST /api/cells/check (2026-12-10h; the BLE 0x03 limit) */
#define CN_WEB_DTC_MIN_MS 5000u                             /* POST /api/dtc (the BLE 0x04 limit) */
/* the on_poll modes: Stop, Start DASHBOARD (Car, Battery), Start CHARGING (Charge). The page chooses by ?p=dash / ?p=chg, nothing else. */
#define CN_WEB_POLL_STOP 0u
#define CN_WEB_POLL_DASH 1u
#define CN_WEB_POLL_CHG 2u
/* the on_job kinds and the refusals the glue can answer (0 = queued) */
#define CN_WEB_JOB_CELLS 1u
#define CN_WEB_JOB_CANCEL 3u                                /* kind of the cancel call of the glue (on_cancel): stops the web job, never starts or sends anything */
#define CN_WEB_JOB_DTC 2u
#define CN_WEB_JOB_BUSY 1
#define CN_WEB_JOB_NO_POLLER 2
#define CN_WEB_JOB_OTA 3

typedef struct {
    cn_webwin_t win;
    cn_weblog_t log;
    cn_web_in_t in;                         /* latest snapshot (the glue copies it in under the lock) */
    bool have_in;
    const cn_web_dlog_src_t *dlog;
    uint8_t log_max;                        /* highest level the build can emit (CONFIG_LOG_MAXIMUM_LEVEL): shown on the log page */
    void *ctx;
    void (*on_level)(void *ctx, uint8_t level);             /* glue: esp_log_level_set; level change is RAM only */
    int (*ota_ctl)(void *ctx, uint8_t op);                  /* glue: post FINISH-less control (REBOOT) to cn_ota; 0 = queued */
    /* permanent mode: store the owner passphrase (already validated, len 0 = open AP) and restart the AP with it; 0 = stored */
    int (*on_psk)(void *ctx, const char *psk, size_t len);
    int (*on_release_bond)(void *ctx);                      /* glue: release the BLE bond (permanent mode only; open or protected AP, policy 2026-12-09); 0 = done */
    /* POST /api/poll (start = true: ONE batch of read-only reads of all values) / POST /api/poll/stop (false: cancel). The page asks every
     * 2.5 s while Start is on; a start within CN_WEB_POLL_MIN_MS of the previous one is answered busy and NOT forwarded. The glue only
     * hands the request to the core mailbox; the web code has no CAN path. */
    void (*on_poll)(void *ctx, uint8_t mode);               /* CN_WEB_POLL_STOP / _DASH / _CHG */
    uint32_t last_poll_ms;                                  /* time of the last forwarded start */
    bool have_poll;
    /* 2026-12-10h: POST /api/cells/check and POST /api/dtc?ecu=0|1|2. The route checks its enum-only input and the car state, rate limits (2 s / 5 s)
     * and forwards (kind, ecu 0..2 or 0): the glue leaves a flag for the owner task, which starts the existing gated poller job. Returns 0 = queued,
     * else CN_WEB_JOB_BUSY / _NO_POLLER / _OTA. No web input is an id, a DID, a length or a byte. */
    int (*on_job)(void *ctx, uint8_t kind, uint8_t ecu);
    /* 2026-12-10l: POST /api/job/cancel (no body, no query): stop the running / queued web job (cell check or fault-code read). Always allowed (it only
     * stops work: no car-state rule, no rate limit); it also forgets the rate limit of the two start routes so a new read can follow at once. */
    void (*on_cancel)(void *ctx);
    uint32_t last_cells_ms, last_dtc_ms;
    bool have_cells, have_dtc;
    /* the environment of the car as the OTA interlocks see it (the glue refreshes it before every request): the new endpoints (poll chg, cells,
     * dtc) are refused unless cn_web_car_awake(&env). Owner decision 2026-12-10; not set = not awake. */
    cn_ota_env_t env;
    bool have_env;
} cn_web_t;

void cn_web_init(cn_web_t *w);
bool cn_web_is_upload(const cn_web_req_t *rq);              /* PUT /api/ota/upload: streamed by the glue (cn_web_up_*) */
/* gate of the streamed upload: 0 or the HTTP status (403 / 401 / 423 as cn_web_authorize with a token, 405, 415 not
 * application/octet-stream, 411 no Content-Length, 413 above slot + 192, 400 shorter than 192 + 64) */
int cn_web_upload_check(cn_web_t *w, const cn_web_req_t *rq, uint32_t now);
/* permanent mode: POST /update = a raw application image, streamed by the glue into the inactive OTA slot (no signature: owner
 * decision 2026-12-03; image checksum, size, magic and the bootloader rollback net stay). 0 or the HTTP status: 404 not the
 * permanent mode, 403 / 423 as cn_web_authorize (no token), 405 not POST, 415 not application/octet-stream, 411 no Content-Length,
 * 413 above one slot, 400 below CN_WEB_RAW_MIN_IMAGE, 409 the car is not parked (*why = the code of cn_web_raw_interlock). */
bool cn_web_is_raw_update(const cn_web_req_t *rq);
int cn_web_raw_update_check(cn_web_t *w, const cn_web_req_t *rq, const cn_ota_env_t *env, uint32_t now, uint16_t *why);
/* routes every other request; buf of cap >= CN_WEB_RESP_MAX receives dynamic bodies. Authorises first (Host / Origin / token). */
void cn_web_handle(cn_web_t *w, const cn_web_req_t *rq, char *buf, size_t cap, uint32_t now, cn_web_resp_t *rs);

/* the embedded page (no external resource; CSP default-src 'none', script/style/connect 'self') */
extern const char cn_web_html[];
extern const char cn_web_js[];
extern const char cn_web_css[];
#define CN_WEB_CSP "default-src 'none'; script-src 'self'; style-src 'self'; connect-src 'self'; img-src 'self'; base-uri 'none'; form-action 'none'; frame-ancestors 'none'"

#endif
