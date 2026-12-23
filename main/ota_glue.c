/* SPDX-License-Identifier: Apache-2.0
 * ESP-IDF glue of the OTA core: see ota_glue.h, OTA_DESIGN.md. Not exercised on hardware in this iteration.
 *
 * Tasks: the BLE host task only copies bytes into s_q (ota_glue_ble_*); the OTA task owns s_ota (single owner) and does
 * every flash operation; the owner task of the safety core posts the environment snapshot and runs the self-test step.
 * The ONLY esp_ota_set_boot_partition call is fl_activate, reachable through cn_ota_finish (after signature, hash and fw-info
 * checks; scripts/check_ota.sh) and, only in the permanent web UI (CONFIG_CARNAV_WEB_PERMANENT, owner decision 2026-12-03),
 * through the raw-image finish of the web transport (ota_glue.h): an UNSIGNED raw image, after esp_ota_end validated it and
 * the web side checked the car is parked. */
#include "ota_glue.h"

#include <string.h>

#include "ble_gatt.h"
#include "cn_ota_keys.h"
#include "esp_log.h"
#include "esp_ota_ops.h"
#include "esp_partition.h"
#include "esp_system.h"
#include "esp_task_wdt.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "freertos/queue.h"
#include "freertos/task.h"
#include "nvs.h"
#ifdef CONFIG_CARNAV_WEB_UI
#include "ota_web.h"
#endif

static const char *TAG = "cn_ota";

/* second review L3: a full window at the smallest MTU (196: chunk_max 183) is ceil(8192 / 183) = 45 chunks, plus a few
 * Control writes: 49 entries of ~250 bytes (about 12 KB) */
#define OTA_Q_DEPTH ((CN_OTA_WINDOW_BYTES + CN_OTA_CHUNK_MIN_SESSION - 1u) / CN_OTA_CHUNK_MIN_SESSION + 4u)
#define OTA_NVS_NS "cn_ota"
#define OTA_NVS_MIN "minv"
#define OTA_MSG_CTL 1u
#define OTA_MSG_DATA 2u
#define OTA_MSG_WCTL 3u                          /* web transport (CONFIG_CARNAV_WEB_UI): the same cn_ota, another byte source */
#define OTA_MSG_WDATA 4u
/* round 3 M3: a PENDING_VERIFY image is rolled back by a timer that does not depend on the owner task (a hung owner task never
 * runs the 180 s self-test deadline, and with CONFIG_ESP_TASK_WDT_PANIC=y only the watchdog would end it). The timer fires
 * OTA_WD_MARGIN_MS after the self-test deadline, marks the image invalid, posts the HAL-hook restart and, because a hung owner
 * task never executes it, restarts plainly OTA_WD_GRACE_MS later. */
#define OTA_WD_MARGIN_MS 10000u
#define OTA_WD_GRACE_MS 2000u
/* round 3 M3 / L4: the core is held awake for a session only while the OTA task is alive (heartbeat younger than
 * OTA_BEAT_STALE_MS) and for at most the session limit plus a margin; a PENDING_VERIFY image holds the core awake until the
 * watchdog deadline (a requested sleep is deferred, not turned into a rollback) */
#define OTA_BEAT_STALE_MS 15000u
#define OTA_HOLD_MAX_MS (CN_OTA_SESSION_MAX_MS + 30000u)

typedef struct {
    uint8_t kind;
    uint16_t len;
    uint16_t mtu;
    uint8_t d[CN_OTA_CHUNK_PREFIX + CN_OTA_CHUNK_MAX];        /* 244 >= BEGIN (193) */
} ota_msg_t;

static cn_ota_t s_ota;                           /* OTA task only */
static QueueHandle_t s_q;
static portMUX_TYPE s_mux = portMUX_INITIALIZER_UNLOCKED;
static cn_ota_env_t s_env;                       /* under s_mux */
static uint8_t s_info[CN_OTA_INFO_LEN];          /* under s_mux, refreshed by the OTA task */
static volatile bool s_busy;
static volatile bool s_pending;                  /* the running image is PENDING_VERIFY */
static volatile uint32_t s_min;                  /* anti-rollback floor (NVS) */
static volatile uint32_t s_running;              /* fw-info version of this image */
static volatile bool s_open_req;                 /* window open request from the owner task (button) */
static volatile bool s_activated;                /* fl_activate succeeded in this boot (otadata now selects the new image) */
static volatile uint32_t s_beat_ms;              /* round 3 M3: now_ms() of the OTA task's last loop (heartbeat) */
static uint8_t s_begin_q;                        /* round 3 L8: BEGIN control writes queued but not processed yet (under s_mux) */
static volatile uint32_t s_sess_serial;          /* round 4 N2: +1 for every session the OTA task starts (under s_mux; wraps harmlessly) */
static bool s_pub_active;                        /* OTA task only: session state published by the previous publish() */
static uint32_t s_pub_start;                     /* OTA task only: its session_start_ms */
static volatile bool s_wdt_fail;                 /* round 4 N3: a task could not be subscribed to the task watchdog */
static uint32_t s_hold_since;                    /* owner task only: when the current session hold started */
static uint32_t s_hold_ser;                      /* owner task only: s_sess_serial of the session the hold belongs to */
static bool s_hold_on, s_hold_cut;               /* owner task only */
static esp_timer_handle_t s_wd_timer;            /* round 3 M3: independent rollback timer of a PENDING_VERIFY image */
static bool s_wd_fired;                          /* the timer already marked the image invalid (under s_mux) */
static bool s_confirming;                        /* the owner task is confirming the image right now (under s_mux) */
static bool s_selftest_done;
static bool s_started;
static void (*s_reboot)(void);

/* flash writer state (OTA task only) */
static const esp_partition_t *s_part;
static esp_ota_handle_t s_h;
static bool s_h_open;
static uint32_t s_written;
#ifdef CONFIG_CARNAV_WEB_UI
static volatile bool s_web_raw;                  /* permanent web UI: a raw image write owns the flash writer (under s_mux) */
static volatile bool s_web_hold;                 /* permanent web UI: the AP must stay up (car awake / park hold) */
#endif

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

/* ------------------------------------------------------------------ flash writer (cn_ota_flash_t) */

static int fl_begin(void *ctx, uint32_t image_len)
{
    (void)ctx;
    const esp_partition_t *run = esp_ota_get_running_partition();
    const esp_partition_t *p = esp_ota_get_next_update_partition(NULL);
    if (p == NULL || p == run || image_len > p->size) {
        return -1;                               /* never the running slot */
    }
#ifdef CONFIG_CARNAV_WEB_UI
    if (ctx == NULL && s_web_raw) {
        return -1;                               /* cn_ota (ctx NULL) while a raw web write owns the writer: refused */
    }
#endif
    if (esp_ota_begin(p, OTA_WITH_SEQUENTIAL_WRITES, &s_h) != ESP_OK) {
        return -1;
    }
    s_part = p;
    s_h_open = true;
    s_written = 0;
    return 0;
}

static int fl_write(void *ctx, uint32_t offset, const uint8_t *d, size_t n)
{
    (void)ctx;
    if (!s_h_open || offset != s_written) {
        return -1;
    }
    if (esp_ota_write(s_h, d, n) != ESP_OK) {
        return -1;
    }
    s_written += (uint32_t)n;
    return 0;
}

static int fl_finish(void *ctx)
{
    (void)ctx;
    if (!s_h_open) {
        return -1;
    }
    s_h_open = false;
    return esp_ota_end(s_h) == ESP_OK ? 0 : -1;   /* validates the app image (esp_image_verify) */
}

static int fl_activate(void *ctx)
{
    (void)ctx;
    if (s_part == NULL || s_h_open) {
        return -1;
    }
    if (esp_ota_set_boot_partition(s_part) != ESP_OK) {             /* otadata: NEW -> PENDING_VERIFY at next boot */
        return -1;
    }
    s_activated = true;                                             /* never cleared: otadata stays switched */
    return 0;
}

static void fl_abort(void *ctx)
{
    (void)ctx;
    if (s_h_open) {
        (void)esp_ota_abort(s_h);
    }
    s_h_open = false;
    s_part = NULL;
}

#ifdef CONFIG_CARNAV_WEB_UI
static bool s_web_owner;                         /* OTA task only: the current cn_ota session was opened by the web transport */
static char s_slot[16];                          /* label of the running partition (status page) */
#endif

static void notify_cb(void *ctx, const uint8_t *b, size_t n)
{
    (void)ctx;
    (void)ble_gatt_notify_ota(b, n);              /* dropped if not subscribed / no secure link: the phone polls STATUS */
#ifdef CONFIG_CARNAV_WEB_UI
    ota_web_on_notify(b, n);                      /* the web upload reads the same RESP / ACK / NAK / EVENT stream */
#endif
}

/* ------------------------------------------------------------------ OTA task */

static void env_get(cn_ota_env_t *e)
{
    portENTER_CRITICAL(&s_mux);
    *e = s_env;
    portEXIT_CRITICAL(&s_mux);
}

static void publish(const cn_ota_env_t *e, uint32_t now)
{
    uint8_t info[CN_OTA_INFO_LEN];
    cn_ota_info(&s_ota, e, now, info);
    bool act = cn_ota_session_active(&s_ota);
    /* round 4 N2: an ABORT then a BEGIN can both land inside one 100 ms owner tick, so the owner never sees the idle gap in
     * between: every new session (inactive -> active, or another session_start_ms) bumps a serial the owner compares */
    bool fresh = act && (!s_pub_active || s_ota.session_start_ms != s_pub_start);
    s_pub_active = act;
    s_pub_start = s_ota.session_start_ms;
    portENTER_CRITICAL(&s_mux);
    memcpy(s_info, info, sizeof s_info);
    if (fresh) {
        s_sess_serial++;
    }
    portEXIT_CRITICAL(&s_mux);
    s_busy = act;
    s_beat_ms = now;
}

/* round 4 N3: a task that cannot be subscribed to the task watchdog is not reset when it hangs. Log it and remember it: the
 * self-test of a PENDING_VERIFY image then fails (rollback), so an image that cannot arm its watchdog is not kept. */
void ota_glue_wdt_report(const char *who, esp_err_t err)
{
    if (err == ESP_OK) {
        return;
    }
    s_wdt_fail = true;
    ESP_LOGE(TAG, "task watchdog: %s could not be subscribed (err 0x%x): a hung task would not reset the chip", who, (unsigned)err);
}

#ifdef CONFIG_CARNAV_WEB_UI
/* A message of the web transport (ota_web.c posted it after window + token + Host / Origin checks). `transport_ok` = the web
 * layer's checks replace the bonded-BLE-link input of the interlocks (link_connected / link_secure); every other rule is the
 * unchanged cn_ota one. Only the session this transport opened can be fed or aborted from the web (s_web_owner), a BEGIN
 * that would resume somebody else's session is answered with an EVENT (never taken over). */
static void web_msg(const ota_msg_t *m, const cn_ota_env_t *e, uint32_t now, bool *begin_done)
{
    cn_ota_env_t ew = *e;
    ew.link_connected = true;
    ew.link_secure = true;
    if (m->kind == OTA_MSG_WDATA) {
        if (s_web_owner) {
            cn_ota_on_data(&s_ota, m->d, m->len, &ew, now);
        }
        return;
    }
    if (m->len == 0u) {
        return;
    }
    uint8_t op = m->d[0];
    if (op == CN_OTA_OP_BEGIN) {
        bool was = cn_ota_session_active(&s_ota);
        cn_ota_on_control(&s_ota, m->d, m->len, &ew, 247, now);       /* MTU 247: chunk_max 234 */
        *begin_done = true;
        if (cn_ota_session_active(&s_ota)) {
            if (!was) {
                s_web_owner = true;
            } else {
                uint8_t ev[CN_OTA_EVENT_LEN] = { CN_OTA_N_EVENT, (uint8_t)s_ota.state, (uint8_t)(CN_OTA_ERR_BUSY & 0xFFu),
                                                 (uint8_t)(CN_OTA_ERR_BUSY >> 8), 0, 0, 0, 0 };
                ota_web_on_notify(ev, sizeof ev);                       /* a resume of another session: tell the web side to give up */
            }
        }
    } else if (op == CN_OTA_OP_REBOOT || (s_web_owner && (op == CN_OTA_OP_ABORT || op == CN_OTA_OP_FINISH))) {
        cn_ota_on_control(&s_ota, m->d, m->len, &ew, 247, now);
    }
}
#endif

/* one iteration of the OTA task (also driven directly by the host glue tests) */
static void ota_step(TickType_t wait)
{
    ota_msg_t m;
    cn_ota_env_t e;
    bool got = xQueueReceive(s_q, &m, wait) == pdTRUE;
    bool begin_done = false;
    env_get(&e);
    s_ota.cfg.min_version = s_min;               /* raised by the self-test step of this boot */
    s_ota.cfg.pending_verify = s_pending;
    uint32_t now = now_ms();
    if (s_open_req) {
        s_open_req = false;
        cn_ota_open_window(&s_ota, now, CN_OTA_WINDOW_MS);
        ESP_LOGW(TAG, "OTA window OPEN for %u s (button)", (unsigned)(CN_OTA_WINDOW_MS / 1000u));
    }
    if (got) {
        if (m.kind == OTA_MSG_CTL) {
#ifdef CONFIG_CARNAV_WEB_UI
            if (m.len == 1u && m.d[0] == CN_OTA_OP_WIFI_ON) {
                /* WIFI_ON is not a cn_ota command: the web layer applies its own window rules (cn_webwin_open) */
                ota_web_on_wifi_on(&e, m.mtu, now, s_ota.window_open && (int32_t)(now - s_ota.window_end_ms) < 0, notify_cb);
            } else
#endif
            {
                cn_ota_on_control(&s_ota, m.d, m.len, &e, m.mtu, now);
                begin_done = m.len > 0u && m.d[0] == CN_OTA_OP_BEGIN;
            }
#ifdef CONFIG_CARNAV_WEB_UI
        } else if (m.kind == OTA_MSG_WCTL || m.kind == OTA_MSG_WDATA) {
            web_msg(&m, &e, now, &begin_done);
#endif
        } else {
            cn_ota_on_data(&s_ota, m.d, m.len, &e, now);
        }
    }
    cn_ota_env_t et = e;
#ifdef CONFIG_CARNAV_WEB_UI
    if (s_web_owner) {
        et.link_connected = true;                /* the web session has no BLE link: its transport_ok is the web layer's */
        et.link_secure = true;
    }
#endif
    cn_ota_tick(&s_ota, &et, now);
#ifdef CONFIG_CARNAV_WEB_UI
    if (!cn_ota_session_active(&s_ota)) {
        s_web_owner = false;
    }
#endif
    publish(&e, now);
    if (begin_done) {
        portENTER_CRITICAL(&s_mux);              /* only now: s_busy already shows the session this BEGIN opened */
        if (s_begin_q != 0u) {
            s_begin_q--;
        }
        portEXIT_CRITICAL(&s_mux);
    }
    if (cn_ota_reboot_due(&s_ota, &e, now)) {           /* re-checks the interlocks at this moment (CONTRACT v3) */
        ESP_LOGW(TAG, "rebooting into the new image (it starts PENDING_VERIFY)");
        if (s_reboot != NULL) {
            s_reboot();                          /* posts the restart to the owner task (HAL reset hook, TXD recessive) */
        } else {
            esp_restart();
        }
    }
}

static void ota_task(void *arg)
{
    (void)arg;
    ota_glue_wdt_report("OTA task", esp_task_wdt_add(NULL));
    for (;;) {
        (void)esp_task_wdt_reset();
        ota_step(pdMS_TO_TICKS(100));
    }
}

/* ------------------------------------------------------------------ rollback timer (round 3 M3) */

/* esp_timer task context, independent of the owner task and of the OTA task. Stage 1 (once): the image is still PENDING_VERIFY
 * and the owner task is not confirming it: mark it invalid (the bootloader boots the previous image at the next reset), post
 * the restart through the HAL hook (the owner task does it within 100 ms if it is alive) and arm stage 2. Stage 2: the owner
 * task did not restart (it is hung): plain esp_restart(). With CONFIG_ESP_TASK_WDT_PANIC=y the task watchdog resets a hung
 * owner task after 5 s anyway; this timer is the second, independent path and works for a task that keeps feeding the watchdog. */
static void wd_cb(void *arg)
{
    (void)arg;
    bool stage2 = false;
    bool run = false;
    portENTER_CRITICAL(&s_mux);
    if (s_wd_fired) {
        stage2 = true;
    } else if (s_pending && !s_confirming) {
        s_wd_fired = true;
        run = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (stage2) {
        ESP_LOGE(TAG, "rollback watchdog: the owner task did not restart: plain restart");
        esp_restart();
        return;
    }
    if (!run) {
        return;                                  /* confirmed in time (or being confirmed): nothing to do */
    }
    ESP_LOGE(TAG, "rollback watchdog: the image was not confirmed by the self-test deadline: rolling back");
    if (esp_ota_mark_app_invalid_rollback() != ESP_OK) {
        ESP_LOGE(TAG, "rollback watchdog: no previous image to roll back to: staying on this one");
        portENTER_CRITICAL(&s_mux);
        s_wd_fired = false;                      /* nothing was condemned: a late self-test PASS may still confirm it */
        portEXIT_CRITICAL(&s_mux);
        return;
    }
    if (s_reboot != NULL) {
        s_reboot();
    }
    if (esp_timer_start_once(s_wd_timer, (uint64_t)OTA_WD_GRACE_MS * 1000u) != ESP_OK) {
        esp_restart();                           /* cannot arm stage 2: restart now */
    }
}

static void wd_arm(void)
{
    s_wd_fired = false;
    s_confirming = false;
    esp_timer_create_args_t a;
    memset(&a, 0, sizeof a);
    a.callback = wd_cb;
    a.arg = NULL;
    a.dispatch_method = ESP_TIMER_TASK;
    a.name = "cn_ota_wd";
    if (esp_timer_create(&a, &s_wd_timer) != ESP_OK) {
        ESP_LOGE(TAG, "rollback watchdog timer could not be created (the owner task's self-test deadline still applies)");
        s_wd_timer = NULL;
        return;
    }
    uint32_t due = CN_OTA_SELFTEST_DEADLINE_MS + OTA_WD_MARGIN_MS;
    uint32_t now = now_ms();
    uint64_t us = due > now ? (uint64_t)(due - now) * 1000u : 1000u;
    if (esp_timer_start_once(s_wd_timer, us) != ESP_OK) {
        ESP_LOGE(TAG, "rollback watchdog timer could not be started");
    }
}

/* ------------------------------------------------------------------ public */

esp_err_t ota_glue_start(const uint8_t *fw_info, bool open_window, void (*reboot)(void))
{
    cn_ota_fwinfo_t fi;
    /* round 3 I3: the trial state and the restart hook are recorded BEFORE the fw-info parse, so an image without a parseable
     * record (OTA disabled) that fails its self-test is still rolled back */
    s_reboot = reboot;
    const esp_partition_t *run = esp_ota_get_running_partition();
#ifdef CONFIG_CARNAV_WEB_UI
    if (run != NULL) {                           /* status page: label of the running slot (copied by hand, no libc call) */
        size_t i = 0;
        for (; i + 1u < sizeof s_slot && run->label[i] != '\0'; i++) {
            s_slot[i] = run->label[i];
        }
        s_slot[i] = '\0';
    }
#endif
    esp_ota_img_states_t st;
    s_pending = run != NULL && esp_ota_get_state_partition(run, &st) == ESP_OK && st == ESP_OTA_IMG_PENDING_VERIFY;
    if (s_pending) {
        wd_arm();                                /* round 3 M3: rollback at the deadline even if the owner task hangs */
    }
    if (fw_info == NULL || !cn_ota_fwinfo_parse(fw_info, CN_OTA_FWINFO_LEN, &fi)) {
        ESP_LOGE(TAG, "no fw-info record: OTA disabled");
        return ESP_FAIL;
    }
    s_running = fi.fw_version;
    uint32_t mv = 0;
    nvs_handle_t h;
    if (nvs_open(OTA_NVS_NS, NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u32(h, OTA_NVS_MIN, &mv) != ESP_OK) {
            mv = 0;
        }
        nvs_close(h);
    }
    s_min = mv;
    cn_ota_cfg_t c;
    memset(&c, 0, sizeof c);
    c.keys = cn_ota_prod_keys;                    /* PRODUCTION keys only (scripts/check_ota.sh) */
    c.board_id = fi.board_id;
    c.running_version = fi.fw_version;
    c.min_version = mv;
    c.pending_verify = s_pending;
    c.mock_build = (fi.flags & CN_OTA_FWI_MOCK) != 0u;
    c.flash.ctx = NULL;
    c.flash.begin = fl_begin;
    c.flash.write = fl_write;
    c.flash.finish = fl_finish;
    c.flash.activate = fl_activate;
    c.flash.abort = fl_abort;
    c.notify = notify_cb;
    cn_ota_init(&s_ota, &c);
    if (open_window && !s_pending) {
        cn_ota_open_window(&s_ota, now_ms(), CN_OTA_WINDOW_MS);
        ESP_LOGW(TAG, "OTA window OPEN for %u s (local gesture)", (unsigned)(CN_OTA_WINDOW_MS / 1000u));
    }
    ESP_LOGI(TAG, "fw version %u (%s), min %u, %s, keys %s", (unsigned)fi.fw_version, fi.version_str, (unsigned)mv,
             s_pending ? "PENDING_VERIFY" : "confirmed", cn_ota_keys_present(cn_ota_prod_keys, CN_OTA_KEY_SLOTS) ? "yes" : "NONE");
    s_q = xQueueCreate(OTA_Q_DEPTH, sizeof(ota_msg_t));
    if (s_q == NULL) {
        return ESP_ERR_NO_MEM;
    }
    cn_ota_env_t e;
    memset(&e, 0, sizeof e);
    publish(&e, now_ms());
    if (xTaskCreate(ota_task, "cn_ota", 6144, NULL, 4, NULL) != pdPASS) {
        return ESP_ERR_NO_MEM;
    }
    s_started = true;
    return ESP_OK;
}

void ota_glue_set_env(const cn_ota_env_t *e)
{
    portENTER_CRITICAL(&s_mux);
    s_env = *e;
    portEXIT_CRITICAL(&s_mux);
}

bool ota_glue_busy(void)
{
    return s_busy;
}

bool ota_glue_pending_verify(void)
{
    return s_pending;
}

/* owner task, once per loop BEFORE cn_fsm_tick: the core must not enter a quiet / requested deep sleep now (it is deferred,
 * not dropped). True while
 *  - a session exists or a BEGIN is queued (round 3 L8: the OTA task publishes s_busy only after it has processed the write),
 *    but only while the OTA task is alive (round 3 M3: heartbeat younger than OTA_BEAT_STALE_MS) and at most OTA_HOLD_MAX_MS
 *    per session, so a hung OTA task cannot keep the core awake for good;
 *  - the running image is PENDING_VERIFY and the rollback deadline has not passed (round 3 L4: a sleep request in the first
 *    minutes of a new image is deferred; it neither rolls back a healthy update nor is lost). Bounded: after the deadline the
 *    image is confirmed or rolled back. The undervoltage sleep is never held. */
bool ota_glue_ap_hold(void)
{
#ifdef CONFIG_CARNAV_WEB_UI
    return s_web_hold || s_web_raw;
#else
    return false;
#endif
}

bool ota_glue_hold_awake(void)
{
    uint8_t bq;
    uint32_t ser;
    uint32_t beat;
    bool busy;
    portENTER_CRITICAL(&s_mux);
    bq = s_begin_q;
    ser = s_sess_serial;
    busy = s_busy;
    beat = s_beat_ms;                            /* round 4 N1: the heartbeat is read BEFORE the clock ... */
    portEXIT_CRITICAL(&s_mux);
    uint32_t now = now_ms();                     /* ... so a newer heartbeat cannot make now - beat wrap (and it is clamped below) */
    bool trial = s_pending && now < CN_OTA_SELFTEST_DEADLINE_MS + OTA_WD_MARGIN_MS;
#ifdef CONFIG_CARNAV_WEB_UI
    bool web = s_web_hold || s_web_raw;          /* permanent web UI: AP wanted (car awake / park hold, bounded by its timer) */
#else
    bool web = false;
#endif
    if (!busy && bq == 0u) {
        s_hold_on = false;
        s_hold_cut = false;
        return trial || web;
    }
    if (!s_hold_on || ser != s_hold_ser) {       /* round 4 N2: a new session (even without an idle gap) restarts the hold */
        s_hold_on = true;
        s_hold_cut = false;
        s_hold_since = now;
        s_hold_ser = ser;
    }
    int32_t age = (int32_t)(now - beat);
    if (age < 0) {
        age = 0;                                 /* a heartbeat newer than our clock reading is a live OTA task */
    }
    if (!s_hold_cut && ((uint32_t)age >= OTA_BEAT_STALE_MS || (uint32_t)(now - s_hold_since) >= OTA_HOLD_MAX_MS)) {
        s_hold_cut = true;                       /* stays cut until the session / queued BEGIN is gone */
        ESP_LOGE(TAG, "OTA task silent or session too long: the core is no longer held awake");
    }
    return !s_hold_cut || trial || web;
}

bool ota_glue_activated(void)
{
    return s_activated;
}

bool ota_glue_reset_instead_of_sleep(void)
{
    return s_pending || s_activated;
}

void ota_glue_open_window(void)
{
    if (!s_started || s_pending) {
        return;                                   /* never while the running image is still on trial */
    }
    s_open_req = true;                            /* applied by the OTA task (single owner of s_ota) */
}

bool ota_glue_selftest_step(const cn_ota_selftest_in_t *in)
{
    if (s_selftest_done || in == NULL) {
        return false;
    }
    cn_ota_selftest_t r = cn_ota_selftest_eval(in);
    if (r == CN_OTA_SELFTEST_WAIT) {
        return true;
    }
    if (r == CN_OTA_SELFTEST_PASS && s_wdt_fail) {
        ESP_LOGE(TAG, "self-test: the task watchdog could not be armed for every task: treated as FAILED");
        r = CN_OTA_SELFTEST_FAIL;                /* round 4 N3: fail safe, a pending image is rolled back */
    }
    s_selftest_done = true;
    if (r == CN_OTA_SELFTEST_FAIL) {
        ESP_LOGE(TAG, "self-test FAILED (uptime %u ms, tx attempts %u)", (unsigned)in->uptime_ms,
                 (unsigned)in->can_tx_attempts);
        if (s_pending) {
            /* review L3: mark it invalid, then restart through the HAL reset hook (TXD held recessive, as every software
             * reset); the bootloader then boots the previous image. Plain esp_restart only if there is no hook. */
            ESP_LOGE(TAG, "rolling back to the previous image");
            if (esp_ota_mark_app_invalid_rollback() == ESP_OK) {
                if (s_reboot != NULL) {
                    s_reboot();                  /* posted: the owner task (this one) restarts right after this step */
                    return false;
                }
                esp_restart();
            }
            ESP_LOGE(TAG, "no previous image to roll back to: staying on this one");
        }
        return false;
    }
    if (s_pending) {
        bool go;
        portENTER_CRITICAL(&s_mux);
        go = !s_wd_fired;                        /* the rollback timer already condemned the image: do not confirm it */
        s_confirming = go;
        portEXIT_CRITICAL(&s_mux);
        if (!go) {
            return false;
        }
        if (esp_ota_mark_app_valid_cancel_rollback() != ESP_OK) {
            portENTER_CRITICAL(&s_mux);
            s_confirming = false;                /* not confirmed: the timer may still roll it back */
            portEXIT_CRITICAL(&s_mux);
            ESP_LOGE(TAG, "could not confirm the image: it rolls back at the next reset");
            return false;
        }
        s_pending = false;
        if (s_wd_timer != NULL) {
            (void)esp_timer_stop(s_wd_timer);
        }
        ESP_LOGW(TAG, "new image confirmed (self-test passed)");
    }
    /* anti-rollback floor: raised only now, after this image proved healthy */
    uint32_t nm = cn_ota_min_after_confirm(s_min, s_running);
    if (nm != s_min) {
        nvs_handle_t h;
        if (nvs_open(OTA_NVS_NS, NVS_READWRITE, &h) == ESP_OK) {
            if (nvs_set_u32(h, OTA_NVS_MIN, nm) == ESP_OK && nvs_commit(h) == ESP_OK) {
                s_min = nm;
            }
            nvs_close(h);
        }
    }
    return false;
}

uint8_t ota_glue_ble_ctl(const uint8_t *b, size_t n, uint16_t mtu)
{
    uint8_t a = cn_ota_ctl_wellformed(b, n);
    if (a != 0u) {
        return a;
    }
    if (!s_started) {
        return CN_OTA_ATT_BUSY;
    }
    ota_msg_t m;
    m.kind = OTA_MSG_CTL;
    m.len = (uint16_t)n;
    m.mtu = mtu;
    memcpy(m.d, b, n);
    bool is_begin = b[0] == CN_OTA_OP_BEGIN;
    if (is_begin) {
        portENTER_CRITICAL(&s_mux);              /* round 3 L8: visible to the sleep decision before the OTA task runs */
        if (s_begin_q < 255u) {
            s_begin_q++;
        }
        portEXIT_CRITICAL(&s_mux);
    }
    if (xQueueSend(s_q, &m, 0) == pdTRUE) {
        return 0u;
    }
    if (is_begin) {
        portENTER_CRITICAL(&s_mux);
        if (s_begin_q != 0u) {
            s_begin_q--;
        }
        portEXIT_CRITICAL(&s_mux);
    }
    return CN_OTA_ATT_BUSY;
}

void ota_glue_ble_data(const uint8_t *b, size_t n)
{
    if (!s_started || b == NULL) {
        return;
    }
    ota_msg_t m;
    m.kind = OTA_MSG_DATA;
    m.mtu = 0;
    if (n > sizeof m.d) {
        m.len = 0;                                /* too long: delivered as an empty write, answered NAK 0x0124 */
    } else {
        m.len = (uint16_t)n;
        memcpy(m.d, b, n);
    }
    (void)xQueueSend(s_q, &m, 0);                 /* queue full: dropped, the phone sees a gap NAK and resends */
}

void ota_glue_ble_info(uint8_t out[CN_OTA_INFO_LEN])
{
    portENTER_CRITICAL(&s_mux);
    memcpy(out, s_info, CN_OTA_INFO_LEN);
    portEXIT_CRITICAL(&s_mux);
}

#ifdef CONFIG_CARNAV_WEB_UI
/* ------------------------------------------------------------------ web transport (ota_web.c) */

/* the web transport's way into cn_ota: the same queue, the same OTA task, the same flash writer. Only BEGIN / ABORT / FINISH /
 * REBOOT, only well-formed, and only a Data chunk that fits the queue entry. Returns 0 when queued. */
int ota_glue_web_ctl(const uint8_t *b, size_t n)
{
    if (!s_started || b == NULL || n == 0u || n > CN_OTA_BEGIN_LEN || cn_ota_ctl_wellformed(b, n) != 0u) {
        return -1;
    }
    uint8_t op = b[0];
    if (op != CN_OTA_OP_BEGIN && op != CN_OTA_OP_ABORT && op != CN_OTA_OP_FINISH && op != CN_OTA_OP_REBOOT) {
        return -1;
    }
    ota_msg_t m;
    m.kind = OTA_MSG_WCTL;
    m.len = (uint16_t)n;
    m.mtu = 247;
    memcpy(m.d, b, n);
    if (op == CN_OTA_OP_BEGIN) {
        portENTER_CRITICAL(&s_mux);
        if (s_begin_q < 255u) {
            s_begin_q++;                          /* visible to the sleep decision before the OTA task runs (round 3 L8) */
        }
        portEXIT_CRITICAL(&s_mux);
    }
    if (xQueueSend(s_q, &m, 0) == pdTRUE) {
        return 0;
    }
    if (op == CN_OTA_OP_BEGIN) {
        portENTER_CRITICAL(&s_mux);
        if (s_begin_q != 0u) {
            s_begin_q--;
        }
        portEXIT_CRITICAL(&s_mux);
    }
    return -1;
}

int ota_glue_web_data(const uint8_t *b, size_t n)
{
    if (!s_started || b == NULL || n == 0u || n > CN_OTA_CHUNK_PREFIX + CN_OTA_CHUNK_MAX) {
        return -1;
    }
    ota_msg_t m;
    m.kind = OTA_MSG_WDATA;
    m.len = (uint16_t)n;
    m.mtu = 0;
    memcpy(m.d, b, n);
    return xQueueSend(s_q, &m, 0) == pdTRUE ? 0 : -1;
}

bool ota_glue_window_open(void)
{
    uint8_t f;
    portENTER_CRITICAL(&s_mux);
    f = s_info[1];
    portEXIT_CRITICAL(&s_mux);
    return (f & CN_OTA_IF_WINDOW_OPEN) != 0u;
}

void ota_glue_get_env(cn_ota_env_t *e)
{
    env_get(e);
}

const char *ota_glue_running_slot(void)
{
    return s_slot;
}

#ifdef CONFIG_CARNAV_WEB_PERMANENT
/* ------------------------------------------------------------------ permanent web UI (ota_glue.h) */

static int s_raw_tag;                            /* fl_* ctx of the raw web write (cn_ota passes NULL) */

void ota_glue_set_web_hold(bool hold)
{
    s_web_hold = hold;
}

/* HTTP server task. The flash writer state is otherwise the OTA task's: it is taken only while no cn_ota session exists and no
 * BEGIN is queued, and while s_web_raw is set cn_ota's flash.begin is refused (fl_begin), so the two never share it. */
int ota_glue_web_raw_begin(uint32_t len)
{
    bool ok;
    portENTER_CRITICAL(&s_mux);
    ok = s_started && !s_busy && s_begin_q == 0u && !s_h_open && !s_web_raw;
    if (ok) {
        s_web_raw = true;
    }
    portEXIT_CRITICAL(&s_mux);
    if (!ok) {
        return -1;
    }
    if (fl_begin(&s_raw_tag, len) != 0) {
        s_web_raw = false;
        return -1;
    }
    return 0;
}

int ota_glue_web_raw_write(const uint8_t *d, size_t n)
{
    if (!s_web_raw) {
        return -1;
    }
    return fl_write(&s_raw_tag, s_written, d, n);
}

int ota_glue_web_raw_finish(void)
{
    if (!s_web_raw) {
        return -1;
    }
    int r = fl_finish(&s_raw_tag);               /* esp_ota_end: the image checksum / validation */
    if (r == 0) {
        r = fl_activate(&s_raw_tag);             /* otadata: the new image starts PENDING_VERIFY at the next reset */
    } else {
        fl_abort(&s_raw_tag);
    }
    s_web_raw = false;
    if (r == 0) {
        ESP_LOGW(TAG, "web: raw image written (%u bytes) and activated (it starts on trial)", (unsigned)s_written);
    }
    return r;
}

void ota_glue_web_raw_abort(void)
{
    if (!s_web_raw) {
        return;
    }
    fl_abort(&s_raw_tag);
    s_web_raw = false;
}

void ota_glue_web_raw_reboot(void)
{
    ESP_LOGW(TAG, "web: restarting into the new image (it starts PENDING_VERIFY, rolls back unless its self-test passes)");
    if (s_reboot != NULL) {
        s_reboot();                              /* posted: the owner task runs the HAL reset hook (TXD recessive) */
    } else {
        esp_restart();
    }
}
#endif
#endif
