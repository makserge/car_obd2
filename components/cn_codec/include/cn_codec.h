/* SPDX-License-Identifier: Apache-2.0
 * CarNav BLE wire codec (spec reviews/2026-11-12-carnav-ble-protocol.md sections 1, 2, 6).
 * Pure C11, no ESP-IDF, no safety_core, no CAN/ISO-TP/UDS header: INV-11 (a BLE input can never
 * create a bus frame) holds structurally, because this component cannot even name a CAN frame.
 *
 * Contents: Device Info + Status serialisers, signal catalogue + value store with quality/age
 * marking (INV-12), Vehicle Data frame builder (iterator), Cell Block pager, Control command
 * parser (fixed opcodes, rate limits). All multi-byte integers little-endian. */
#ifndef CN_CODEC_H
#define CN_CODEC_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define CN_PROTO_MAJOR 1u
/* Protocol minor 1 (2026-12-09d): Control opcode 0x24 (web switch), capability 0x80, Status flags 0x40 / 0x80, advertisement format 2
 * (no legacy state byte, replace flag 0x08). NO compatibility with minor 0 is kept: Device Info byte 2 (min_app_proto_minor) is 1, so
 * an app that implements minor 0 refuses this adapter cleanly ("update the app"), and an app that needs minor 1 refuses a minor 0
 * adapter ("update the adapter"). */
#define CN_PROTO_MINOR 1u
#define CN_MIN_APP_PROTO_MINOR 1u

/* return codes: >= 0 success (length or 0), < 0 error */
#define CN_CODEC_OK          0
#define CN_CODEC_ERR_ARG    (-1)
#define CN_CODEC_ERR_SPACE  (-2)
#define CN_CODEC_ERR_ORDER  (-3)    /* sample older than the one already stored */
#define CN_CODEC_ERR_ID     (-4)

/* ---------- little endian helpers ---------- */
static inline void cn_put_u16(uint8_t *p, uint16_t v) { p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)(v >> 8); }
static inline void cn_put_u32(uint8_t *p, uint32_t v)
{
    p[0] = (uint8_t)(v & 0xFFu); p[1] = (uint8_t)((v >> 8) & 0xFFu);
    p[2] = (uint8_t)((v >> 16) & 0xFFu); p[3] = (uint8_t)(v >> 24);
}
static inline uint16_t cn_get_u16(const uint8_t *p) { return (uint16_t)((uint16_t)p[0] | (uint16_t)((uint16_t)p[1] << 8)); }
static inline uint32_t cn_get_u32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

/* ---------- Device Info (1.3, 20 bytes) ---------- */
#define CN_DEVINFO_LEN 20u
#define CN_CAP_CELL_BLOCK   0x01u
#define CN_CAP_PASSIVE      0x02u
#define CN_CAP_UDS_POLL     0x04u
#define CN_CAP_V12          0x08u
#define CN_CAP_DTC_READ     0x10u
#define CN_CAP_BOND_RELEASE 0x20u     /* Control opcode 0x23: the bonded device releases its own bond (2026-12-03) */
#define CN_CAP_CELL_CHUNKS  0x40u     /* 2026-12-08: the cell block comes in chunks of one pass; every page carries the 2-byte progress trailer (page length 42) */
#define CN_CAP_WEB_SWITCH   0x80u     /* 2026-12-09d: Control opcode 0x24 (switch the adapter Wi-Fi AP and web page); only in builds with the permanent web UI */
#define CN_CAP_ALL_DEFINED  0xFFu
typedef struct {
    uint8_t min_app_proto_minor;
    uint8_t fw_major, fw_minor, fw_patch;
    uint16_t fw_build;
    uint8_t hw_id[6];
    uint8_t hw_rev;
    bool mock;
    uint32_t capabilities;      /* undefined bits are sent as 0 */
} cn_devinfo_t;
int cn_devinfo_encode(const cn_devinfo_t *d, uint8_t out[CN_DEVINFO_LEN]);
/* capability bits of a real-polling build (2026-12-03): nothing unless the poller is up; then UDS_POLL and DTC_READ, and
 * CELL_BLOCK only when the DID table has cells (cell_count != 0). The same bits for Device Info and the control context. */
uint32_t cn_caps_real_poll(bool poller_ok, uint16_t cell_count);
/* the same, plus CN_CAP_CELL_CHUNKS when the cell job reads chunks of one pass and asks for the trailer (cell_count != 0 and chunked) */
uint32_t cn_caps_real_poll_ex(bool poller_ok, uint16_t cell_count, bool chunked);

/* ---------- Status (1.4, 16 bytes) ---------- */
#define CN_STATUS_LEN 16u
#define CN_WIRE_ADAPTER_STATE_MAX 6u
#define CN_WIRE_CAN_LINK_MAX 6u
#define CN_WIRE_CAR_STATE_MAX 6u
#define CN_WIRE_FLAGS_DEFINED 0xFFu
/* Status byte 3 flags 0x40 / 0x80 are NOT produced by the safety core (it uses 0x01..0x20): the glue ORs them in (main.c wire_status) */
#define CN_WIRE_FLAG_WEB_OFF   0x40u     /* the stored web switch is off (the car / park rules do not start the AP) */
#define CN_WIRE_FLAG_WEB_AP_UP 0x80u     /* the adapter Wi-Fi AP is up now */
#define CN_V12_NA 0xFFFFu
typedef struct {
    uint8_t adapter_state, can_link, car_state, flags;
    uint16_t v12_mv;            /* CN_V12_NA when the ADC failed */
    uint32_t uptime_s;
    uint16_t last_error;
    uint8_t poll_profile, qualify_s;
    uint8_t lock_gate;          /* 10r: byte 14 of the Status record (was reserved 0): 0 = the car_locked_or_sleeping gate is open, 1 = 12 V low, 2 = 12 V fell / not yet recovered, 3 = no 12 V reading; nonzero = every request is refused (BLE 0x84) */
} cn_wire_status_t;
/* Out-of-range enums are clamped to the conservative value (adapter_state -> 6 FAULT, can_link -> 0 off,
 * car_state -> 0 unknown, undefined flag bits -> 0, profile > 3 -> 0 OFF); *clamped is set when that happened. */
int cn_status_encode(const cn_wire_status_t *s, uint8_t out[CN_STATUS_LEN], bool *clamped);

/* ---------- signal catalogue (2) ---------- */
typedef enum { CN_TY_U8 = 0, CN_TY_U16, CN_TY_S16, CN_TY_U32 } cn_sigtype_t;
#define CN_SIGF_MONOTONIC 0x01u     /* a decrease marks the value INVALID */
#define CN_SIGF_ONCE      0x02u     /* no update interval: never stale by age */

/* 2026-12-08: ids 0x01..0x26, contiguous (cn_sig_find indexes id - 1). 0x27..0x2B are reserved for later (DISCHG_LIMIT_A, cell SOC numbers, sensor numbers). */
#define CN_SIG_ID_MAX 0x26u
typedef struct {
    uint8_t id;
    const char *name;
    uint8_t len;
    uint8_t type;               /* cn_sigtype_t */
    uint8_t flags;
    uint16_t raw_per_unit;      /* raw = physical * raw_per_unit (scale 0.1 -> 10) */
    int64_t min_raw, max_raw;   /* validity rule, raw units */
    uint32_t interval_ms;       /* DASHBOARD / DRIVING */
    uint32_t interval_chg_ms;   /* CHARGING profile; 0 = same */
} cn_sigdef_t;
extern const cn_sigdef_t cn_sig_catalogue[];
extern const size_t cn_sig_catalogue_n;
const cn_sigdef_t *cn_sig_find(uint8_t id);                  /* NULL for unknown / reserved ids */
const cn_sigdef_t *cn_sig_find_by_name(const char *name);
uint32_t cn_sig_na_raw(uint8_t type);                        /* reserved "not available" raw value */
int64_t cn_sig_from_milli(const cn_sigdef_t *d, int32_t milli);   /* physical*1000 -> raw, rounded to nearest */

/* quality byte (1.5) */
#define CN_Q_VALID 0u
#define CN_Q_STALE 1u
#define CN_Q_INVALID 2u
#define CN_Q_NA 3u
#define CN_SRC_PASSIVE 0u
#define CN_SRC_UDS 1u
#define CN_SRC_DERIVED 2u
#define CN_SRC_MOCK 3u
#define CN_AGE_UNKNOWN 0xFFFFu
static inline uint8_t cn_quality(uint8_t state, uint8_t source) { return (uint8_t)((state & 3u) | ((source & 3u) << 2)); }

/* ---------- value store: age always starts at the BUS RECEIVE time ---------- */
typedef struct {
    bool seen;
    uint8_t state;              /* CN_Q_VALID / INVALID / NA as judged on receipt (STALE is derived at build time) */
    uint8_t source;
    uint32_t rx_ms;             /* uptime when the value was received from the bus (or measured) */
    uint8_t val[4];             /* little endian raw value (INVALID keeps the raw value for debugging) */
    bool have_mono;
    int64_t mono_max;
} cn_sigentry_t;
typedef struct { cn_sigentry_t e[CN_SIG_ID_MAX + 1u]; } cn_sigstore_t;
void cn_sigstore_init(cn_sigstore_t *s);
/* Store a freshly received raw value. rx_ms = time of reception, NEVER the time of caching or sending.
 * Applies NA sentinel, type range, validity range and monotonic rules. CN_CODEC_ERR_ORDER if rx_ms is older
 * than the stored sample (stored entry untouched). */
int cn_sigstore_update(cn_sigstore_t *s, uint8_t id, int64_t raw, uint8_t source, uint32_t rx_ms);
int cn_sigstore_set_na(cn_sigstore_t *s, uint8_t id, uint8_t source, uint32_t rx_ms);
int cn_sigstore_update_keep(cn_sigstore_t *s, uint8_t id, int64_t raw, uint8_t source, uint32_t rx_ms, bool *kept);   /* an INVALID judgement is dropped: the old entry stays */
int cn_sigstore_mark_invalid(cn_sigstore_t *s, uint8_t id, uint32_t rx_ms);   /* cross-signal check failed; keeps raw */

/* ---------- Vehicle Data frames (1.5) ---------- */
#define CN_VDATA_HDR_LEN 8u
#define CN_VDATA_REC_HDR 5u
#define CN_VDATA_MIN_CAP (CN_VDATA_HDR_LEN + CN_VDATA_REC_HDR + 4u)    /* header + the largest record */
#define CN_VF_SNAPSHOT 0x01u
#define CN_VF_MORE     0x02u
#define CN_VF_MOCK     0x04u
#define CN_STALE_FACTOR 3u        /* STALE when age > max(3 x interval, CN_STALE_MIN_MS) */
#define CN_STALE_MIN_MS 12000u    /* 2026-12-08: batches are requested, so a value cannot be fresher than the batch cadence (plan 3.2) */
/* Age (ms) after which a VALID value of this signal is reported STALE; 0 = never (CN_SIGF_ONCE or no interval).
 * The CHARGING variant of the interval is not used any more: each catalogue interval is the slowest real read cadence. */
uint32_t cn_sig_stale_after_ms(const cn_sigdef_t *d);
typedef struct {
    const cn_sigstore_t *st;
    uint32_t now_ms;
    uint8_t profile;            /* 0 OFF, 1 DASHBOARD, 2 DRIVING, 3 CHARGING */
    bool snapshot;              /* answer to REQUEST_SNAPSHOT: every catalogue id */
    bool force_stale;           /* car asleep / unknown: every VALID value is reported STALE */
    bool mock;
    uint16_t *seq;              /* persistent sequence counter, +1 per frame */
    uint8_t next_id;
} cn_vdata_iter_t;
void cn_vdata_begin(cn_vdata_iter_t *it, const cn_sigstore_t *st, uint32_t now_ms, uint8_t profile,
                    bool snapshot, bool force_stale, bool mock, uint16_t *seq);
/* Builds the next self-contained frame (size <= cap, cap >= CN_VDATA_MIN_CAP, i.e. MTU-3 >= 17).
 * Returns the frame length, 0 when there is nothing (more) to send, < 0 on error. *more = another frame follows. */
int cn_vdata_next(cn_vdata_iter_t *it, uint8_t *out, size_t cap, bool *more);
/* Age as put on the wire: ceil((now - rx) / 100 ms), never smaller than the true age; 0xFFFF if never, in the
 * future (clock inconsistency) or >= 65535. */
uint16_t cn_age_100ms(bool seen, uint32_t now_ms, uint32_t rx_ms);
/* Effective state of an entry at build time (applies staleness). */
uint8_t cn_effective_state(const cn_sigdef_t *d, const cn_sigentry_t *e, uint16_t age, uint8_t profile, bool force_stale);

/* ---------- Cell Block pager (1.7) ---------- */
#define CN_CELLS_PER_PAGE 16u
#define CN_CELL_MAX 112u            /* 2026-12-08: 108 cells of the car = 7 pages (112 = 7 x 16 is the hard limit, 113 is refused) */
#define CN_CELLBLOCK_PAGE_LEN 40u
#define CN_CELLBLOCK_PAGE_LEN_TRAILER 42u   /* + byte 40 = cells attempted in this pass (0..count), byte 41 bit 0 = the pass is complete */
#define CN_CELLBLOCK_TRAILER_COMPLETE 0x01u
#define CN_CELL_NOT_READ 0xFFFFu
#define CN_CELL_MV_MIN 2500u
#define CN_CELL_MV_MAX 4300u
typedef struct {
    uint16_t cells[CN_CELL_MAX];
    uint8_t count, page_count, next_page;
    uint32_t t_ms;              /* uptime when the cells were read (the same in every page, never re-stamped) */
    bool active;
    bool trailer;               /* pages carry the 2-byte progress trailer (CN_CAP_CELL_CHUNKS) */
    uint8_t attempted;          /* trailer byte 40 */
    bool complete;              /* trailer byte 41 bit 0 */
} cn_cellpager_t;
void cn_cellpager_init(cn_cellpager_t *p);
/* Copies the cells (implausible values become 0xFFFF "not read"). count 1..CN_CELL_MAX. Replaces a running request. Pages of 40 bytes. */
int cn_cellpager_begin(cn_cellpager_t *p, const uint16_t *cells, uint8_t count, uint32_t read_ms);
/* The same with the progress trailer on every page (page length 42): `attempted` = cells tried in this pass (clamped to count), `complete` = the
 * pass is over. The pages of a chunk carry ALL cells of the pass so far (cells not yet read are 0xFFFF). */
int cn_cellpager_begin_ex(cn_cellpager_t *p, const uint16_t *cells, uint8_t count, uint32_t read_ms, bool trailer, uint8_t attempted,
                          bool complete);
size_t cn_cellpager_page_len(const cn_cellpager_t *p);        /* 40, or 42 with the trailer */
/* Next page (40 or 42 bytes); 0 when all pages were delivered; < 0 error. At most 7 pages per request. */
int cn_cellpager_next(cn_cellpager_t *p, uint8_t *out, size_t cap);
bool cn_cellpager_active(const cn_cellpager_t *p);

/* ---------- Control parser (1.6, 3) ---------- */
#define CN_CTL_OP_SET_POLL_PROFILE 0x01u
#define CN_CTL_OP_REQUEST_SNAPSHOT 0x02u
#define CN_CTL_OP_REQUEST_CELL_BLOCK 0x03u
#define CN_CTL_OP_REQUEST_DTC 0x04u     /* arg0 = ECU index (DTC_CORE_SCOPE.md): 0x19 02 0C, one shot */
#define CN_CTL_OP_STOP_JOB 0x05u         /* 10n: [0x05]: stop the running cell check and / or fault-code read; sends no CAN frame; idempotent; not rate-spaced (still counts to 5 writes/s and the ten-rejects rule) */
#define CN_CTL_OP_SET_MOCK_SCENARIO 0x10u
#define CN_CTL_OP_REQUEST_DISCONNECT 0x20u
#define CN_CTL_OP_REQUEST_ADAPTER_SLEEP 0x21u
#define CN_CTL_OP_CLEAR_FAULT 0x22u
#define CN_CTL_OP_SET_WEB 0x24u         /* [0x24, mode]: 0 off (stored), 1 on (stored), 2 on once (not stored); needs CN_CAP_WEB_SWITCH */
#define CN_WEB_MODE_OFF  0u
#define CN_WEB_MODE_ON   1u
#define CN_WEB_MODE_ONCE 2u
#define CN_CTL_OP_RELEASE_BOND 0x23u    /* [0x23, 0xA5]: forget the bond, open the pairing window; only on the secure bonded link */
#define CN_CTL_RELEASE_CONFIRM 0xA5u
#define CN_CTL_MAX_SCENARIO 11u

#define CN_ATT_OK 0x00u
#define CN_ATT_ERR_UNKNOWN 0x80u        /* unknown opcode / wrong length */
#define CN_ATT_ERR_BAD_ARG 0x81u
#define CN_ATT_ERR_NOT_MOCK 0x82u
#define CN_ATT_ERR_RATE 0x83u
#define CN_ATT_ERR_STATE 0x84u

/* The ONLY thing the parser can produce: a request. It has no field that could carry a CAN id, a payload,
 * a service, a DID or a string. The consumer (main) turns it into one of: requested profile, snapshot /
 * cell request flags, mock scenario, disconnect, and the FSM's own guarded calls. */
typedef struct { uint8_t op; uint8_t arg0, arg1; } cn_ctl_request_t;
typedef struct {
    uint8_t att_err;            /* CN_ATT_OK or 0x80..0x84 */
    bool disconnect;            /* 10 rejected writes within 10 s: drop the link */
    cn_ctl_request_t req;       /* op == 0 when att_err != 0 */
} cn_ctl_result_t;
typedef struct {
    uint8_t adapter_state;      /* wire value 0..6 */
    uint8_t car_state;          /* wire value */
    bool mock;
    uint32_t capabilities;
    bool web_busy;              /* an update upload / OTA session runs: switching the web OFF is refused (0x84) */
    bool dtc_job_active;        /* 10o: a BLE fault-code read is queued, waiting for its session or running: a new 0x04 SUPERSEDES it (no spacing, no state refusal), a STOP_JOB cancels it (the spacing is forgotten) */
    bool car_locked;            /* 10r: the car_locked_or_sleeping gate is closed (12 V rule, cn_lockgate.h): 0x01 with a profile, 0x03 and 0x04 are refused with 0x84; OFF, 0x05 and 0x02 still pass */
    uint8_t last_stop;          /* 10v diagnostics only (never decides): reason of the last ended batch (cn_stop_reason_t) and its age, for the refusal record */
    uint32_t since_stop_ms;     /* 10v: ms since that stop (0xFFFFFFFF: none since boot) */
    bool dtc_awake_evidence;    /* 10o (10r: the glue never sets it any more, the UDS-awake evidence is no permit): a positive UDS answer within CN_UDS_AWAKE_MS (fresh evidence that the car is awake, the source of Status car 'awake'): adapter state 1 (rest between two batches) then accepts 0x04; without it (a car that sleeps) state 1 stays 0x84 */
} cn_ctl_ctx_t;
#define CN_CTL_RATE_WRITES 5u
#define CN_CTL_SNAP_GAP_MS 1000u      /* 10s: spacing of two accepted 0x02 (REQUEST_SNAPSHOT, cache only, the app's keep-alive): 1 s (was 2 s: an app timer of 2.0 s with BLE jitter hit 0x83 in the cell check); 0x03 / 0x04 timers are separate and unchanged */
#define CN_CTL_REJ_N 10u
typedef struct {
    uint32_t w[CN_CTL_RATE_WRITES]; uint8_t w_n, w_idx;
    uint32_t rej[CN_CTL_REJ_N]; uint8_t rej_n, rej_idx;
    bool have_prof, have_snap, have_cell, have_dtc, have_web;
    uint32_t t_prof, t_snap, t_cell, t_dtc, t_web;
} cn_ctl_limiter_t;
void cn_ctl_limiter_init(cn_ctl_limiter_t *l);
cn_ctl_result_t cn_ctl_parse(cn_ctl_limiter_t *l, const cn_ctl_ctx_t *c, const uint8_t *data, size_t len, uint32_t now_ms);

#endif
