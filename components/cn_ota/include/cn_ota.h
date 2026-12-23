/* SPDX-License-Identifier: Apache-2.0
 * Portable OTA core of the CarNav adapter (OTA_PROTOCOL.md CONTRACT v3, OTA_DESIGN.md).
 *
 * NO ESP-IDF, FreeRTOS, NimBLE or CAN-side dependency: this module never sees a CAN frame and cannot reach the CAN transmit
 * path (scripts/check_ota.sh enforces it). It parses and validates the signed package header, verifies the Ed25519
 * signature, runs the session state machine, reassembles chunks into an abstract flash writer, hashes the image, finds the
 * image's fw-info record, and makes the interlock, anti-rollback and self-test decisions. The ESP-IDF glue
 * (main/ota_glue.c) supplies the flash writer (esp_ota_*), the notification sink and the environment snapshot.
 *
 * Single owner: every cn_ota_* call that takes a non-const cn_ota_t must come from ONE task (the OTA task on target).
 *
 * The one and only path to "activate" (cn_ota_flash_t.activate) is FINISH (do_finish), which runs only after the session
 * interlocks passed for the environment of that command (CONTRACT v3), the signature was verified at BEGIN (sig_ok), the
 * SHA-256 of all image_len bytes matched AND the fw-info record matched the header. REBOOT (and the delayed restart it
 * schedules) also needs the session interlocks (CONTRACT v3). */
#ifndef CN_OTA_H
#define CN_OTA_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#include "cn_sha2.h"

/* ---------------------------------------------------------------- format (OTA_PROTOCOL.md section 2) */
#define CN_OTA_HDR_LEN          128u
#define CN_OTA_SIG_LEN          64u
#define CN_OTA_BEGIN_LEN        (1u + CN_OTA_HDR_LEN + CN_OTA_SIG_LEN)    /* 193 */
#define CN_OTA_FORMAT_VERSION   1u
#define CN_OTA_SIG_ALG_ED25519  1u
#define CN_OTA_FLAG_TX_ENABLED  0x01u
#define CN_OTA_FLAG_MOCK        0x02u
#define CN_OTA_FLAGS_KNOWN      0x03u
#define CN_OTA_FWINFO_LEN       64u
#define CN_OTA_FWINFO_MAGIC_LEN 16u
#define CN_OTA_FWI_TX_BUILT     0x01u
#define CN_OTA_FWI_MOCK         0x02u
#define CN_OTA_IMAGE_MIN        CN_OTA_FWINFO_LEN
#define CN_OTA_SLOT_SIZE        0x100000u                                 /* partitions.csv: ota_0 / ota_1 = 1 MB */
#define CN_OTA_KEY_SLOTS        2u
#define CN_OTA_TEST_KEY_ID_MIN  0xF0u                                     /* 0xF0..0xFF: public test keys only */

#define CN_OTA_BOARD_WICAN_S3_V300 1u
#define CN_OTA_BOARD_WICAN_PRO_S3  2u
#define CN_OTA_BOARD_WICAN_C3      3u

/* ---------------------------------------------------------------- transport (section 3, 4, 8) */
#define CN_OTA_MIN_MTU          196u                                      /* BEGIN = 193 bytes in one write */
#define CN_OTA_CHUNK_PREFIX     10u                                       /* seq u16, offset u32, crc32 u32 */
#define CN_OTA_CHUNK_MAX        234u                                      /* largest chunk payload: MTU 247: 244 - 10 */
#define CN_OTA_CHUNK_MIN_SESSION (CN_OTA_MIN_MTU - 3u - CN_OTA_CHUNK_PREFIX)  /* 183: smallest session chunk_max (MTU 196) */
#define CN_OTA_ATT_MAX_PAYLOAD  244u                                      /* min(MTU - 3, 244): ATT payload cap */
#define CN_OTA_ACK_BYTES        4096u
#define CN_OTA_WINDOW_BYTES     8192u
#define CN_OTA_NAK_HOLDOFF_MS   500u
#define CN_OTA_INFO_LEN         28u
#define CN_OTA_RESP_LEN         16u
#define CN_OTA_ACK_LEN          8u
#define CN_OTA_NAK_LEN          10u
#define CN_OTA_STATUS_LEN       (1u + CN_OTA_INFO_LEN)
#define CN_OTA_STATUS_MIN_MTU   (CN_OTA_STATUS_LEN + 3u)                  /* 32: below it STATUS is answered RESP 0x0108 */
#define CN_OTA_EVENT_LEN        8u

#define CN_OTA_OP_BEGIN   0x01u
#define CN_OTA_OP_STATUS  0x02u
#define CN_OTA_OP_ABORT   0x03u
#define CN_OTA_OP_FINISH  0x04u
#define CN_OTA_OP_REBOOT  0x05u
#define CN_OTA_OP_WIFI_ON 0x06u   /* CONTRACT v4: NOT a cn_ota command (the glue answers it, OTA_PROTOCOL.md 5.6); only its length is checked here */

#define CN_OTA_N_RESP   0x81u
#define CN_OTA_N_ACK    0x82u
#define CN_OTA_N_NAK    0x83u
#define CN_OTA_N_STATUS 0x84u
#define CN_OTA_N_EVENT  0x85u

/* Info flags (section 4.1) */
#define CN_OTA_IF_WINDOW_OPEN    0x01u
#define CN_OTA_IF_SESSION        0x02u
#define CN_OTA_IF_PENDING_VERIFY 0x04u
#define CN_OTA_IF_KEYS           0x08u
#define CN_OTA_IF_INTERLOCK_OK   0x10u
#define CN_OTA_IF_MOCK           0x20u

/* ---------------------------------------------------------------- interlocks and timeouts (section 7; OTA_DESIGN.md) */
#define CN_OTA_WINDOW_MS          (15u * 60u * 1000u)    /* local OTA window */
#define CN_OTA_SESSION_MAX_MS     (10u * 60u * 1000u)    /* total session time from BEGIN */
#define CN_OTA_IDLE_MS            60000u                 /* no accepted chunk / command (also the resume limit) */
#define CN_OTA_BUS_QUIET_MS       30000u                 /* BEGIN needs this long without a foreign frame */
#define CN_OTA_BUS_ACTIVE_FPS     2u                     /* >= this many foreign frames in the last 1 s = bus active */
#define CN_OTA_V12_RUNNING_MV     13000u                 /* >= : DC/DC on, car running or charging. 2026-12-14 (10r): NO LONGER a "car awake" evidence anywhere (cn_web_car_awake): the locked ID.3 rests at 13.2 V,
                                                            above this level (that is why C5 passed the guard). Kept for the OTA interlock text / its mutation check only. */
#define CN_OTA_V12_MIN_MV         12000u                 /* below (and >= NOCAR): BEGIN / FINISH / REBOOT refused 0x0105.
                                                            2026-12-04: = the safety core's undervoltage sleep level (12.0 V), no margin on top (was +200 mV = 12.2 V):
                                                            the ID.3's Li-ion 12 V sits at 12.06..12.7 V asleep and the 12.2 V floor refused
                                                            the upload and the restart. The 'car running' limit (>= 13 V) and the 'car asleep / bus quiet'
                                                            requirement are gone: only an adapter that is polling / transmitting blocks an update. */
#define CN_OTA_V12_ABORT_MV       12000u                 /* v3.1: a running session is aborted below this (= the core's
                                                            undervoltage level: the core may sleep again at once) */
#define CN_OTA_V12_NOCAR_MV       6000u                  /* below: no car battery attached (bench, USB power), unless a car
                                                            was seen since boot (cn_ota_env_t.car_seen, CONTRACT v3) */
#define CN_OTA_SELFTEST_MIN_MS    60000u                 /* the new image must run healthy this long ... */
#define CN_OTA_SELFTEST_DEADLINE_MS 180000u              /* ... and pass before this uptime, else rollback */
#define CN_OTA_SELFTEST_MIN_LOOPS 500u                   /* owner-task iterations (100 ms each, watchdog fed) */
#define CN_OTA_SELFTEST_ADV_MS    30000u                 /* BLE advertising this long (or one secure bonded link) */
#define CN_OTA_REBOOT_DELAY_MS    500u
#define CN_OTA_GESTURE_POR_COUNT  2u                     /* power-on resets in a row (each < 60 s) that open the window */

/* ---------------------------------------------------------------- error codes (section 9) */
#define CN_OTA_OK                    0x0000u
#define CN_OTA_ERR_WINDOW_CLOSED     0x0101u
#define CN_OTA_ERR_LINK_NOT_SECURE   0x0102u
#define CN_OTA_ERR_BUS_ACTIVE        0x0103u
#define CN_OTA_ERR_V12_RUNNING       0x0104u
#define CN_OTA_ERR_V12_LOW           0x0105u
#define CN_OTA_ERR_BUSY              0x0106u
#define CN_OTA_ERR_NO_KEYS           0x0107u
#define CN_OTA_ERR_BAD_LENGTH        0x0108u
#define CN_OTA_ERR_HDR_MAGIC         0x0110u
#define CN_OTA_ERR_HDR_FORMAT        0x0111u
#define CN_OTA_ERR_HDR_BOARD         0x0112u
#define CN_OTA_ERR_HDR_SIZE          0x0113u
#define CN_OTA_ERR_HDR_FIELDS        0x0114u
#define CN_OTA_ERR_TX_ENABLED        0x0115u
#define CN_OTA_ERR_MOCK_MISMATCH     0x0116u    /* round 3 L5: header MOCK flag differs from this build (mock image on a real
                                                   device or real image on a mock device) */
#define CN_OTA_ERR_DOWNGRADE         0x0117u
#define CN_OTA_ERR_KEY_UNKNOWN       0x0118u
#define CN_OTA_ERR_SIGNATURE         0x0119u
#define CN_OTA_ERR_CHUNK_GAP         0x0120u
#define CN_OTA_ERR_CHUNK_CRC         0x0121u
#define CN_OTA_ERR_CHUNK_SEQ         0x0122u
#define CN_OTA_ERR_CHUNK_OVERSIZE    0x0123u
#define CN_OTA_ERR_CHUNK_LEN         0x0124u
#define CN_OTA_ERR_INCOMPLETE        0x0130u
#define CN_OTA_ERR_HASH              0x0131u
#define CN_OTA_ERR_FWINFO            0x0132u
#define CN_OTA_ERR_FLASH             0x0133u
#define CN_OTA_ERR_TIMEOUT_IDLE      0x0140u
#define CN_OTA_ERR_TIMEOUT_TOTAL     0x0141u
#define CN_OTA_ERR_ABORTED           0x0142u
#define CN_OTA_ERR_BAD_OPCODE        0x0150u
#define CN_OTA_ERR_BAD_STATE         0x0151u

/* ATT application errors returned synchronously by the BLE glue (section 3.1) */
#define CN_OTA_ATT_MALFORMED      0x80u
#define CN_OTA_ATT_NOT_SUBSCRIBED 0x81u
#define CN_OTA_ATT_BUSY           0x82u

typedef enum {
    CN_OTA_ST_DISABLED = 0,
    CN_OTA_ST_IDLE = 1,
    CN_OTA_ST_RECEIVING = 2,
    CN_OTA_ST_PAUSED = 3,
    CN_OTA_ST_VERIFYING = 4,
    CN_OTA_ST_READY = 5
} cn_ota_state_t;

typedef struct {
    uint8_t key_id;                 /* 0 = empty slot */
    uint8_t pub[32];                /* Ed25519 public key */
} cn_ota_key_t;

/* parsed header (section 2.1) */
typedef struct {
    uint16_t format_version, header_len;
    uint32_t board_id, fw_version, image_len, flags;
    uint8_t key_id, sig_alg;
    uint16_t reserved0;
    uint8_t sha256[32];
    char version_str[32];
} cn_ota_hdr_t;

/* parsed fw-info record (section 2.4) */
typedef struct {
    uint32_t board_id, fw_version, flags, reserved;
    char version_str[32];
} cn_ota_fwinfo_t;

/* Environment snapshot (taken from the safety core by the owner task, read by the OTA task). */
typedef struct {
    bool link_connected;            /* a central is connected */
    bool link_secure;               /* ... and it is the secure bonded link (ble_gatt_link_secure) */
    bool core_asleep;               /* safety core state LISTEN_ONLY_ASLEEP */
    bool car_awake;                 /* safety core state CAR_AWAKE_PASSIVE / ACTIVE_POLLING / CHARGING_POLLING */
    bool gate_open;                 /* TX gate open (never during OTA) */
    bool polling;                   /* a poll profile is running */
    uint32_t bus_quiet_ms;          /* ms since the last foreign CAN frame (or since boot if none) */
    uint16_t bus_rate_1s;           /* foreign frames in the last second */
    bool v12_valid;                 /* false: no reading / ADC fault */
    uint16_t v12_mv;
    bool lock_gate;                 /* 10r: the car_locked_or_sleeping gate is closed (cn_lockgate.h): the web refuses every request for car data (409 car_locked_or_sleeping) */
    bool car_seen;                  /* since boot: any CAN frame, or a valid V12 >= CN_OTA_V12_NOCAR_MV (latched). Then an
                                       invalid / < 6 V reading is NOT "no car" any more: 0x0105 (CONTRACT v3) */
} cn_ota_env_t;

/* Abstract flash writer (esp_ota_* on target, a fake in the host tests). Every hook returns 0 on success. */
typedef struct {
    void *ctx;
    int (*begin)(void *ctx, uint32_t image_len);                                /* open the INACTIVE slot */
    int (*write)(void *ctx, uint32_t offset, const uint8_t *d, size_t n);       /* sequential, offset == bytes so far */
    int (*finish)(void *ctx);                                                   /* close + validate the image */
    int (*activate)(void *ctx);                                                 /* make it the boot image (otadata) */
    void (*abort)(void *ctx);                                                   /* discard the inactive slot */
} cn_ota_flash_t;

typedef struct {
    const cn_ota_key_t *keys;       /* CN_OTA_KEY_SLOTS entries (production: cn_ota_prod_keys) */
    uint32_t board_id;
    uint32_t running_version;       /* fw-info version of the running image */
    uint32_t min_version;           /* anti-rollback floor (NVS) */
    bool pending_verify;            /* the running image is on trial */
    bool mock_build;
    cn_ota_flash_t flash;
    void (*notify)(void *ctx, const uint8_t *b, size_t n);   /* Control notifications */
    void *notify_ctx;
} cn_ota_cfg_t;

typedef struct {
    cn_ota_cfg_t cfg;
    cn_ota_state_t state;
    bool window_open;
    uint32_t window_end_ms;
    uint16_t last_err;
    uint8_t begin_msg[CN_OTA_HDR_LEN + CN_OTA_SIG_LEN];        /* header + signature of the session (resume compare) */
    cn_ota_hdr_t hdr;
    bool sig_ok;                                               /* signature verified for THIS session */
    bool flash_open;
    uint32_t next_offset;
    uint16_t next_seq;
    uint16_t chunk_max;                                        /* of this session: cn_ota_chunk_max(MTU at its BEGIN) */
    uint16_t ctl_chunk_max;                                    /* of the Control write being answered (RESP bytes 12..13) */
    uint32_t session_start_ms, last_activity_ms;
    bool nak_hold;
    uint32_t nak_ms;
    cn_sha256_t sha;
    /* fw-info scanner */
    uint8_t fw_match;
    uint8_t fw_cap_n;
    bool fw_capturing;
    uint8_t fw_count;
    uint8_t fw_rec[CN_OTA_FWINFO_LEN - CN_OTA_FWINFO_MAGIC_LEN];
    /* reboot */
    bool reboot_due;
    uint32_t reboot_at_ms;
    /* counters (diagnostics) */
    uint32_t n_dup, n_gap, n_crc, n_seq, n_len, n_sessions, n_resumes;
} cn_ota_t;

/* ---------------------------------------------------------------- pure helpers */
uint32_t cn_ota_crc32(const uint8_t *d, size_t n);                    /* IEEE 802.3 / zlib */
/* parse only (byte layout); no policy. false if len < 128. */
bool cn_ota_hdr_parse(const uint8_t *b, size_t len, cn_ota_hdr_t *h);
/* header rules of section 2.1 that need no state except board/versions: 0 or the CN_OTA_ERR_* code (first failure) */
uint16_t cn_ota_hdr_check(const cn_ota_hdr_t *h, const uint8_t raw[CN_OTA_HDR_LEN], uint32_t board_id,
                          uint32_t running_version, uint32_t min_version);
/* key lookup + Ed25519 over the 128 header bytes: 0, CN_OTA_ERR_KEY_UNKNOWN or CN_OTA_ERR_SIGNATURE */
uint16_t cn_ota_sig_check(const cn_ota_key_t *keys, size_t n_keys, const uint8_t hdr[CN_OTA_HDR_LEN],
                          const uint8_t sig[CN_OTA_SIG_LEN]);
/* true when at least one usable (non-zero id) key slot exists */
bool cn_ota_keys_present(const cn_ota_key_t *keys, size_t n_keys);
/* anti-rollback (section 2.1): a package version must exceed both the running version and the stored floor */
bool cn_ota_version_allowed(uint32_t fw_version, uint32_t running_version, uint32_t min_version);
/* new NVS floor after the running image confirmed itself healthy (never lowered) */
uint32_t cn_ota_min_after_confirm(uint32_t min_version, uint32_t running_version);
/* chunk payload limit for an ATT MTU: min(MTU - 3, 244) - 10, 0 if the MTU cannot carry the 10-byte prefix (CONTRACT v3) */
uint16_t cn_ota_chunk_max(uint16_t mtu);
/* interlocks (section 7): 0 or the CN_OTA_ERR_* code. _session is also the gate of FINISH and REBOOT (CONTRACT v3). */
uint16_t cn_ota_interlock_begin(bool window_open, const cn_ota_env_t *e);
uint16_t cn_ota_interlock_session(bool window_open, const cn_ota_env_t *e);
/* FINISH, REBOOT and the delayed restart (v3.1): cn_ota_interlock_session plus V12 >= CN_OTA_V12_MIN_MV with a car and, since
 * round 3 (L1), the BEGIN bus conditions too: the core still asleep and the bus quiet for CN_OTA_BUS_QUIET_MS */
uint16_t cn_ota_interlock_commit(bool window_open, const cn_ota_env_t *e);
/* the window must close at once (bus active, car awake, V12 says running): 0 = no, else the reason code */
uint16_t cn_ota_window_close_reason(const cn_ota_env_t *e);
/* the window opens at this boot: real power-on reset whose re-pair counter (cn_repair_on_boot) just reached 2 */
bool cn_ota_window_from_boot(bool power_on_reset, uint8_t pc_count_after_boot, bool repair_gesture);
/* parse a 64-byte fw-info record (magic checked) */
bool cn_ota_fwinfo_parse(const uint8_t *b, size_t len, cn_ota_fwinfo_t *fi);
/* well-formedness of a Control write for the synchronous ATT answer: 0 ok, else CN_OTA_ATT_MALFORMED */
uint8_t cn_ota_ctl_wellformed(const uint8_t *b, size_t n);

/* post-update self-test of a PENDING_VERIFY image (OTA_DESIGN.md 5). PASS needs ALL of: uptime >= CN_OTA_SELFTEST_MIN_MS,
 * core ok, >= CN_OTA_SELFTEST_MIN_LOOPS owner loops, BLE host synced AND (advertising for >= CN_OTA_SELFTEST_ADV_MS or a
 * secure bonded link since boot), no transmit attempt, never NORMAL mode. No PASS by the deadline = FAIL.
 * 2026-12-02 (WP3/5 follow-up): `tx_built` no longer gates PASS/FAIL. Before WP3, real CAN transmit was always compiled
 * out, so an image that COULD transmit was assumed to be a bad build and was auto-failed. WP3 made "can transmit" the
 * normal, shipped state (CORE_TX_PLAN.md section 8): every image now has tx_built true, so that rule would auto-fail
 * every OTA update forever. The invariant that still matters -- nothing may actually transmit, or be asked to, before
 * the self-test passes -- is unchanged: see can_tx_attempts and can_normal_mode_seen below. */
typedef struct {
    uint32_t uptime_ms;
    bool core_init_ok;             /* hal_init ok and the safety core not in FAULT */
    uint32_t owner_loops;          /* owner-task iterations (each feeds the task watchdog) */
    bool ble_synced;               /* NimBLE host synced (on_sync ran), NOT just "ble_gatt_start returned OK" */
    uint32_t can_tx_attempts;      /* attempts to transmit on the real controller since boot (must be 0) */
    bool tx_built;                 /* this image can transmit (fw-info TX_BUILT): informational only, does not gate PASS/FAIL (see above) */
    bool can_normal_mode_seen;     /* the controller was ever asked for NORMAL mode */
    uint32_t ble_adv_ms;           /* total advertising time since boot (v3.1: cumulative, a connection does not reset it) */
    bool ble_secure_seen;          /* a secure bonded link was established since boot */
    bool ota_service_ok;           /* v3.1 structural check: OTA GATT service registered and the Info record readable with
                                      this image's board id and version (OTA_DESIGN.md 5) */
} cn_ota_selftest_in_t;
typedef enum { CN_OTA_SELFTEST_WAIT = 0, CN_OTA_SELFTEST_PASS = 1, CN_OTA_SELFTEST_FAIL = 2 } cn_ota_selftest_t;
cn_ota_selftest_t cn_ota_selftest_eval(const cn_ota_selftest_in_t *in);

/* ---------------------------------------------------------------- state machine (OTA task) */
void cn_ota_init(cn_ota_t *o, const cn_ota_cfg_t *cfg);
void cn_ota_open_window(cn_ota_t *o, uint32_t now, uint32_t duration_ms);
void cn_ota_close_window(cn_ota_t *o, uint16_t reason);
/* a Control write (already checked by cn_ota_ctl_wellformed and link_ok in the glue); mtu = current ATT MTU */
void cn_ota_on_control(cn_ota_t *o, const uint8_t *b, size_t n, const cn_ota_env_t *e, uint16_t mtu, uint32_t now);
/* a Data write */
void cn_ota_on_data(cn_ota_t *o, const uint8_t *b, size_t n, const cn_ota_env_t *e, uint32_t now);
/* every 100 ms or so: window expiry, interlocks, link loss (PAUSED), idle and total timeouts */
void cn_ota_tick(cn_ota_t *o, const cn_ota_env_t *e, uint32_t now);
/* Info record (section 4.1) */
void cn_ota_info(const cn_ota_t *o, const cn_ota_env_t *e, uint32_t now, uint8_t out[CN_OTA_INFO_LEN]);
/* a session exists (RECEIVING, PAUSED, VERIFYING): polling must stay off */
bool cn_ota_session_active(const cn_ota_t *o);
/* an image was verified and activated in this boot (READY): it starts at the next reset (OTA_DESIGN.md 5, deep sleep) */
bool cn_ota_activated(const cn_ota_t *o);
/* true once, CN_OTA_REBOOT_DELAY_MS after an accepted REBOOT, and only if the session interlocks still pass for e at that
 * moment; otherwise the pending restart is cancelled (EVENT with the code, state stays READY, CONTRACT v3) */
bool cn_ota_reboot_due(cn_ota_t *o, const cn_ota_env_t *e, uint32_t now);

#endif
