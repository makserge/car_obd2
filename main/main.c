/* SPDX-License-Identifier: Apache-2.0
 * CarNav adapter firmware entry: wires the safety core (hal_esp32s3 or the mock CAN), the codec and the BLE GATT
 * server. One owner task runs the safety core (H1); the BLE task only posts requests (cn_fsm_post_* mailbox and a
 * queue of cn_ctl_request_t). There is no path from BLE to can_tx: ble_gatt does not link to the CAN side. */
#include <stdio.h>
#include <string.h>

#include "board_config.h"
#include "ble_gatt.h"
#include "cn_adapter_fsm.h"
#include "cn_config.h"
#include "cn_pairing.h"
#include "cn_vrise.h"
#include "cn_codec.h"
#include "cn_fw_version.h"
#include "cn_ota.h"
#include "esp_log.h"
#include "esp_mac.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "hal_esp32s3.h"
#include "ota_glue.h"
#ifdef CONFIG_CARNAV_WEB_UI
#include "cn_dlog.h"
#include "cn_web.h"
#include "ota_web.h"
#endif
#include "sdkconfig.h"

#ifdef CONFIG_CARNAV_MOCK_CAN
#include "cn_mock_can.h"
#include "poller.h"
#endif
#ifdef CONFIG_CARNAV_REAL_POLLING
#include "cn_poller.h"
#include "cn_webjob.h"
#endif

static const char *TAG = "carnav";

#define FW_MAJOR CN_FW_MAJOR
#define FW_MINOR CN_FW_MINOR
#define FW_PATCH CN_FW_PATCH
#define FW_BUILD CN_FW_BUILD

static cn_fsm_t g_fsm;
static cn_hal_t g_hal;
static cn_sigstore_t g_sig;
static cn_cellpager_t g_cell;
static uint16_t g_vd_seq;
static QueueHandle_t g_req_q;
static bool g_snapshot_pending, g_cell_pending;
#ifdef CONFIG_CARNAV_REAL_POLLING
static volatile bool g_dtc_pending;       /* 10o: volatile: read by the BLE host task (control context) */
static uint8_t g_dtc_ecu;
static uint8_t g_dtc_req_ecu;
static volatile bool g_dtc_delivered = true;        /* true: nothing outstanding to notify (DTC_CORE_SCOPE.md 7) */
static volatile bool g_dtc_req_queued;   /* 10o: a 0x04 passed the parser and is not yet handled by the owner task (set in cb_request, BLE task) */
static volatile bool g_dtc_waiting;              /* 10n: a BLE 0x04 is accepted but the polling session is not up yet: wait (at most DTC_WAIT_MS) for it */
static bool g_dtc_batch_posted;            /* 10n: this BLE read asked for the batch itself (profile was off): STOP_JOB / a timeout cancels it again */
static uint32_t g_dtc_wait_t0;
#define DTC_WAIT_MS 3000u
#endif
static uint8_t g_pc_count;                       /* HIGH-3: persistent power-cycle counter (re-pair gesture) */
/* OTA (OTA_DESIGN.md): self-test of this boot, interlock snapshot */
static bool g_selftest_active;
static bool g_init_ok;
static bool g_ble_ok;                            /* ble_gatt_start returned OK (init only: the self-test asks ble_gatt_health) */
static uint32_t g_owner_loops;
static bool g_car_seen;                          /* CONTRACT v3: a CAN frame or a valid V12 >= 6 V since boot (latched) */
static volatile bool g_ota_reset_req;            /* v3.1 (second review L2): REBOOT / rollback restart, executed by the owner
                                                    task (the HAL's single owner), never from the OTA task */
/* second review M1: the OTA 12 V floor must keep the update and the new image's first boot clear of the core's undervoltage
 * rules (60 s sleep while asleep below CN_V_UV_SLEEP_MV; rule T3 at boot), with 200 mV of hysteresis */
_Static_assert(CN_OTA_V12_MIN_MV >= CN_V_UV_SLEEP_MV, "OTA V12 floor must not be below the core undervoltage level");
_Static_assert(CN_OTA_V12_ABORT_MV >= CN_V_UV_SLEEP_MV, "a session must end before the core's undervoltage level");

/* LOW-5: any deep-sleep entry ends the re-pair gesture window (cn_repair_should_clear_ex). The power-on reset that
 * follows a long gap must never add to a counter left over from an earlier plug-in. */
static void pc_clear_for_sleep(void)
{
    uint8_t stored = hal_pc_counter_get();
    if (cn_repair_should_clear_ex(hal_clock_ms(), stored, true)) {
        g_pc_count = 0;
        hal_pc_counter_set(0);
    }
}


/* ------------------------------------------------------------------ tables */

#ifdef CONFIG_CARNAV_MOCK_CAN
#define G_MOCK true
static cn_mock_t g_mock;
static cn_scenario_t g_scn;
static poller_t g_poller;
static const cn_tables_t *const g_tbl = &cn_mock_tables;

#define SCN(name) extern const char _binary_##name##_csv_start[] asm("_binary_" #name "_csv_start"); \
                  extern const char _binary_##name##_csv_end[] asm("_binary_" #name "_csv_end");
SCN(s01_parked_asleep) SCN(s02_wake_up) SCN(s03_driving_100) SCN(s04_dc_fast_120kw) SCN(s05_ac_11kw)
SCN(s06_cold_battery) SCN(s07_low_12v) SCN(s08_ble_link_loss) SCN(s09_adapter_fault) SCN(s10_lock_and_sleep)
SCN(s11_ecu_silent)
#define SCN_ENTRY(name) { _binary_##name##_csv_start, _binary_##name##_csv_end }
static const struct { const char *s, *e; } k_scn[11] = {
    SCN_ENTRY(s01_parked_asleep), SCN_ENTRY(s02_wake_up), SCN_ENTRY(s03_driving_100), SCN_ENTRY(s04_dc_fast_120kw),
    SCN_ENTRY(s05_ac_11kw), SCN_ENTRY(s06_cold_battery), SCN_ENTRY(s07_low_12v), SCN_ENTRY(s08_ble_link_loss),
    SCN_ENTRY(s09_adapter_fault), SCN_ENTRY(s10_lock_and_sleep), SCN_ENTRY(s11_ecu_silent),
};
static uint8_t g_scn_id, g_scn_speed = 1;
static uint32_t g_sig_last[CN_SIG_ID_MAX + 1u];
static int g_sig_col[CN_SIG_ID_MAX + 1u];      /* scenario column of each catalogue id, -1 = none */

static uint32_t mock_clock(void *ctx)
{
    (void)ctx;
    return hal_clock_ms();
}

static bool scenario_load(uint8_t id, uint8_t speed)
{
    if (id == 0u) {                            /* 0 = quiet bus, nothing played */
        g_mock.scn = NULL;
        cn_mock_set_bus(&g_mock, 0, 12450);
        g_scn_id = 0;
        return true;
    }
    if (id > 11u) {
        return false;
    }
    size_t len = (size_t)(k_scn[id - 1u].e - k_scn[id - 1u].s);
    if (len > 0u && k_scn[id - 1u].s[len - 1u] == '\0') {
        len--;                                 /* EMBED_TXTFILES appends a NUL */
    }
    cn_scn_result_t r = cn_scn_parse(k_scn[id - 1u].s, len, &g_scn);
    if (r.err != CN_SCN_OK) {
        ESP_LOGE(TAG, "scenario %u parse error %d at line %u", (unsigned)id, (int)r.err, (unsigned)r.line);
        return false;
    }
    for (uint8_t i = 0; i <= CN_SIG_ID_MAX; i++) {
        g_sig_col[i] = -1;
        g_sig_last[i] = 0;
    }
    for (uint8_t c = 0; c < g_scn.n_sig; c++) {
        const cn_sigdef_t *d = cn_sig_find_by_name(g_scn.sig_name[c]);
        if (d != NULL) {
            g_sig_col[d->id] = c;
        }
    }
    cn_mock_play(&g_mock, &g_scn, speed);
    g_scn_id = id;
    g_scn_speed = speed == 0u ? 1u : speed;
    return true;
}

/* Mock data source: while the core is in a polling state, the catalogue values of the scenario row are "received"
 * at their catalogue interval, stamped with the time of reception (source = MOCK). Outside polling nothing is
 * refreshed, so values age and turn STALE exactly like real ones (INV-12). */
static void mock_feed(uint32_t now)
{
    if (g_mock.scn == NULL || !cn_fsm_is_polling(&g_fsm)) {
        return;
    }
    uint64_t t = (uint64_t)(uint32_t)(now - g_mock.scn_start_ms) * g_mock.scn_speed;
    uint16_t idx = 0;
    for (uint16_t i = 0; i < g_scn.n_rows; i++) {
        if ((uint64_t)g_scn.rows[i].t_ms <= t) {
            idx = i;
        }
    }
    const cn_scn_row_t *row = &g_scn.rows[idx];
    uint8_t prof = g_fsm.profile;
    for (uint8_t id = 1; id <= CN_SIG_ID_MAX; id++) {
        if (g_sig_col[id] < 0) {
            continue;
        }
        const cn_sigdef_t *d = cn_sig_find(id);
        uint32_t iv = (prof == 3u && d->interval_chg_ms != 0u) ? d->interval_chg_ms : d->interval_ms;
        if (iv == 0u) {
            iv = 1000u;
        }
        if (g_sig_last[id] != 0u && (uint32_t)(now - g_sig_last[id]) < iv) {
            continue;
        }
        g_sig_last[id] = now == 0u ? 1u : now;
        int64_t raw = cn_sig_from_milli(d, row->sig[g_sig_col[id]]);
        (void)cn_sigstore_update_keep(&g_sig, id, raw, CN_SRC_MOCK, now, NULL);
        if (id == 0x13u) {
            cn_fsm_report_charge_state(&g_fsm, (uint8_t)(raw & 0xFF));
        } else if (id == 0x18u) {
            cn_fsm_report_drive_state(&g_fsm, (uint8_t)(raw & 0xFF));
        }
    }
}

#define MOCK_CELL_COUNT 108u                  /* the car has 108 cells: 7 pages (2026-12-08) */
static void mock_cells(uint16_t *c, uint32_t now)
{
    for (unsigned i = 0; i < MOCK_CELL_COUNT; i++) {
        c[i] = (uint16_t)(3600u + ((i * 7u + now / 1000u) % 25u));
    }
}

/* simulated deep sleep: the mock bus cannot wake the chip, so restart instead (see Kconfig) */
static void mock_sleep(void *ctx, bool timer_wake)
{
    (void)ctx;
    pc_clear_for_sleep();
    hal_event(CN_EV_SLEEP, timer_wake ? 1u : 0u);
#ifdef CONFIG_CARNAV_MOCK_SLEEP_REBOOT
    ESP_LOGW(TAG, "mock: simulated deep sleep -> restart");
    vTaskDelay(pdMS_TO_TICKS(200));
    esp_restart();
#endif
}

/* LOW-1: a mock build never drives ANY board pin, not even the profile's standby pin: its reset hook is a plain restart
 * (the real hook in hal_esp32s3.c asserts standby and holds TXD, which the mock must not touch). */
static void mock_reset(void *ctx)
{
    (void)ctx;
    esp_restart();
}

static void mock_event(void *ctx, cn_event_t ev, uint32_t arg)
{
    (void)ctx;
    hal_event(ev, arg);
}
#else
#define G_MOCK false
/* Real mode: tables are TBM (M7). This placeholder only satisfies the core's table validation; NOTHING polls in
 * real mode (no poller is compiled in) and poll profiles other than OFF are refused in on_request. */
static const cn_ecu_t k_tbm_ecus[1] = { { 0x700u, 0x708u, false } };          /* TBM placeholder, never used */
static const cn_did_t k_tbm_dids[1] = { { 0xFFFFu, 0, false, 60000u } };       /* TBM placeholder, never used */
static const cn_tables_t k_tbm_tables = { k_tbm_ecus, 1, k_tbm_dids, 1, { 0u, 0u, 0u } };
#ifdef CONFIG_CARNAV_REAL_POLLING
/* Real polling (CONFIG_CARNAV_REAL_POLLING): the DID table is cn_real_dtab (main/real_dtab.c, TBM placeholders until
 * M7). The core table is derived from it so that gate whitelist, FSM health arrays and poller index the same DIDs.
 * While the table still holds TBM rows it is refused (cn_dtab_validate) and NOTHING polls: the placeholder above stays. */
extern const cn_dtab_t cn_real_dtab;
static cn_did_t g_core_dids[CN_MAX_DIDS];
static cn_tables_t g_core_tbl;
static cn_poller_t g_cpoller;
static bool g_cpoller_ok;
static cn_webjob_t g_wjob;                      /* 2026-12-10h: the web page's cell check / fault-code jobs (owner task; the HTTP hook only leaves a flag) */
static const cn_tables_t *g_tbl = &k_tbm_tables;
#else
static const cn_tables_t *const g_tbl = &k_tbm_tables;
#endif

static void (*s_hal_sleep)(void *ctx, bool timer_wake);
static void real_sleep(void *ctx, bool timer_wake)       /* LOW-5: end the re-pair gesture window, then sleep */
{
    pc_clear_for_sleep();
    /* 2026-12-10i: why this sleep: bits 0-7 transition id (3 boot check, 5 listen-only, 13 fault), 8 sleep requested, 9 hold_awake, 10 quiet-sleep grace, 11 UV guard, 12 timer wake, 16-31 12 V (mV) */
    hal_note_sleep_why((uint32_t)g_fsm.sleep_tid | (g_fsm.sleep_requested ? 0x100u : 0u) | (g_fsm.hold_awake ? 0x200u : 0u) | (g_fsm.quiet_grace ? 0x400u : 0u) |
                       (g_fsm.uv_guard ? 0x800u : 0u) | (timer_wake ? 0x1000u : 0u) | ((uint32_t)g_fsm.v12_mv << 16));
    /* 2026-11-19 review M4: CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP makes the bootloader boot the RTC-retained
     * partition on a deep-sleep wake WITHOUT its otadata logic: a PENDING_VERIFY image would never be rolled back and an
     * activated (READY) image would never start. So while either is the case the adapter resets instead of sleeping, through
     * the HAL reset hook (controller gone, standby, TXD driven recessive and pad-held, then esp_restart): the bootloader
     * then runs the full selection (pending -> ABORTED -> previous image; activated -> new image PENDING_VERIFY). The car is
     * asleep whenever the core asks for sleep, so this restart happens on a quiet bus. */
    if (ota_glue_reset_instead_of_sleep() && g_hal.reset_request != NULL) {
        ESP_LOGW(TAG, "OTA: %s: reset instead of deep sleep",
                 ota_glue_pending_verify() ? "image on trial (rolls back)" : "new image activated (starts now)");
        g_hal.reset_request(ctx);                /* must not return on target */
        return;                                  /* (host fakes only) the core treats it as a failed sleep entry */
    }
    s_hal_sleep(ctx, timer_wake);
}
#endif

/* ------------------------------------------------------------------ BLE glue (runs in the BLE task) */

static void cb_ctl_ctx(cn_ctl_ctx_t *c)
{
    cn_status_t st;
    cn_fsm_status(&g_fsm, &st);                /* snapshot read, allowed from any task */
    c->adapter_state = st.adapter_state;
    c->car_state = st.car_state;
    c->mock = G_MOCK;
#ifdef CONFIG_CARNAV_MOCK_CAN
    c->capabilities = CN_CAP_CELL_BLOCK;
#elif defined(CONFIG_CARNAV_REAL_POLLING)
    c->capabilities = cn_caps_real_poll(g_cpoller_ok, g_cpoller_ok ? (uint16_t)g_cpoller.tab->cells.count : 0u) &
                      (CN_CAP_CELL_BLOCK | CN_CAP_DTC_READ);
#else
    c->capabilities = 0;
#endif
    c->capabilities |= CN_CAP_BOND_RELEASE;      /* every build: the bonded device can release its bond (opcode 0x23) */
#ifdef CONFIG_CARNAV_REAL_POLLING
    /* 10o: a BLE fault-code read is queued / waiting for its session / running (not yet answered or cancelled): a new 0x04 supersedes it, a STOP_JOB cancels it */
    c->dtc_job_active = g_dtc_req_queued || g_dtc_pending || g_dtc_waiting || !g_dtc_delivered;
#endif
    /* 10o: state 1 accepts 0x04 only with FRESH evidence that the car is awake: a positive UDS answer within CN_UDS_AWAKE_MS (the source of Status car 'awake').
     * Evidence only, nothing is sent to find out: a car that sleeps (no answer for 60 s) keeps the 0x84 */
    c->last_stop = cn_fsm_stop_age(&g_fsm, &c->since_stop_ms);   /* 10v: refusal record only */
    c->dtc_awake_evidence = false;               /* 10r: the UDS-awake evidence is no permit for anything (status text only): state 1 accepts 0x04 only with a read outstanding */
    c->car_locked = cn_fsm_lock_gate(&g_fsm) != 0u;   /* 10r: car_locked_or_sleeping gate closed: 0x01 on / 0x03 / 0x04 get 0x84 */
#ifdef CONFIG_CARNAV_WEB_UI
#ifdef CONFIG_CARNAV_WEB_PERMANENT
    c->capabilities |= CN_CAP_WEB_SWITCH;        /* 2026-12-09d: opcode 0x24, only in builds with the permanent web UI (the same bit as Device Info) */
    c->web_busy = ota_glue_busy() || ota_web_busy();   /* an upload / OTA session runs: switching the web OFF is refused (0x84) */
#endif
#endif
}

static void cb_request(const cn_ctl_request_t *req)
{
#ifdef CONFIG_CARNAV_REAL_POLLING
    if (req->op == CN_CTL_OP_REQUEST_DTC) {
        g_dtc_req_queued = true;                 /* 10o: until the owner task handles it, the next 0x04 / 0x05 sees a read outstanding */
    }
#endif
    cn_fsm_post_app_seen(&g_fsm);               /* 10p: every ACCEPTED Control write renews the app lease of a BLE batch (lock-free mailbox, no CAN) */
    if (xQueueSend(g_req_q, req, 0) != pdTRUE && req->op == CN_CTL_OP_SET_POLL_PROFILE && req->arg0 == 0u) {
        /* 10p: the OFF is never dropped: on a full queue the oldest queued requests give way to it (the central can ask again, but silence cannot wait) */
        cn_ctl_request_t dropped;
        for (unsigned i = 0; i < 8u; i++) {              /* oldest queued request gives way until the OFF fits */
            (void)xQueueReceive(g_req_q, &dropped, 0);
            if (xQueueSend(g_req_q, req, 0) == pdTRUE) {
                break;
            }
        }
    }
}

static void cb_link(bool connected, bool secure)
{
    cn_fsm_post_ble(&g_fsm, connected, connected && secure);
}

/* round-2 LOW-10: a BLE pairing / encryption failure reaches Status last_error through the core's mailbox (the core then
 * also records the event in the debug log). Lock-free, callable from the BLE host task. */
static void cb_auth_failure(void)
{
    cn_fsm_post_ble_auth_failure(&g_fsm);
}

/* ------------------------------------------------------------------ request handling (owner task) */

#ifdef CONFIG_CARNAV_REAL_POLLING
/* 10n: a BLE cell job was stopped (STOP_JOB 0x05, or a new 0x04 superseding it): the app gets the PARTIAL block through the normal Cell characteristic: the cells
 * read so far (the rest 0xFFFF), trailer attempted = cells tried, complete = 0. Only when the BLE app asked for that chunk. Owner task; sends no CAN frame. */
static void notify_cells_stopped(void)
{
    cn_cells_view_t cv;
    if (g_wjob.cells_src == (uint8_t)CN_WJ_SRC_BLE && cn_poller_cells_view(&g_cpoller, &cv) && cv.count != 0u) {
        (void)cn_cellpager_begin_ex(&g_cell, cv.mv, cv.count, cv.t_ms, true, cv.have_pass ? cv.attempted : 0u, false);
    }
}

/* the fault-code read the app asked for is over without an answer (stopped / superseded / timed out): [ecu, 0x01, 0x00] on the DTC characteristic, once */
static void notify_dtc_none(void)
{
    if (!g_dtc_delivered) {
        uint8_t out[3] = { g_dtc_ecu, 0x01u, 0x00u };
        (void)ble_gatt_notify_dtc(out, sizeof out);
        g_dtc_delivered = true;
    }
}

static void dtc_wait_end(bool cancel_batch)
{
    if (g_dtc_batch_posted && cancel_batch) {
        cn_webjob_ble_batch(&g_wjob, false);   /* the batch was asked for by this read only: cancel it, nothing more is read */
    }
    g_dtc_batch_posted = false;
    g_dtc_waiting = false;
}

/* 10p: the app is gone or silent (link lost, lease over): every job the BLE app asked for ends at once, no CAN frame, nothing notified (nobody listens). A job of the
 * web page is not touched. The batch itself is ended by the core in the same tick (link loss / lease: no drain). Owner task. Idempotent. */
static void ble_jobs_abort(void)
{
    g_cell_pending = false;
    g_dtc_pending = false;
    g_dtc_req_queued = false;
    dtc_wait_end(true);                          /* a read still waiting for its session; cancels the batch it posted */
    if (g_cpoller_ok) {
        unsigned m = 0u;
        if (g_wjob.cells_src == (uint8_t)CN_WJ_SRC_BLE && cn_poller_cells_state(&g_cpoller) == CN_CELLS_RUNNING) {
            m |= 1u;
        }
        if (g_wjob.dtc.src == (uint8_t)CN_WJ_SRC_BLE && cn_poller_dtc_state(&g_cpoller) == CN_DTC_RUNNING) {
            m |= 2u;
        }
        if (m != 0u) {
            (void)cn_webjob_stop_mask(&g_wjob, m);
        }
    }
    g_dtc_delivered = true;
    g_dtc_batch_posted = false;
}

/* STOP_JOB (0x05), owner task: stops the cell check and / or the fault-code read (web or BLE) without a CAN frame. Idempotent. */
static void stop_job(void)
{
    g_cell_pending = false;
    g_dtc_pending = false;
    g_dtc_req_queued = false;
    dtc_wait_end(true);
    unsigned was = g_cpoller_ok ? cn_webjob_stop(&g_wjob) : 0u;
    if ((was & 1u) != 0u) {
        notify_cells_stopped();
    }
    notify_dtc_none();
}
#endif

static void handle_request(const cn_ctl_request_t *r)
{
    switch (r->op) {
    case CN_CTL_OP_STOP_JOB:
#ifdef CONFIG_CARNAV_REAL_POLLING
        stop_job();
#else
        g_cell_pending = false;                  /* mock / passive builds: nothing to stop but a queued request */
#endif
        break;
    case CN_CTL_OP_SET_POLL_PROFILE:
        if (r->arg0 != 0u && (ota_glue_busy() || ota_glue_pending_verify())) {
            ESP_LOGW(TAG, "poll profile %u refused: OTA session or image on trial", (unsigned)r->arg0);
            break;                               /* polling stays off during an OTA session and the post-update self-test */
        }
#ifdef CONFIG_CARNAV_MOCK_CAN
        cn_fsm_post_profile(&g_fsm, r->arg0);
#else
#ifdef CONFIG_CARNAV_REAL_POLLING
        if (r->arg0 == 0u || g_cpoller_ok) {
#else
        if (r->arg0 == 0u) {
#endif
            cn_fsm_post_profile(&g_fsm, r->arg0);
        } else {
            ESP_LOGW(TAG, "real mode has no poller: profile %u refused, staying passive", (unsigned)r->arg0);
        }
#endif
        break;
    case CN_CTL_OP_REQUEST_SNAPSHOT:
        g_snapshot_pending = true;
        break;
    case CN_CTL_OP_REQUEST_CELL_BLOCK:
        g_cell_pending = true;
        break;
    case CN_CTL_OP_REQUEST_DTC:
#ifdef CONFIG_CARNAV_REAL_POLLING
        g_dtc_pending = true;
        g_dtc_req_queued = false;
        g_dtc_req_ecu = r->arg0;             /* 2026-12-10m: the request is kept apart: g_dtc_ecu stays the ECU of the read that runs */
#endif
        break;
    case CN_CTL_OP_SET_MOCK_SCENARIO:
#ifdef CONFIG_CARNAV_MOCK_CAN
        if (!scenario_load(r->arg0, r->arg1)) {
            hal_event(CN_EV_ERROR, CN_ERR_MOCK_SCENARIO);
        }
#endif
        break;
    case CN_CTL_OP_REQUEST_ADAPTER_SLEEP:
        cn_fsm_post_request_sleep(&g_fsm);
        break;
    case CN_CTL_OP_CLEAR_FAULT:
        cn_fsm_post_clear_fault(&g_fsm);
        break;
    case CN_CTL_OP_SET_WEB:
#ifdef CONFIG_CARNAV_WEB_UI
#ifdef CONFIG_CARNAV_WEB_PERMANENT
        ota_web_set_owner_mode(r->arg0);         /* the web task applies it (NVS + window + poll cancel); no path to the core or the bus */
#endif
#endif
        break;
    default:
        break;                                   /* REQUEST_DISCONNECT is executed inside ble_gatt */
    }
}

static void wire_status(const cn_status_t *s, cn_wire_status_t *w)
{
    w->adapter_state = s->adapter_state;
    w->can_link = s->can_link;
    w->car_state = s->car_state;
    w->flags = s->flags;
    w->lock_gate = s->lock_gate;                /* 10r: Status byte 14 (was reserved) */
#ifdef CONFIG_CARNAV_WEB_UI
#ifdef CONFIG_CARNAV_WEB_PERMANENT
    if (ota_web_owner_off()) {
        w->flags = (uint8_t)(w->flags | CN_WIRE_FLAG_WEB_OFF);        /* 2026-12-09d: Status flags 0x40 / 0x80 come from the web glue, not from the safety core */
    }
    if (ota_web_ap_up()) {
        w->flags = (uint8_t)(w->flags | CN_WIRE_FLAG_WEB_AP_UP);
    }
#endif
#endif
    w->v12_mv = s->v12_mv;
    w->uptime_s = s->uptime_s;
    w->last_error = s->last_error;
    w->poll_profile = s->poll_profile;
    w->qualify_s = s->qualify_s;
#ifndef CONFIG_CARNAV_MOCK_CAN
    if (hal_adc_failed()) {
        w->v12_mv = CN_V12_NA;                  /* a failed measurement is "not available", never a number */
    }
#endif
}

static void send_vdata(uint32_t now, const cn_status_t *st, bool snapshot)
{
    size_t cap = ble_gatt_max_payload();
    if (cap < CN_VDATA_MIN_CAP) {
        return;
    }
    bool asleep = st->car_state <= 1u;           /* unknown or asleep: nothing is reported as live */
    cn_vdata_iter_t it;
    cn_vdata_begin(&it, &g_sig, now, st->poll_profile, snapshot, asleep && snapshot, G_MOCK, &g_vd_seq);
    uint8_t buf[244];
    bool more = true;
    while (more) {
        int n = cn_vdata_next(&it, buf, cap > sizeof buf ? sizeof buf : cap, &more);
        if (n <= 0 || ble_gatt_notify_vdata(buf, (size_t)n) != 0) {
            break;                               /* over budget: dropped, the app sees the sequence gap */
        }
    }
}

static void button_logic(uint32_t now)
{
#if BOARD_BUTTON_GPIO >= 0
    static uint32_t t_down;
    static bool down, did3, did10;
    bool p = hal_button_pressed();
    if (p && !down) {
        down = true;
        did3 = did10 = false;
        t_down = now;
    } else if (p && down) {
        if (!did3 && (uint32_t)(now - t_down) >= 3000u) {
            did3 = true;
            ble_gatt_open_pairing_window((uint32_t)CONFIG_CARNAV_BLE_PAIRING_WINDOW_S * 1000u);   /* only without a bond */
            ota_glue_open_window();              /* OTA window (usable only over the bonded secure link) */
        }
        if (!did10 && (uint32_t)(now - t_down) >= 10000u) {
            did10 = true;                        /* bond deleted, profile OFF, scenario 0; CAN gating untouched */
            ble_gatt_delete_bond();
            cn_fsm_post_profile(&g_fsm, 0);
#ifdef CONFIG_CARNAV_MOCK_CAN
            (void)scenario_load(0, 1);
#endif
        }
    } else {
        down = false;
    }
#else
    (void)now;
#endif
}

/* ------------------------------------------------------------------ OTA glue (owner task side)
 * The OTA task never sees the safety core: it gets this plain-data snapshot. Polling is forced OFF while a session runs. */
static void ota_env_post(uint32_t now, const cn_status_t *st)
{
    cn_ota_env_t e;
    memset(&e, 0, sizeof e);
    e.link_connected = g_fsm.ble_connected;
    e.link_secure = ble_gatt_link_secure();
    e.core_asleep = st->adapter_state == CN_ST_LISTEN_ONLY_ASLEEP;
    e.car_awake = st->adapter_state == CN_ST_CAR_AWAKE_PASSIVE || st->adapter_state == CN_ST_ACTIVE_POLLING ||
                  st->adapter_state == CN_ST_CHARGING_POLLING;   /* 10r: the 60 s UDS-answer evidence (2026-12-10m) is status text only, never a guard / permit */
    e.lock_gate = cn_fsm_lock_gate(&g_fsm) != 0u;
    e.gate_open = (st->flags & CN_FLAG_GATE_OPEN) != 0u;
    e.polling = cn_fsm_is_polling(&g_fsm);
    e.bus_quiet_ms = cn_car_awake_quiet_ms(&g_fsm.aw, now);
    e.bus_rate_1s = cn_car_awake_rate_1s(&g_fsm.aw);
    e.v12_mv = st->v12_mv;
    e.v12_valid = st->v12_mv != 0u;
#ifndef CONFIG_CARNAV_MOCK_CAN
    if (hal_adc_failed()) {
        e.v12_valid = false;
    }
#endif
    if (g_fsm.aw.total_frames != 0u || (e.v12_valid && e.v12_mv >= CN_OTA_V12_NOCAR_MV)) {
        g_car_seen = true;                       /* from now on a missing / low reading is not "bench, no car" */
    }
    e.car_seen = g_car_seen;
    ota_glue_set_env(&e);
    /* (the hold-awake input of the core is set at the top of the owner loop, before cn_fsm_tick: ota_glue_hold_awake) */
    if (ota_glue_busy() && st->poll_profile != 0u) {
        cn_fsm_post_profile(&g_fsm, 0);          /* CAN polling stopped for the whole write (listen-only receive stays) */
    }
}

/* post-update self-test (OTA_DESIGN.md 5): core up and not in FAULT, owner loop running with the watchdog fed, BLE really up
 * (host synced, advertising for a while or a secure bonded link: ble_gatt_health, not just a successful init), no attempt to
 * transmit on the real controller, and an image that cannot transmit */
static void ota_selftest(uint32_t now, const cn_status_t *st)
{
    cn_ota_fwinfo_t fi;
    bool tx_built = !cn_ota_fwinfo_parse(hal_fw_info(), CN_OTA_FWINFO_LEN, &fi) || (fi.flags & CN_OTA_FWI_TX_BUILT) != 0u;
    cn_ota_selftest_in_t in;
    memset(&in, 0, sizeof in);
    in.uptime_ms = now;
    in.core_init_ok = g_init_ok && st->adapter_state != CN_ST_FAULT;
    in.owner_loops = g_owner_loops;
    ble_gatt_health_t bh;
    memset(&bh, 0, sizeof bh);
    if (g_ble_ok) {
        ble_gatt_health(&bh);
    }
    in.ble_synced = bh.synced;
    in.ble_adv_ms = bh.adv_ms;
    in.ble_secure_seen = bh.secure_seen;
    /* second review L4b, structural only: the OTA GATT service is registered with all three hooks AND the Info record the
     * phone would read carries this image's board id and version (NOT covered: a real phone round trip, the bond, CAN
     * receive on a live bus) */
    uint8_t info[CN_OTA_INFO_LEN];
    memset(info, 0, sizeof info);
    ota_glue_ble_info(info);
    /* tx_built is no longer part of this check (cn_ota.h, 2026-12-02): every image can transmit since WP3. */
    bool info_ok = info[0] == 1u &&
                   ((uint32_t)info[8] | ((uint32_t)info[9] << 8) | ((uint32_t)info[10] << 16) | ((uint32_t)info[11] << 24)) == fi.board_id &&
                   ((uint32_t)info[12] | ((uint32_t)info[13] << 8) | ((uint32_t)info[14] << 16) | ((uint32_t)info[15] << 24)) == fi.fw_version;
    in.ota_service_ok = bh.ota_service && info_ok;
    in.can_tx_attempts = hal_tx_refused_count();
    in.tx_built = tx_built;
    in.can_normal_mode_seen = false;             /* a NORMAL-mode request is counted in hal_tx_refused_count() */
    g_selftest_active = ota_glue_selftest_step(&in);
}

#ifdef CONFIG_CARNAV_WEB_UI
/* ------------------------------------------------------------------ web UI glue (owner task side)
 * The web UI never sees the safety core or the bus: it gets this plain-data snapshot (signal store copy, status, firmware, OTA
 * state) about every 500 ms, and read-only access to the core debug log. Nothing flows back. */
/* the web page's Start / Stop (HTTP task): one batch of read-only reads, or cancel it; the core mailbox decides (gates still apply).
 * 2026-12-10h: mode is CN_WEB_POLL_STOP / _DASH (Car, Battery) / _CHG (Charge); anything else is a stop. */
static void web_poll_hook(uint8_t mode)
{
    if (mode == CN_WEB_POLL_CHG) {
        cn_fsm_post_web_poll_chg(&g_fsm);
    } else {
        cn_fsm_post_web_poll(&g_fsm, mode == CN_WEB_POLL_DASH);
    }
}

/* the web page's cell check / fault-code request (HTTP task): ONLY leaves a flag for the owner task (cn_webjob_request_*), which starts the gated poller job
 * in cn_webjob_step. ecu is 0..2 (checked by cn_web and again by cn_webjob). Refused during an OTA session or an image on trial (as the BLE request is). */
static int web_job_hook(uint8_t kind, uint8_t ecu)
{
#ifdef CONFIG_CARNAV_REAL_POLLING
    if (!g_cpoller_ok) {
        return CN_WEB_JOB_NO_POLLER;
    }
    if (kind == CN_WEB_JOB_CANCEL) {
        /* 2026-12-10l: stopping work is always allowed (also during an update); the same flag-only request call with the cancel marker: the owner task applies it at its next step, nothing is sent */
        return cn_webjob_request_dtc(&g_wjob, CN_WJ_ECU_CANCEL) == CN_WJ_OK ? 0 : CN_WEB_JOB_NO_POLLER;
    }
    if (ota_glue_busy() || ota_glue_pending_verify()
#ifdef CONFIG_CARNAV_WEB_PERMANENT
        || ota_web_busy()
#endif
        ) {
        return CN_WEB_JOB_OTA;
    }
    int r = kind == CN_WEB_JOB_CELLS ? cn_webjob_request_cells(&g_wjob)
          : kind == CN_WEB_JOB_DTC ? cn_webjob_request_dtc(&g_wjob, ecu) : CN_WJ_BAD;
    return r == CN_WJ_OK ? 0 : r == CN_WJ_BUSY ? CN_WEB_JOB_BUSY : CN_WEB_JOB_NO_POLLER;
#else
    (void)kind; (void)ecu;
    return CN_WEB_JOB_NO_POLLER;
#endif
}

static cn_web_in_t g_web_in;                    /* owner task only; copied into the web core by ota_web_post */
static uint8_t g_boot_reset, g_boot_wake, g_boot_reset_raw;
static uint32_t g_boot_sleep_why;

static uint32_t web_dlog_written(void *ctx)
{
    (void)ctx;
    return hal_log_written();
}

static bool web_dlog_get(void *ctx, uint32_t idx, cn_web_dlogent_t *o)
{
    (void)ctx;
    uint32_t w = hal_log_written();
    size_t n = hal_log_count();
    hal_log_entry_t e;
    if (idx >= w || (uint32_t)n > w || idx < w - (uint32_t)n || !hal_log_get((size_t)(idx - (w - (uint32_t)n)), &e)) {
        return false;
    }
    if (hal_log_written() != w) {
        return false;                            /* the ring moved while it was read: ask again later */
    }
    memset(o, 0, sizeof *o);
    o->ms = e.ms;
    o->arg = e.arg;
    o->boot = e.boot;
    o->ev = e.ev;
    (void)snprintf(o->name, sizeof o->name, "%s", cn_dlog_ev_name(e.ev));
    return true;
}

static const cn_web_dlog_src_t g_web_dlog = { NULL, web_dlog_written, web_dlog_get };

static void web_post(uint32_t now, const cn_status_t *st)
{
    cn_web_in_t *w = &g_web_in;
    memset(w, 0, sizeof *w);
    w->sig = g_sig;
    w->now_ms = now;
    w->poll_profile = st->poll_profile;
    w->mock = G_MOCK;
    w->can_link = st->can_link;
    w->car_state = st->car_state;
    w->adapter_state = st->adapter_state;
    w->bus_read = st->can_link == 2u || st->can_link == 3u;   /* listening with traffic, or polling: frames are being read */
    w->v12_mv = st->v12_mv;
    w->v12_valid = st->v12_mv != 0u;
#ifndef CONFIG_CARNAV_MOCK_CAN
    if (hal_adc_failed()) {
        w->v12_valid = false;
    }
#endif
    w->lock_gate = st->lock_gate;
    w->bus_fps = cn_car_awake_rate_1s(&g_fsm.aw);
    w->bus_quiet_ms = cn_car_awake_quiet_ms(&g_fsm.aw, now);
    w->uptime_s = st->uptime_s;
    w->last_error = st->last_error;
    w->reset_reason = g_boot_reset;
    w->wake_cause = g_boot_wake;
    w->reset_raw = g_boot_reset_raw;
    w->sleep_why = g_boot_sleep_why;
    cn_ota_fwinfo_t fi;
    if (cn_ota_fwinfo_parse(hal_fw_info(), CN_OTA_FWINFO_LEN, &fi)) {
        w->fw_version = fi.fw_version;
        w->board_id = fi.board_id;
        w->tx_built = (fi.flags & CN_OTA_FWI_TX_BUILT) != 0u;
        (void)snprintf(w->fw_str, sizeof w->fw_str, "%s", fi.version_str);
    } else {
        w->tx_built = true;                      /* unknown record: never claim "TX built: no" */
    }
    (void)snprintf(w->slot, sizeof w->slot, "%s", ota_glue_running_slot());
    w->pending_verify = ota_glue_pending_verify();
    w->ota_allowed = !BOARD_PINS_OWNER_ACCEPTED;
    uint8_t info[CN_OTA_INFO_LEN];
    ota_glue_ble_info(info);
    w->ota_window_open = (info[1] & CN_OTA_IF_WINDOW_OPEN) != 0u;
    w->ota_state = info[2];
    w->ota_last_err = (uint16_t)((uint16_t)info[4] | (uint16_t)((uint16_t)info[5] << 8));
    w->ota_window_left_s = (uint32_t)info[6] | ((uint32_t)info[7] << 8);
    w->min_version = (uint32_t)info[16] | ((uint32_t)info[17] << 8) | ((uint32_t)info[18] << 16) | ((uint32_t)info[19] << 24);
    ble_gatt_state_t bs;
    ble_gatt_get_state(&bs);                     /* read-only snapshot of the pairing policy (no NimBLE call) */
    w->ble_valid = true;
    w->ble_bonded = bs.bonded;
    w->ble_window_open = bs.window_open;
    w->ble_blocked = bs.blocked;
    w->ble_advertising = bs.advertising;
    w->ble_connected = bs.connected;
    w->ble_secure = bs.secure;
    w->ble_fails = bs.fails;
    w->ble_gen = bs.gen;
    w->ble_release = bs.release;
    w->ble_window_left_s = bs.window_left_s;
    w->ble_refused = bs.refused;
    w->ble_ctl_n84 = bs.ctl_n84;
    w->ble_ctl_n83 = bs.ctl_n83;
    memcpy(w->ble_ctl_last, bs.ctl_last, sizeof w->ble_ctl_last);
    w->ble_replace_open = bs.replace_open;
    w->ble_replace_left_s = bs.replace_left_s;
    w->ble_replaced = bs.replaced;
    w->ble_connects = bs.connects;
    w->ble_conn_failed = bs.conn_failed;
    w->ble_disconnects = bs.disconnects;
    w->ble_short_links = bs.short_links;
    w->ble_last_disc_reason = bs.last_disc_reason;
    w->ble_last_conn_status = bs.last_conn_status;
    w->ble_conn_itvl = bs.conn_itvl;
    w->ble_conn_latency = bs.conn_latency;
    w->ble_conn_timeout = bs.conn_timeout;
    w->ble_last_link_ms = bs.last_link_ms;
    w->ble_adv_age_s = bs.adv_age_s;
    /* 2026-12-10h: the running batch, the last cell check and the last fault-code read (the poller's own state, copied; nothing flows back) */
    w->batch_running = st->poll_profile != 0u;
    if (w->batch_running && g_fsm.batch_until != 0u) {
        int32_t left = (int32_t)(g_fsm.batch_until - now);
        w->batch_left_ms = left > 0 ? (uint32_t)left : 0u;
    }
#ifdef CONFIG_CARNAV_REAL_POLLING
    if (g_cpoller_ok) {
        cn_cells_view_t cv;
        if (cn_poller_cells_view(&g_cpoller, &cv)) {
            w->cells.state = cn_webjob_cells_code(&g_wjob);     /* 0 idle, 1 running, 2 done, 3 failed (as cn_cells_state_t), 4 stopped by the user */
            w->cells.source = g_wjob.cells_src;
            w->cells.count = cv.count;
            w->cells.attempted = cv.attempted;
            w->cells.complete = cv.complete;
            w->cells.have = cv.have_pass;
            w->cells.t_ms = cv.t_ms;
            memcpy(w->cells.mv, cv.mv, sizeof w->cells.mv);
        }
        _Static_assert(CN_WJ_DTC_MAX == CN_WEB_DTC_MAX, "the web snapshot keeps the same number of fault-code records as the job slot");
        w->dtc.state = (uint8_t)g_wjob.dtc.state;                        /* 0 idle, 1 running, 2 done, 3 failed */
        w->dtc.source = g_wjob.dtc.src;
        w->dtc.ecu = g_wjob.dtc.ecu;
        w->dtc.nrc = g_wjob.dtc.nrc;
        w->dtc.n = g_wjob.dtc.n;
        w->dtc.more = g_wjob.dtc.more;
        w->dtc.total = g_wjob.dtc.total;
        w->dtc.t_ms = g_wjob.dtc.t_ms;
        memcpy(w->dtc.rec, g_wjob.dtc.rec, sizeof w->dtc.rec);
    }
#endif
    ota_web_post(w);
}
#endif

/* REBOOT into a new image: the active HAL's reset hook (real: TXD held recessive first; mock: plain restart) */
static void ota_reboot(void)
{
    g_ota_reset_req = true;                      /* second review L2: only posted here; owner_task runs the HAL reset hook */
}

/* owner task: the posted OTA restart (REBOOT, self-test rollback) through the HAL reset hook (TXD held recessive) */
static void ota_reset_if_requested(void)
{
    if (!g_ota_reset_req) {
        return;
    }
    g_ota_reset_req = false;
    ESP_LOGW(TAG, "OTA: restart (reset hook, owner task)");
    if (g_hal.reset_request != NULL) {
        g_hal.reset_request(g_hal.ctx);          /* must not return on target */
    }
    esp_restart();
}

_Static_assert(CN_REPL_V_HIGH_MV == CN_V_DCDC_ON_MV, "the replace-window rise level is the core's DC/DC level (cn_config.h)");

static void owner_task(void *arg)
{
    (void)arg;
    hal_set_owner_task(xTaskGetCurrentTaskHandle());
    ota_glue_wdt_report("owner task", esp_task_wdt_add(NULL));
    TickType_t wake = xTaskGetTickCount();
    uint32_t t_status = 0, t_vd = 0, t_v12 = 0, t_link = 0;
#if !defined(CONFIG_CARNAV_MOCK_CAN) && CONFIG_CARNAV_BLE_REPLACE_WAKE_S != 0     /* 2026-12-09g: WAKE_S = 0 compiles the whole run-time rise rule out (no sampling, no latch, no log, no adv_restart) */
    /* 2026-12-09f (review 09e B1'): the PHYSICAL run-time wake edge, in ALL real builds (also the silent-bus car image): V12 rising from low
     * (< 13.5 V, the rest level of the locked car is 13.2 V) to the DC/DC level (>= 14.0 V) and staying there 5 s opens the replace window
     * while the adapter is awake (AP hold). V12 is the adapter's own ADC of the car battery: no Wi-Fi or BLE client can move it. The mock image's
     * V12 is simulated, so it has no such edge. The latch is shared with the wake fast path (RTC). */
    cn_vrise_t vrise;
    cn_vrise_init(&vrise, hal_vlow_latch_get());
#endif
#ifndef CONFIG_CARNAV_SILENT_BUS_V12
    uint8_t prev_car_state = 0;                /* 2026-12-09d: the replace window opens at the rise of the car state (asleep / unknown -> awake); not in the silent-bus image (B1) */
#endif
    for (;;) {
        esp_task_wdt_reset();
        uint32_t now = hal_clock_ms();
        cn_ctl_request_t r;
        while (xQueueReceive(g_req_q, &r, 0) == pdTRUE) {
            handle_request(&r);
        }
        {
            /* 10r: charging evidence for the lock gate: the derived CHARGE_POWER (0.01 kW raw) the poller read from the car; the core applies the 1 kW / 10 s rule */
            const cn_sigentry_t *ce = &g_sig.e[0x14];
            int16_t craw = (int16_t)(uint16_t)((unsigned)ce->val[0] | ((unsigned)ce->val[1] << 8));
            bool cv = ce->seen && ce->state == CN_Q_VALID && ce->source == CN_SRC_DERIVED && craw > 0;
            cn_fsm_set_charge_power(&g_fsm, cv, cv ? (uint32_t)craw * 10u : 0u, ce->rx_ms);
        }
        /* second review M2 + round 3 (M3, L4, L8): no quiet / requested deep sleep while an OTA session exists (PAUSED included,
         * also a BEGIN that is queued but not yet processed) and while a PENDING_VERIFY image is before its rollback deadline:
         * the sleep is deferred, not dropped. Set immediately before the core's tick, so there is no gap between the decision
         * and the sleep entry. Bounded (ota_glue_hold_awake): OTA task heartbeat, 10 min session limit, 190 s trial limit.
         * The undervoltage sleep is never held (and a session aborts below 12.0 V anyway, cn_ota_interlock_session). */
        {
            /* 2026-12-10i: the web hold ended (Wi-Fi switched off, parked for the park hold): 10 min of grace before the quiet deep sleep. The 10h car test:
             * switching the web off after 12 min of uptime slept at once (the quiet clock of the silent bus runs from boot), the adapter came back by its timer wake. */
            static bool s_ap_hold_prev;
            bool wh = ota_glue_ap_hold();
            if ((s_ap_hold_prev && !wh)
#ifdef CONFIG_CARNAV_REAL_POLLING
                || atomic_load(&g_wjob.active) != 0u            /* a web / BLE cell check or fault-code read is running or queued: no quiet sleep behind it either */
#endif
                ) {
                cn_fsm_defer_quiet_sleep(&g_fsm);
            }
            s_ap_hold_prev = wh;
        }
        cn_fsm_set_hold_awake(&g_fsm, ota_glue_hold_awake());
        cn_fsm_tick(&g_fsm);
#ifdef CONFIG_CARNAV_MOCK_CAN
        poller_step(&g_poller, g_fsm.now);
        mock_feed(now);
#endif
#ifdef CONFIG_CARNAV_REAL_POLLING
        if (g_cpoller_ok) {
            cn_poller_step(&g_cpoller);          /* owner task, right after cn_fsm_tick: single-owner rule */
            cn_webjob_step(&g_wjob, now);       /* 2026-12-10h: web jobs (cell chunk, fault codes) start here, in the owner task, through the same gated poller calls as BLE 0x03 / 0x04 */
            (void)hal_rx_wake_arm(cn_gate_outstanding(&g_fsm.gate));   /* 2026-12-10h: a request was just sent: its answer wakes the task from here on, not only after the rest of this round */
        }
#endif
        button_logic(now);

        cn_status_t st;
        cn_fsm_status(&g_fsm, &st);
#ifndef CONFIG_CARNAV_SILENT_BUS_V12
        /* 2026-12-09e (review 09d B1): NOT in the silent-bus (car) image. There the user's permit alone counts as "the car is awake"
         * (cn_car_awake: silent_bus && permit), and a permit comes from the open Wi-Fi AP (POST /api/poll, no token) as well as from the
         * owner: a car_state rise would hand the BLE bond to any stranger on the AP, on demand. In this image a real car wake is a BOOT
         * (CAN / voltage wake from deep sleep), which opens the window in ble_gatt_start (cfg.replace_wake_opens). */
        if (cn_replace_wake_edge(prev_car_state, st.car_state)) {
            ble_gatt_open_replace_window((uint32_t)CONFIG_CARNAV_BLE_REPLACE_WAKE_S * 1000u);   /* bond + owner not connected: a new central may take over */
        }
        prev_car_state = st.car_state;
#endif
        ota_env_post(now, &st);
        g_owner_loops++;
        if (g_selftest_active) {
            ota_selftest(now, &st);
        }
        ota_reset_if_requested();

        if ((uint32_t)(now - t_v12) >= 1000u) {           /* V12_ADAPTER: measured by the adapter itself */
            t_v12 = now;
#if !defined(CONFIG_CARNAV_MOCK_CAN) && CONFIG_CARNAV_BLE_REPLACE_WAKE_S != 0
            {
                bool vv = st.v12_mv != 0u && !hal_adc_failed();
                bool was_low = vrise.low_seen;
                bool rose = cn_vrise_step(&vrise, now, vv, st.v12_mv);
                if (vrise.low_seen != was_low) {
                    hal_vlow_latch_set(vrise.low_seen);          /* RTC copy, so a deep sleep keeps "V12 was low" */
                }
                if (rose && CONFIG_CARNAV_BLE_REPLACE_WAKE_S != 0) {
                    ESP_LOGI(TAG, "V12 rose from low to %u mV and stayed: the car was woken", (unsigned)st.v12_mv);
                    ble_gatt_open_replace_window((uint32_t)CONFIG_CARNAV_BLE_REPLACE_WAKE_S * 1000u);   /* not while the owner is connected securely (checked there) */
                }
            }
#endif
#ifndef CONFIG_CARNAV_MOCK_CAN
            if (hal_adc_failed()) {
                (void)cn_sigstore_set_na(&g_sig, 0x0F, CN_SRC_PASSIVE, now);
            } else
#endif
            {
                (void)cn_sigstore_update_keep(&g_sig, 0x0F, st.v12_mv, CN_SRC_PASSIVE, now, NULL);
            }
        }
        if ((uint32_t)(now - t_link) >= 1000u) {          /* MED-1: link state is re-posted as a LEVEL once per second */
            t_link = now;
            ble_gatt_repost_link();
            hal_dlog_print(8);                           /* debug log: at most 8 console lines per second (cn_dlog.h) */
            if (cn_repair_should_clear_ex(now, g_pc_count, false)) {  /* HIGH-3: 60 s of uptime end the re-pair gesture window */
                g_pc_count = 0;
                hal_pc_counter_set(0);
            }
        }
        if ((uint32_t)(now - t_status) >= 500u) {
            t_status = now;
            cn_wire_status_t w;
            uint8_t buf[CN_STATUS_LEN];
            wire_status(&st, &w);
#ifdef CONFIG_CARNAV_WEB_UI
            web_post(now, &st);                  /* plain-data snapshot for the web pages (same 500 ms as the Status characteristic) */
#endif
            if (cn_status_encode(&w, buf, NULL) == (int)CN_STATUS_LEN) {
                ble_gatt_set_status(buf);
            }
        }
#ifdef CONFIG_CARNAV_REAL_POLLING
        {
            static uint32_t s_lease_seen;
            if (g_fsm.lease_expiries != s_lease_seen) {      /* 10p: the app lease ended a BLE batch: its jobs end too; a still-listening app is told "stopped / failed" */
                s_lease_seen = g_fsm.lease_expiries;
                bool cells_run = g_wjob.cells_src == (uint8_t)CN_WJ_SRC_BLE && g_cpoller_ok && cn_poller_cells_state(&g_cpoller) == CN_CELLS_RUNNING;
                bool dtc_open = !g_dtc_delivered;
                ble_jobs_abort();
                if (cells_run) {
                    notify_cells_stopped();
                }
                if (dtc_open && ble_gatt_link_secure()) {
                    g_dtc_delivered = false;
                    notify_dtc_none();
                }
            }
        }
#endif
        if (ble_gatt_link_secure()) {
            if (g_snapshot_pending) {
                g_snapshot_pending = false;
                send_vdata(now, &st, true);
            } else if (st.poll_profile != 0u && (uint32_t)(now - t_vd) >= 1000u) {
                t_vd = now;
                send_vdata(now, &st, false);
            }
            if (g_cell_pending) {
                g_cell_pending = false;
#ifdef CONFIG_CARNAV_MOCK_CAN
                uint16_t cells[MOCK_CELL_COUNT];
                mock_cells(cells, now);
                (void)cn_cellpager_begin(&g_cell, cells, MOCK_CELL_COUNT, now);       /* one complete block, no trailer, no CELL_CHUNKS capability */
#elif defined(CONFIG_CARNAV_REAL_POLLING)
                if (g_cpoller_ok) {              /* paged read through the poller; the pager is filled when it is done */
                    if (cn_poller_cells_start(&g_cpoller, &g_cell)) {
                        cn_webjob_note_ble_cells(&g_wjob);       /* 2026-12-10h: one job at a time for both transports; the web shows who asked */
                    }
                }
#endif
            }
            if (cn_cellpager_active(&g_cell)) {
                uint8_t page[CN_CELLBLOCK_PAGE_LEN_TRAILER];
                if (ble_gatt_max_payload() >= cn_cellpager_page_len(&g_cell)) {      /* 40 bytes, 42 with the chunk trailer */
                    int n = cn_cellpager_next(&g_cell, page, sizeof page);
                    if (n > 0) {
                        (void)ble_gatt_notify_cell(page, (size_t)n);
                    }
                }
            }
#ifdef CONFIG_CARNAV_REAL_POLLING
            if (g_dtc_pending) {                 /* one shot, app-triggered (DTC_CORE_SCOPE.md) */
                g_dtc_pending = false;
                /* 2026-12-10m / 10n: a new request while a read or a cell check runs, or waits for its session: the old job is cancelled (nothing is sent, its late
                 * answer is ignored), the app gets "failed" for the OLD ecu (a stopped cell check: its partial block), and the new read starts below. It is never
                 * refused with 0x84 for that reason. */
                if (g_cpoller_ok) {
                    if ((cn_webjob_stop_mask(&g_wjob, 1u) & 1u) != 0u) {
                        notify_cells_stopped();
                    }
                    if (cn_poller_dtc_state(&g_cpoller) == CN_DTC_RUNNING) {
                        cn_webjob_supersede_dtc(&g_wjob);
                    }
                }
                notify_dtc_none();                       /* the OLD read, if the app still waits for it */
                g_dtc_ecu = g_dtc_req_ecu;
                g_dtc_delivered = false;
                g_dtc_waiting = true;                    /* started (or timed out) right below / in the next rounds */
                g_dtc_wait_t0 = now;
            }
            if (g_dtc_waiting) {
                if (!g_cpoller_ok) {
                    dtc_wait_end(true);
                    notify_dtc_none();
                } else if (cn_poller_dtc_start(&g_cpoller, g_dtc_ecu)) {
                    g_dtc_waiting = false;                    /* running; the batch (if we posted it) ends by itself after the read */
                    cn_webjob_note_ble_dtc(&g_wjob);          /* 2026-12-10h: the web shows this read too (one result slot, source ble) */
                } else if ((uint32_t)(now - g_dtc_wait_t0) >= DTC_WAIT_MS) {
                    dtc_wait_end(true);
                    notify_dtc_none();                        /* no polling session in time: ask again */
                } else if (!g_dtc_batch_posted && g_fsm.profile == (uint8_t)CN_PROFILE_OFF) {
                    g_dtc_batch_posted = true;
                    cn_webjob_ble_batch(&g_wjob, true);       /* between two batches: ask for one (as the web job does); applied by the next tick */
                }
            }
            if (!g_dtc_delivered && g_cpoller_ok) {
                cn_dtc_state_t ds = cn_poller_dtc_state(&g_cpoller);
                if (ds == CN_DTC_DONE) {
                    uint16_t rlen = 0;
                    const uint8_t *rb = cn_poller_dtc_result(&g_cpoller, &rlen);
                    uint8_t out[2u + CN_ISOTP_MAX_PAYLOAD];
                    out[0] = g_dtc_ecu;
                    out[1] = 0x00u;
                    memcpy(&out[2], rb, rlen);
                    (void)ble_gatt_notify_dtc(out, 2u + rlen);
                    g_dtc_delivered = true;
                    g_dtc_batch_posted = false;
                } else if (ds == CN_DTC_FAILED) {
                    uint8_t out[3] = { g_dtc_ecu, 0x01u, cn_poller_dtc_fail_nrc(&g_cpoller) };
                    (void)ble_gatt_notify_dtc(out, sizeof out);
                    g_dtc_delivered = true;
                    g_dtc_batch_posted = false;
                }
            }
#endif
        } else {
#ifdef CONFIG_CARNAV_REAL_POLLING
            ble_jobs_abort();                    // 10p: link gone: the BLE cell check and fault-code read end with it (running ones too), and the batch they posted
#endif
        }
        ble_gatt_set_fast_connection(st.adapter_state == CN_ST_ACTIVE_POLLING || st.adapter_state == CN_ST_CHARGING_POLLING);
        /* 2026-12-10h (multi-frame fix): the rest of the 100 ms round is spent waiting for a NOTIFICATION from the receive interrupt, armed only
         * while a request is outstanding (hal_rx_wake_arm). A frame that arrives then (the first frame of an ISO-TP answer) runs the two bus
         * steps at once, so the flow control leaves within about 1-2 ms instead of at the next 100 ms round (the BMS stops waiting for it at about
         * 75 ms). Everything else stays on the 100 ms grid. cn_fsm_tick is called off-grid already (cn_fsm_request_permit). Still one owner task,
         * still through the gate; nothing is sent from the interrupt. Bounded: at most 64 early rounds per grid step. */
        {
            TickType_t next = wake + pdMS_TO_TICKS(100);
            for (unsigned early = 0; early < 64u; early++) {
                bool pending = hal_rx_wake_arm(cn_gate_outstanding(&g_fsm.gate));
                TickType_t tnow = xTaskGetTickCount();
                if ((int32_t)(next - tnow) <= 0) {
                    break;
                }
                if (!pending && ulTaskNotifyTake(pdTRUE, next - tnow) == 0u) {
                    break;                       /* the grid step is over */
                }
                cn_fsm_tick(&g_fsm);             /* drains the ring: the flow control leaves from here */
#ifdef CONFIG_CARNAV_REAL_POLLING
                if (g_cpoller_ok) {
                    cn_poller_step(&g_cpoller);
                }
#endif
            }
            (void)hal_rx_wake_arm(false);
        }
        vTaskDelayUntil(&wake, pdMS_TO_TICKS(100));
    }
}

void app_main(void)
{
    /* HIGH-1 FAST PATH, before anything else (no NVS, no BLE, no logging): on a timer wake in voltage-poll mode this
     * either goes back to deep sleep within about 100 ms or returns with the voltage confirmed high. */
    bool hv_confirmed = false;
    (void)hal_wake_fast_path(&hv_confirmed);
    esp_log_level_set("*", ESP_LOG_INFO);        /* default level is WARN so that the fast path boot stays quiet */

    hal_early_silent();                          /* transceiver to standby / TXD recessive before anything else runs */
    esp_err_t e = hal_init();
    cn_boot_info_t bi;
    hal_boot_info(&bi);
    bi.hv_wake_confirmed = hv_confirmed;         /* MED-4: lets the core clear a latched undervoltage guard */

    /* HIGH-3: power-cycle counter for the re-pair gesture (only real power-on resets count) */
    bool por = hal_is_power_on_reset();
    cn_repair_boot_t rb = cn_repair_on_boot(hal_pc_counter_get(), por);
    g_pc_count = rb.new_count;
    if (por || rb.new_count != 0u) {
        hal_pc_counter_set(rb.new_count);
    }
    if (e != ESP_OK) {
        bi.init_ok = false;                      /* the core goes to FAULT (T2) */
    }
    g_init_ok = e == ESP_OK;
    /* OTA window: the local gesture "two power-on resets in a row" (the third one is the re-pair gesture) */
    bool web_gesture = cn_ota_window_from_boot(por, rb.new_count, rb.repair);
    bool ota_window = web_gesture && !BOARD_PINS_OWNER_ACCEPTED;
#ifdef CONFIG_CARNAV_WEB_UI
    g_boot_reset = (uint8_t)bi.reset;
    g_boot_wake = (uint8_t)bi.wake;
#ifndef CONFIG_CARNAV_MOCK_CAN
    g_boot_reset_raw = hal_reset_raw();
    g_boot_sleep_why = hal_take_sleep_why();
#endif
#else
    (void)web_gesture;
#endif
    ESP_LOGI(TAG, "CarNav adapter fw %d.%d.%d, board %s, mock=%d, wake=%d reset=%d", FW_MAJOR, FW_MINOR, FW_PATCH,
             BOARD_PROFILE_NAME, (int)G_MOCK, (int)bi.wake, (int)bi.reset);
    ESP_LOGW(TAG, "pins: %s", BOARD_PINS_STATUS);
    ESP_LOGW(TAG, "firmware release 2026-12-10l (%s), protocol 1.%u", CN_FW_VERSION_STR, (unsigned)CN_PROTO_MINOR);

    g_req_q = xQueueCreate(8, sizeof(cn_ctl_request_t));
    cn_sigstore_init(&g_sig);
    cn_cellpager_init(&g_cell);

#ifdef CONFIG_CARNAV_MOCK_CAN
    cn_mock_init(&g_mock, mock_clock, NULL, g_tbl);
    cn_mock_hal(&g_mock, &g_hal);
    g_hal.clock_ms = hal_get()->clock_ms;        /* real time, mock bus */
    g_hal.ctx = &g_mock;
    g_hal.event = mock_event;
    g_hal.enter_deep_sleep = mock_sleep;
    g_hal.assert_owner = hal_get()->assert_owner;
    g_hal.critical_enter = hal_get()->critical_enter;
    g_hal.critical_exit = hal_get()->critical_exit;
    g_hal.reset_request = mock_reset;
    (void)scenario_load((uint8_t)CONFIG_CARNAV_MOCK_SCENARIO, 1);
    bi.wake = CN_WAKE_POWERON;
#else
    g_hal = *hal_get();
    s_hal_sleep = g_hal.enter_deep_sleep;
    g_hal.enter_deep_sleep = real_sleep;
#endif
#ifdef CONFIG_CARNAV_REAL_POLLING
    {
        cn_dtab_err_t de = cn_dtab_validate(&cn_real_dtab, false);       /* TBM / MOCK rows are refused here */
        if (de == CN_DTAB_OK && cn_dtab_make_core(&cn_real_dtab, g_core_dids, &g_core_tbl) == 0) {
            g_tbl = &g_core_tbl;
        } else {
            ESP_LOGW(TAG, "real polling: DID table refused (%s): staying passive", cn_dtab_err_name(de));
        }
    }
#endif
    cn_fsm_boot(&g_fsm, &g_hal, g_tbl, &bi, G_MOCK);
#ifdef CONFIG_CARNAV_SILENT_BUS_V12
    cn_fsm_set_silent_bus(&g_fsm, true);
    cn_fsm_set_batch_mode(&g_fsm, true);          /* 2026-12-04: nothing polls by itself: the app (BLE) or the web page requests every batch of reads */          /* WP2: the car's diagnostic bus is silent until asked: V12 qualifies it */
#endif
#ifdef CONFIG_CARNAV_MOCK_CAN
    poller_init(&g_poller, &g_fsm, g_tbl);
#endif
#ifdef CONFIG_CARNAV_REAL_POLLING
    if (g_tbl == &g_core_tbl) {
        cn_poller_cfg_t pc;
        cn_poller_cfg_default(&pc);             /* allow_mock stays false */
        pc.min_gap_ms = 500u;                   /* 2026-12-07: id3esp32obd2 waits 500 ms between requests (odd answers when fast); 1E3D / 1E32 got no reply at 100 ms */
#ifdef CONFIG_CARNAV_GATE_22_ONLY
        pc.gate_22_only = true;                 /* L-2: the gate whitelist is service 0x22 only (no 0x10 0x01, no 0x3E 0x80) */
#else
        pc.gate_22_only = false;
#endif
        cn_poller_err_t pe = cn_poller_init(&g_cpoller, &g_fsm, &cn_real_dtab, &g_sig, &pc);
        g_cpoller_ok = pe == CN_POLLER_OK;
        cn_webjob_init(&g_wjob, &g_cpoller);      /* 2026-12-10h: web jobs; the HTTP hook refuses (no_poller) when the poller did not start */
        if (!g_cpoller_ok) {
            ESP_LOGW(TAG, "real polling: poller init failed (%d): staying passive", (int)pe);
        }
    }
#endif

    uint8_t mac[6] = { 0 };
    (void)esp_read_mac(mac, ESP_MAC_BT);
    cn_devinfo_t di;
    memset(&di, 0, sizeof di);
    di.min_app_proto_minor = (uint8_t)CN_MIN_APP_PROTO_MINOR;   /* protocol minor 1: an app of minor 0 refuses this adapter (no old/new mix) */
    di.fw_major = FW_MAJOR; di.fw_minor = FW_MINOR; di.fw_patch = FW_PATCH; di.fw_build = FW_BUILD;
    memcpy(di.hw_id, mac, 6);
    di.hw_rev = 0;
    di.mock = G_MOCK;
    di.capabilities = CN_CAP_PASSIVE | CN_CAP_V12 | CN_CAP_BOND_RELEASE;
#ifdef CONFIG_CARNAV_WEB_UI
#ifdef CONFIG_CARNAV_WEB_PERMANENT
    di.capabilities |= CN_CAP_WEB_SWITCH;
#endif
#endif
#ifdef CONFIG_CARNAV_MOCK_CAN
    di.capabilities |= CN_CAP_CELL_BLOCK | CN_CAP_UDS_POLL;
#elif defined(CONFIG_CARNAV_REAL_POLLING)
    /* 2026-12-03: DTC_READ with the poller, CELL_BLOCK only when the DID table has cells (the same bits as cb_ctl_ctx) */
    /* 2026-12-08: CELL_CHUNKS (0x40) when the DID table has the cell range: the cell check runs in chunks and every page has the 2-byte trailer */
    di.capabilities |= cn_caps_real_poll_ex(g_cpoller_ok, g_cpoller_ok ? (uint16_t)g_cpoller.tab->cells.count : 0u,
                                            g_cpoller_ok && g_cpoller.tab->cellrange.count != 0u);
#endif
    uint8_t dib[CN_DEVINFO_LEN];
    (void)cn_devinfo_encode(&di, dib);

    ble_gatt_cfg_t bc = { .get_ctl_ctx = cb_ctl_ctx, .on_request = cb_request, .on_link = cb_link,
                          .on_auth_failure = cb_auth_failure, .clock_ms = hal_clock_ms,
                          .pairing_window_ms = (uint32_t)CONFIG_CARNAV_BLE_PAIRING_WINDOW_S * 1000u,
                          .power_on_reset = por, .repair_gesture = rb.repair,
                          .replace_wake_ms = (uint32_t)CONFIG_CARNAV_BLE_REPLACE_WAKE_S * 1000u,
                          /* S1: a real wake only (not SW / panic / WDT / brownout / OTA reset). 2026-12-09f (B1'): a timer wake counts only as a physical RISE of
                           * V12 (cn_vrise.h): the voltage was low since the last window and is now >= 14.0 V. The locked car rests at 13.2 V: that is no wake. */
                          .replace_wake_opens = cn_replace_wake_rule(bi.wake == CN_WAKE_CAN, bi.wake == CN_WAKE_TIMER, bi.hv_wake_confirmed, hal_wake_rise_confirmed()),
                          /* an adapter without a bond reopens its pairing window at EVERY boot except the periodic voltage-poll wakes that did not
                           * confirm the car: after a deep sleep (CAN or confirmed voltage), a brownout, a watchdog or a quick re-plug that the chip
                           * does not see as a power-on reset, nobody has to find a way to make it pairable (2026-12-03). There is no bond to
                           * protect, and the first device to pair wins as before. With a bond nothing changes. */
                          .wake_opens_window = !(bi.wake == CN_WAKE_TIMER && !bi.hv_wake_confirmed),
                          .ota_ctl = ota_glue_ble_ctl, .ota_data = ota_glue_ble_data, .ota_info = ota_glue_ble_info };
    if (ota_glue_start(hal_fw_info(), ota_window, ota_reboot) != ESP_OK) {
        ESP_LOGE(TAG, "OTA glue start failed: OTA unavailable (USB flashing still works)");
    }
#ifdef CONFIG_CARNAV_WEB_UI
    /* permanent web UI (CONFIG_CARNAV_WEB_PERMANENT): the AP is up from a power-on / CAN-wake boot; after a timer wake (voltage
     * poll) it waits for the car, so the periodic wakes never start a park hold on their own */
    ota_web_set_poll_hook(web_poll_hook);
    ota_web_set_job_hook(web_job_hook);
    ota_web_set_release_hook(ble_gatt_release_bond);   /* the protected web page may release the bond too */
    if (ota_web_start(&g_web_dlog, web_gesture, mac, bi.wake != CN_WAKE_TIMER, rb.repair) != ESP_OK) {
        ESP_LOGE(TAG, "web UI start failed: no WiFi (BLE and USB flashing unaffected)");
    }
#endif
    g_selftest_active = true;                    /* every boot runs it; it confirms a PENDING_VERIFY image */
    if (ble_gatt_start(&bc, mac, dib) != ESP_OK) {
        ESP_LOGE(TAG, "BLE start failed");
    } else {
        g_ble_ok = true;
    }
    xTaskCreate(owner_task, "cn_owner", 6144, NULL, 5, NULL);
}
