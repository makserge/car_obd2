/* SPDX-License-Identifier: Apache-2.0
 * Adapter state machine (spec 4.1-4.8): 7 states, the transition table T1..T15 as data, stop
 * conditions, deep sleep / 12 V guard, error handling with backoff, error codes.
 * No hardware access: everything goes through the injected cn_hal_t.
 *
 * CONCURRENCY CONTRACT (H1): the core is single-owner. All cn_fsm_*, cn_gate_* and cn_isotp_* calls
 * (tick, poller, UDS client, report_*, set_*, clear_fault, boot) must come from ONE owner task.
 * Other tasks (BLE) use only cn_fsm_post_*, cn_gate_is_open() and read-only snapshots. A runtime
 * guard calls hal->assert_owner at every mutating entry point; the gate also keeps an atomic open
 * flag and a critical section around "re-check + can_tx" so that closing the gate beats a submit. */
#ifndef CN_ADAPTER_FSM_H
#define CN_ADAPTER_FSM_H

#include "cn_car_awake.h"
#include "cn_hal.h"
#include "cn_lockgate.h"
#include "cn_tables.h"
#include "cn_uds_gate.h"

typedef enum {
    CN_ST_BOOT = 0,
    CN_ST_LISTEN_ONLY_ASLEEP = 1,
    CN_ST_CAR_AWAKE_PASSIVE = 2,
    CN_ST_ACTIVE_POLLING = 3,
    CN_ST_CHARGING_POLLING = 4,
    CN_ST_ADAPTER_SLEEP = 5,
    CN_ST_FAULT = 6,
    CN_ST_COUNT = 7
} cn_state_t;

/* spec 4.8 */
#define CN_ERR_NONE            0x0000u
#define CN_ERR_BUS_OFF         0x0001u
#define CN_ERR_ERROR_PASSIVE   0x0002u
#define CN_ERR_BITRATE         0x0003u
#define CN_ERR_CAN_MODE        0x0004u   /* controller mode switch failed / read-back mismatch (M3, new) */
#define CN_ERR_TX_DISABLED     0x0005u   /* this build cannot transmit (real TX commented out): stays passive, NOT a bus fault (new) */
#define CN_ERR_UDS_TIMEOUT     0x0010u
#define CN_ERR_NRC_BACKOFF     0x0011u
#define CN_ERR_WATCHDOG        0x0020u
#define CN_ERR_BROWNOUT        0x0021u
#define CN_ERR_UNDERVOLTAGE    0x0030u
#define CN_ERR_SLEEP_FAIL      0x0031u   /* deep-sleep entry returned (H2, new) */
#define CN_ERR_ADC             0x0032u   /* 12 V ADC implausible or stuck (M2, new) */
#define CN_ERR_GATE_REJECT     0x0040u
#define CN_ERR_BLE_AUTH        0x0050u
#define CN_ERR_MOCK_SCENARIO   0x0060u
#define CN_ERR_FOREIGN_TESTER  0x0070u   /* unsolicited frames on an ECU response id: another tester (M-2, round 4) */

typedef enum { CN_PROFILE_OFF = 0, CN_PROFILE_DASHBOARD = 1, CN_PROFILE_DRIVING = 2, CN_PROFILE_CHARGING = 3 } cn_profile_t;

typedef enum {
    CN_STOP_NONE = 0,
    CN_STOP_SLEEP_DROP = 1,
    CN_STOP_V12_OFF = 2,
    CN_STOP_DRIVE_OFF = 3,
    CN_STOP_BUS_QUIET = 4,
    CN_STOP_APP = 5,              /* app disconnected, link not encrypted/bonded, or profile OFF */
    CN_STOP_PARK_CAP = 6,
    CN_STOP_BACKOFF = 7,
    CN_STOP_V12_LOW = 8,          /* < 11.5 V */
    CN_STOP_QUALIFY_LOST = 9,     /* extra (safer): the gate precondition no longer holds */
    CN_STOP_STATE_UNKNOWN = 10,   /* extra (safer, H-1): drive state unknown for CN_T_UNKNOWN_CAP_MS while the state DIDs are bound */
    CN_STOP_BATCH_DONE = 11,      /* 2026-12-04: the requested batch of reads is complete (or its time is up): polling ends by itself, nothing follows */
    CN_STOP_ECU_SILENT = 12,      /* 2026-12-14 (10r): 2 consecutive timeouts on an ECU that answered earlier since boot (OBC exempt): the car stopped behaving as before */
    CN_STOP_FIRST_NRC = 13        /* 2026-12-14 (10r): a negative answer (not 0x78) to the first request of a batch */
} cn_stop_reason_t;

typedef enum { CN_WAKE_POWERON = 0, CN_WAKE_CAN = 1, CN_WAKE_TIMER = 2 } cn_wake_cause_t;
typedef enum { CN_RST_NONE = 0, CN_RST_WATCHDOG = 1, CN_RST_BROWNOUT = 2 } cn_reset_reason_t;

/* What survives a reset (NVS) or is learned at boot. rtc_gate_open_stale models RTC memory that
 * still says "gate open": it is deliberately ignored (INV-14). */
typedef struct {
    bool init_ok;
    cn_wake_cause_t wake;
    cn_reset_reason_t reset;
    uint8_t wdt_resets_1h;
    uint8_t faults_24h;
    bool fault_latched_nvs;
    bool uv_guard_latched;
    uint32_t rtc_gate_open_stale;
    bool hv_wake_confirmed;       /* MED-4: timer wake whose HAL fast path confirmed V12 >= V_UV_CLEAR (default false) */
} cn_boot_info_t;

typedef enum {
    CN_UDS_RES_OK = 0,
    CN_UDS_RES_TIMEOUT,
    CN_UDS_RES_NRC,
    CN_UDS_RES_ISOTP_ERR          /* unexpected frame, wrong sequence, overflow: counts as timeout */
} cn_uds_result_t;

#define CN_DID_NONE 0xFFu

typedef struct {
    uint8_t consec_to;
    bool skip;
    uint32_t skip_until;
} cn_ecu_health_t;

typedef struct {
    bool unsupported;
    bool skip;
    uint32_t skip_until;
    uint8_t busy_level;
} cn_did_health_t;

typedef struct {
    uint8_t adapter_state, can_link, car_state, flags;
    uint16_t v12_mv;
    uint32_t uptime_s;
    uint16_t last_error;
    uint8_t poll_profile;
    uint8_t qualify_s;
    uint8_t lock_gate;            /* 2026-12-14 (10r): CN_LG_OPEN (0) or why every request is refused (CN_LG_LOW / _FALL / _NO_READING) */
} cn_status_t;

#define CN_FLAG_GATE_OPEN   0x01u
#define CN_FLAG_UV_GUARD    0x02u
#define CN_FLAG_RATE_LIMIT  0x04u
#define CN_FLAG_FAULT       0x08u
#define CN_FLAG_MOCK        0x10u
#define CN_FLAG_QUALIFIED   0x20u

typedef struct {
    uint8_t id;           /* 1..15 for T1..T15 */
    cn_state_t from;
    cn_state_t to;
} cn_transition_t;

#define CN_N_TRANSITIONS 17u
extern const cn_transition_t cn_fsm_transitions[CN_N_TRANSITIONS];
bool cn_fsm_transition_allowed(cn_state_t from, cn_state_t to);

typedef void (*cn_rx_sink_fn)(void *ctx, const cn_can_frame_t *f);

typedef struct cn_fsm {
    const cn_hal_t *hal;
    const cn_tables_t *tbl;
    cn_car_awake_t aw;
    cn_gate_t gate;

    cn_state_t state;
    cn_boot_info_t boot;
    uint32_t boot_ms, now, last_eval_ms, state_since_ms;
    bool evaluated;
    bool drained;                 /* at least one RX drain happened since boot */
    uint32_t last_drain_ms;
    uint16_t v12_mv;
    cn_can_status_t canst;
    bool mock;

    bool ble_connected, ble_bonded;
    bool batch_mode;                         /* 2026-12-04, the car: polling is REQUESTED batch by batch (see cn_fsm_set_batch_mode); false = the original continuous profile */
    bool batch_done;                         /* 2026-12-04: the poller finished the requested batch */
    uint32_t batch_until;                    /* a batch ends at the latest here (CN_BATCH_MAX_MS after the request) */
    bool ble_batch;                          /* 10p: the running batch was requested over BLE (0x01 profile != 0, or a 0x04 that asked for its own batch); false for a web batch. Cleared by every stop */
    bool cut_now;                            /* 10p: the stop that follows (OFF, link loss, lease) skips the 1 s drain of a BLE batch: no frame at all after the tick that sees it */
    uint32_t app_seen_ms;                    /* 10p: the clock of the last accepted Control write (or of the start of a BLE batch): the app lease */
    uint32_t lease_expiries;                 /* 10p: counts BLE batches ended by the lease (glue: cancels the BLE jobs) */
    atomic_uint mb_seen;                     /* 10p: BLE task -> owner: an accepted Control write arrived (renews the lease) */
    bool web_poll;                           /* 2026-12-04: polling was started from the web page (Start): needs no BLE app; cleared by every stop */
    uint8_t profile;
    uint16_t last_error;
    bool fault_latched;
    uint8_t faults_24h;
    uint8_t last_stop;
    uint32_t last_stop_ms;                   /* 10v: f->now of the last do_stop (diagnostics: age of the last batch end, read by the BLE task through cn_fsm_stop_age) */
    bool have_stop;
    uint32_t illegal_transitions;
    uint32_t stop_count;

    bool uv_guard;
    bool uv_cand; uint32_t uv_since;
    bool sleep_requested;

    /* polling session */
    uint32_t park_acc_ms;
    uint32_t unknown_acc_ms;                 /* H-1: time the drive state was unknown (not charging) in this session */
    bool park_hold; uint32_t park_hold_until;
    bool draining; uint32_t drain_deadline;
    uint8_t charge_state, drive_state;       /* 0xFF unknown */
    uint8_t charging_reads, notcharging_reads;
    bool drive_fell_off;
    bool gate_violation;

    /* error handling (4.7) */
    cn_ecu_health_t ecu_h[CN_MAX_ECUS];
    cn_did_health_t did_h[CN_MAX_DIDS];
    uint8_t global_to;
    uint8_t ok_streak;
    bool have_uds_ok; uint32_t uds_ok_ms;   /* 2026-12-10m: time of the last positive UDS answer (evidence the car is awake; read-only for status, see CN_UDS_AWAKE_MS) */
    uint8_t backoff_level;
    bool backoff; uint32_t backoff_until;

    cn_rx_sink_fn sink;
    void *sink_ctx;

    /* ---- added by the review fixes (struct layout changed, API only grew) ---- */
    /* B1: timestamps + ageing of the vehicle-state values; 0xFF = unknown */
    uint32_t drive_ts, charge_ts;
    uint32_t drive_interval_ms, charge_interval_ms;
    uint8_t drive_did, charge_did;           /* table DID index bound to the value, CN_DID_NONE = unbound */
    bool silent_bus;                         /* WP2: silent-bus awake rule (cn_car_awake.h), set after cn_fsm_boot, default false */
    bool drive_was_active;                   /* a fresh non-off drive state was seen in this polling session */
    /* H2 */
    bool sleep_pending;                      /* enter_deep_sleep returned: retry scheduled */
    bool hold_awake;                         /* owner-set (OTA session running): the QUIET and REQUESTED sleep of
                                                LISTEN_ONLY_ASLEEP are deferred; undervoltage sleep and every other
                                                rule are unchanged (cn_fsm_set_hold_awake) */
    bool quiet_grace;                        /* 2026-12-10i: quiet_not_before is set (cn_fsm_defer_quiet_sleep) */
    uint32_t quiet_not_before;               /* the QUIET deep sleep (T5 quiet) waits until this time; a sleep REQUEST, undervoltage and every other rule do not */
    uint8_t sleep_tid;                       /* 2026-12-10i: the transition id (T3, T5, T13) of the last enter_sleep, for the sleep diagnosis */
    bool sleep_timer_wake;
    uint8_t sleep_fails;
    uint32_t sleep_retry_at;
    /* M2 */
    bool adc_fault, adc_have_prev;
    uint16_t adc_prev_raw;
    uint32_t adc_same_since;
    uint8_t adc_bad_score;                   /* 2026-12-04: bad samples add 1, good ones take 1 off; a fault only at CN_ADC_FAULT_SCORE (a lone glitch is no fault) */
    uint16_t adc_last_good;                  /* the last plausible reading: shown while a glitch is not yet a fault */
    /* M3 */
    bool mode_unsafe;                        /* listen-only/stopped could not be set: retried every evaluate */
    /* H1: lock-free mailbox for the BLE task (consumed by cn_fsm_tick in the owner task) */
    atomic_uint mb_ble;                      /* bit0 connected, bit1 bonded, bit2 valid, bit3 disconnect seen */
    atomic_uint mb_profile;                  /* bit8 valid, bits0..7 profile */
    atomic_uint mb_web;                      /* 4 = BLE fault-code read's own batch (10p), web page: 3 = Start CHARGING, 2 = Start DASHBOARD, 1 = Stop (0 = nothing) */
    atomic_uint mb_req;                      /* bit0 sleep request, bit1 clear-fault request, bit2 BLE auth failure */
    /* MED-C: what happened during this awake period (reported to the HAL right before deep sleep) */
    uint32_t wake_frames;                    /* frames received since boot, saturating */
    bool wake_phone;                         /* a bonded, encrypted phone link existed at some point since boot */
    uint32_t foreign_tester_events;          /* M-2: reported by the poller */
    /* 2026-11-18: transmit disabled in this build (cn_hal_t.tx_disabled) */
    bool tx_disabled_reported;               /* CN_ERR_TX_DISABLED was reported in this boot (once) */
    uint32_t tx_disabled_blocks;             /* evaluations in which polling would have started but the build cannot send */
    /* 2026-12-14 (10r) */
    cn_lockgate_t lg;                        /* the car_locked_or_sleeping gate (12 V block, charging bypass); updated every evaluate */
    atomic_uint lock_pub;                    /* the gate state (CN_LG_*) for the BLE / HTTP tasks, written by the owner at every evaluate */
    uint32_t lock_refusals;                  /* requests refused or withdrawn by the gate (profile / web start / pending request) */
    uint8_t ecu_answered;                    /* bit per ECU: it answered (positive or negative) at least once since boot */
    bool first_req_pending;                  /* the polling session just opened: the next answer is the "first request" */
    bool stop_silent;                        /* a stop is due: CN_STOP_ECU_SILENT */
    bool stop_nrc;                           /* a stop is due: CN_STOP_FIRST_NRC */
} cn_fsm_t;

/* Full reset (also T15): everything is cleared, gate closed, qualify counter 0 (INV-14). */
void cn_fsm_boot(cn_fsm_t *f, const cn_hal_t *hal, const cn_tables_t *tbl, const cn_boot_info_t *bi, bool mock);
void cn_fsm_tick(cn_fsm_t *f);                /* every 100 ms; also drains and delivers CAN frames */
bool cn_fsm_request_permit(cn_fsm_t *f);      /* call before EVERY request: re-checks the stop conditions */
void cn_fsm_set_ble(cn_fsm_t *f, bool connected, bool bonded_encrypted);
bool cn_fsm_set_profile(cn_fsm_t *f, uint8_t profile);
void cn_fsm_set_web_poll(cn_fsm_t *f, bool on);                       /* web: start one batch of reads (all values) / cancel it */
bool cn_fsm_set_web_poll_profile(cn_fsm_t *f, bool on, uint8_t profile);   /* 2026-12-10h: web start with DASHBOARD or CHARGING only (anything else: false, nothing changes) */
void cn_fsm_set_batch_mode(cn_fsm_t *f, bool on);                     /* the car image: every request is one batch, every stop takes it back */
void cn_fsm_batch_done(cn_fsm_t *f);                                  /* poller: every due read of the batch has been tried */                       /* owner task: web Start (dashboard profile, no BLE app) / Stop */
bool cn_fsm_request_sleep(cn_fsm_t *f);       /* only honoured while LISTEN_ONLY_ASLEEP */
/* owner task only. While true, LISTEN_ONLY_ASLEEP does not enter deep sleep for bus quiet or a sleep request (a pending
 * request is kept and honoured once released); the undervoltage sleep (60 s below CN_V_UV_SLEEP_MV) still applies. The
 * caller must bound it: main.c holds it only while an OTA session exists (at most CN_OTA_SESSION_MAX_MS, 10 min). */
void cn_fsm_set_hold_awake(cn_fsm_t *f, bool hold);
/* 2026-12-10i: the quiet deep sleep (not a request, not undervoltage) is not taken before now + CN_QUIET_SLEEP_NO_BLE_MS. The owner calls it when the web UI's
 * hold ends (Wi-Fi switched off): the quiet clock of a silent bus runs from boot, so without it a release after 10 min of uptime slept at once. */
void cn_fsm_defer_quiet_sleep(cn_fsm_t *f);
/* 10v diagnostics: reason and age (ms) of the last ended batch, readable from any task (plain loads); age 0xFFFFFFFF = no stop since boot. Decides nothing. */
uint8_t cn_fsm_stop_age(const cn_fsm_t *f, uint32_t *age_ms);
bool cn_fsm_clear_fault(cn_fsm_t *f, bool from_bonded_app);   /* T14 */
void cn_fsm_report_charge_state(cn_fsm_t *f, uint8_t charge_state);
void cn_fsm_report_drive_state(cn_fsm_t *f, uint8_t drive_state);
void cn_fsm_report_uds(cn_fsm_t *f, uint8_t ecu, uint8_t did_idx, cn_uds_result_t res, uint8_t nrc);
void cn_fsm_report_isotp_inconsistency(cn_fsm_t *f);          /* internal ISO-TP breakage: T12 */
void cn_fsm_set_rx_sink(cn_fsm_t *f, cn_rx_sink_fn fn, void *ctx);

/* B1: tell the core which table DIDs carry DRIVE_STATE / CHARGE_STATE (a failed read of such a DID
 * clears the value at once) and their polling intervals (values age out after 3 x interval).
 * Defaults: unbound, 1 s and 5 s (CN_*_STATE_INTERVAL_MS). */
void cn_fsm_bind_state_dids(cn_fsm_t *f, uint8_t drive_did_idx, uint8_t charge_did_idx);
/* WP2: the car's diagnostic bus is silent until asked: V12 (DC/DC on) qualifies it instead of foreign traffic. Call once after cn_fsm_boot. */
void cn_fsm_set_silent_bus(cn_fsm_t *f, bool on);
void cn_fsm_set_state_intervals(cn_fsm_t *f, uint32_t drive_ms, uint32_t charge_ms);
/* H-1: how long the drive state has been unknown (and the car not known to be charging) in this polling session;
 * 0 while it is known, always 0 while the state DIDs are not bound. */
uint32_t cn_fsm_state_unknown_ms(const cn_fsm_t *f);
/* M-2: the poller saw unsolicited frames on an ECU response id; records the event (CN_EV_ERROR / CN_ERR_FOREIGN_TESTER). */
void cn_fsm_report_foreign_tester(cn_fsm_t *f);

/* H1: the ONLY entry points that may be called from a task other than the owner (BLE task). They
 * only store into atomics; the owner applies them at the start of the next cn_fsm_tick(). Validation
 * (bonded, profile range) happens there. */
void cn_fsm_post_ble(cn_fsm_t *f, bool connected, bool bonded_encrypted);
void cn_fsm_post_profile(cn_fsm_t *f, uint8_t profile);
void cn_fsm_post_app_seen(cn_fsm_t *f);                               /* 10p: BLE task: an accepted Control write arrived: renews the app lease (lock-free) */
void cn_fsm_post_ble_batch(cn_fsm_t *f);                              /* 10p: glue: a BLE fault-code read asks for ITS OWN batch (DASHBOARD): a BLE batch, ends with the link and the lease (mailbox value 4) */
void cn_fsm_post_web_poll(cn_fsm_t *f, bool on);                      /* any task: the web page's Start / Stop button */
void cn_fsm_post_web_poll_chg(cn_fsm_t *f);                           /* 2026-12-10h: any task: the web Charge section's Start (mailbox value 3) */
void cn_fsm_post_request_sleep(cn_fsm_t *f);
void cn_fsm_post_clear_fault(cn_fsm_t *f);
/* round-2 LOW-10: a BLE pairing / encryption failure (BLE task). Sets Status last_error = CN_ERR_BLE_AUTH at the next tick;
 * nothing else changes (no state, no gate effect). */
void cn_fsm_post_ble_auth_failure(cn_fsm_t *f);

bool cn_fsm_backoff_active(const cn_fsm_t *f, uint32_t now);
bool cn_fsm_ecu_allowed(const cn_fsm_t *f, uint8_t ecu, uint32_t now);
bool cn_fsm_did_allowed(const cn_fsm_t *f, uint8_t did_idx, uint32_t now);
bool cn_fsm_is_polling(const cn_fsm_t *f);
/* 2026-12-14 (10r): CN_LG_OPEN (0) or the reason every request is refused. Safe from any task (atomic copy of the owner's last evaluation). */
uint8_t cn_fsm_lock_gate(const cn_fsm_t *f);
/* owner task: the newest derived CHARGE_POWER of the poller (valid, watts, bus receive time); called every loop, idempotent. Charging evidence for the lock gate only. */
void cn_fsm_set_charge_power(cn_fsm_t *f, bool valid, uint32_t power_w, uint32_t rx_ms);
bool cn_fsm_uds_awake(const cn_fsm_t *f, uint32_t now);   /* a positive UDS answer within CN_UDS_AWAKE_MS: evidence only, sends nothing, changes no guard */
void cn_fsm_status(const cn_fsm_t *f, cn_status_t *out);

#endif
