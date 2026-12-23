/* SPDX-License-Identifier: Apache-2.0
 * ESP-IDF glue of the adapter web UI. See ota_web.h and OTA_WEB_DESIGN.md. NOT exercised on hardware in this iteration (compile
 * check only): SoftAP bring-up, WPA2 join, coexistence with NimBLE, heap, throughput and teardown are bench items.
 *
 * Tasks: web_task (priority 3, below the OTA and owner tasks) runs the window rules every 100 ms and brings the AP + HTTP server
 * up / down; the HTTP server task runs h_any / h_upload; the OTA task calls ota_web_on_wifi_on / ota_web_on_notify; the owner
 * task calls ota_web_post. One mutex (s_lock) guards the cn_web core; the log hook and the notification mailbox use small
 * spinlock-guarded rings so they never wait for it. */
#include "ota_web.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "esp_event.h"
#include "esp_heap_caps.h"
#include "esp_http_server.h"
#include "esp_log.h"
#include "esp_netif.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "esp_wifi.h"
#include "freertos/FreeRTOS.h"
#include "freertos/semphr.h"
#include "freertos/task.h"
#include "ota_glue.h"
#include "sdkconfig.h"
#ifdef CN_WEB_PERMANENT
#include "nvs.h"
#endif

static const char *TAG = "cn_web";

#define WEB_TICK_MS 100u
#define WEB_STAGE_N 16u
#define WEB_STAGE_TEXT 160u
#define WEB_MB_N 16u
#define WEB_UP_BUF 2048u

static cn_web_t s_web;                            /* under s_lock */
static cn_web_up_t s_up;                          /* under s_lock */
static SemaphoreHandle_t s_lock;
static bool s_started;
static volatile bool s_up_busy;                   /* written under s_lock: one upload at a time; ota_web_busy() reads it */
static volatile bool s_ap_up;                     /* written by the web task only; ota_web_ap_up() reads it (Status flag) */
static bool s_was_wanted;                         /* web task only: the window state of the previous tick */
static uint8_t s_mac[6];
static bool s_diag;                               /* boot gesture: read-only web gate, valid until s_diag_until */
static uint32_t s_diag_until;
static httpd_handle_t s_httpd;
static esp_netif_t *s_netif;
static esp_log_level_t s_log_default;

/* ESP_LOG staging (any task -> web task / handlers) */
static struct { uint32_t ms; char t[WEB_STAGE_TEXT]; } s_stage[WEB_STAGE_N];
static uint8_t s_st_head, s_st_tail;
static portMUX_TYPE s_st_mux = portMUX_INITIALIZER_UNLOCKED;
static volatile uint8_t s_cap;                    /* mirror of the web log level: 0 = quiet, nothing is formatted or kept */
static vprintf_like_t s_prev_vprintf;

/* cn_ota notification mailbox (OTA task -> upload handler) */
static struct { uint8_t n; uint8_t b[CN_OTA_RESP_LEN]; } s_mb[WEB_MB_N];
static uint8_t s_mb_head, s_mb_tail;
static portMUX_TYPE s_mb_mux = portMUX_INITIALIZER_UNLOCKED;

static uint32_t now_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);
}

static void up_busy_set(bool b)                   /* s_lock held */
{
    s_up_busy = b;
}

#ifdef CN_WEB_PERMANENT
/* ------------------------------------------------------------------ permanent mode: the owner's WiFi passphrase (NVS "cn_web")
 * The only NVS use of the web glue. Empty / missing = open AP. Never logged, never sent back to a page. */
#define WEB_NVS_NS "cn_web"
#define WEB_NVS_PSK "psk"
static char s_psk[CN_WEB_PSK_MAX + 1u];           /* under s_lock (web task reads a copy) */
static volatile bool s_ap_restart;                /* the passphrase changed: the web task restarts the AP */
static uint32_t s_ap_restart_at;

static void psk_load(void)
{
    memset(s_psk, 0, sizeof s_psk);
    nvs_handle_t h;
    if (nvs_open(WEB_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return;                                   /* nothing stored yet: open AP */
    }
    size_t n = sizeof s_psk;
    if (nvs_get_str(h, WEB_NVS_PSK, s_psk, &n) != ESP_OK || !cn_web_psk_valid(s_psk, strlen(s_psk))) {
        memset(s_psk, 0, sizeof s_psk);           /* unreadable or invalid: open AP (the owner sets it again on the page) */
    }
    nvs_close(h);
}

static int psk_store(const char *psk, size_t len)
{
    nvs_handle_t h;
    if (len > CN_WEB_PSK_MAX || nvs_open(WEB_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return -1;
    }
    char v[CN_WEB_PSK_MAX + 1u];
    memcpy(v, psk, len);
    v[len] = '\0';
    esp_err_t e = len == 0u ? nvs_erase_key(h, WEB_NVS_PSK) : nvs_set_str(h, WEB_NVS_PSK, v);
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        e = ESP_OK;                               /* erasing a key that was never set */
    }
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    memset(v, 0, sizeof v);
    return e == ESP_OK ? 0 : -1;
}

/* owner switch (BLE Control 0x24): the stored setting lives in NVS "cn_web" key "woff" (u8, absent = on); the decisions are cn_web_owner_*. */
#define WEB_NVS_WOFF "woff"
static volatile bool s_owner_off;                 /* mirror of the stored setting (cn_webwin_t.owner_off) for Status flag 0x40 */
static volatile uint8_t s_owner_req = 0xFFu;      /* request from the owner task (0xFF none); applied by the web task */

static bool woff_load(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (nvs_open(WEB_NVS_NS, NVS_READONLY, &h) != ESP_OK) {
        return false;                             /* nothing stored yet: on */
    }
    if (nvs_get_u8(h, WEB_NVS_WOFF, &v) != ESP_OK) {
        v = 0;
    }
    nvs_close(h);
    return v != 0u;
}

static int woff_store(bool off)
{
    nvs_handle_t h;
    if (nvs_open(WEB_NVS_NS, NVS_READWRITE, &h) != ESP_OK) {
        return -1;
    }
    esp_err_t e = off ? nvs_set_u8(h, WEB_NVS_WOFF, 1u) : nvs_erase_key(h, WEB_NVS_WOFF);
    if (e == ESP_ERR_NVS_NOT_FOUND) {
        e = ESP_OK;                               /* erasing a key that was never set */
    }
    if (e == ESP_OK) {
        e = nvs_commit(h);
    }
    nvs_close(h);
    return e == ESP_OK ? 0 : -1;
}

void ota_web_set_owner_mode(uint8_t mode)
{
    s_owner_req = mode;                           /* the web task applies it under s_lock within 100 ms (a newer request replaces an older one) */
}

bool ota_web_busy(void)
{
    return s_up_busy;
}

bool ota_web_owner_off(void)
{
    return s_owner_off;
}

bool ota_web_ap_up(void)
{
    return s_ap_up;
}

static void (*s_release_hook)(void);

void ota_web_set_release_hook(void (*fn)(void))
{
    s_release_hook = fn;
}

/* cn_web on_release_bond (HTTP handler, s_lock held): permanent mode only; open or protected AP (policy 2026-12-09) */
static int on_release_bond(void *ctx)
{
    (void)ctx;
    if (s_release_hook == NULL) {
        return -1;
    }
    ESP_LOGW(TAG, "BLE bond release requested from the web page");
    s_release_hook();
    return 0;
}

/* cn_web on_psk (HTTP handler, s_lock held): store, then let the web task restart the AP once the answer has left */
static int on_psk(void *ctx, const char *psk, size_t len)
{
    (void)ctx;
    if (psk_store(psk, len) != 0) {
        return -1;
    }
    memset(s_psk, 0, sizeof s_psk);
    memcpy(s_psk, psk, len);
    s_web.win.ap_protected = len != 0u;
    cn_weblog_set_secret(&s_web.log, 2, s_psk);   /* never shown in any log line */
    s_ap_restart_at = now_ms() + 1500u;
    s_ap_restart = true;
    ESP_LOGW(TAG, "WiFi passphrase changed: the AP restarts %s", len != 0u ? "protected (WPA2)" : "OPEN (no password)");
    return 0;
}
#endif

/* the poll hook (set by main.c, which owns the core): hands the page's Start / Stop to the core mailbox and nothing else */
static void (*s_poll_hook)(uint8_t mode);                      /* CN_WEB_POLL_STOP / _DASH / _CHG */

void ota_web_set_poll_hook(void (*fn)(uint8_t mode))
{
    s_poll_hook = fn;
}

static void on_poll(void *ctx, uint8_t mode)
{
    (void)ctx;
    if (s_poll_hook != NULL) {
        s_poll_hook(mode);
    }
}

/* the job hook (set by main.c): the page's cell check / fault-code request. main.c only leaves a flag for the owner task (cn_webjob_request_*) and answers
 * 0 (queued) or CN_WEB_JOB_BUSY / _NO_POLLER / _OTA. Nothing else crosses here. */
static int (*s_job_hook)(uint8_t kind, uint8_t ecu);

void ota_web_set_job_hook(int (*fn)(uint8_t kind, uint8_t ecu))
{
    s_job_hook = fn;
}

static int on_job(void *ctx, uint8_t kind, uint8_t ecu)
{
    (void)ctx;
    return s_job_hook != NULL ? s_job_hook(kind, ecu) : CN_WEB_JOB_NO_POLLER;
}

/* 2026-12-10l: POST /api/job/cancel: the same hook, kind CN_WEB_JOB_CANCEL; main.c only leaves a flag for the owner task (always accepted) */
static void on_cancel(void *ctx)
{
    (void)ctx;
    if (s_job_hook != NULL) {
        (void)s_job_hook(CN_WEB_JOB_CANCEL, 0u);
    }
}

/* ------------------------------------------------------------------ log hook (tee: the UART output is unchanged) */

static int web_vprintf(const char *fmt, va_list ap)
{
    va_list c;
    va_copy(c, ap);
    int r = s_prev_vprintf != NULL ? s_prev_vprintf(fmt, ap) : vprintf(fmt, ap);
    if (s_cap != 0u && !xPortInIsrContext()) {
        char t[WEB_STAGE_TEXT];
        (void)vsnprintf(t, sizeof t, fmt, c);
        uint32_t ms = now_ms();
        portENTER_CRITICAL(&s_st_mux);
        uint8_t nx = (uint8_t)((s_st_head + 1u) % WEB_STAGE_N);
        if (nx != s_st_tail) {                    /* full: the line is dropped, never blocks */
            memcpy(s_stage[s_st_head].t, t, sizeof t);
            s_stage[s_st_head].ms = ms;
            s_st_head = nx;
        }
        portEXIT_CRITICAL(&s_st_mux);
    }
    va_end(c);
    return r;
}

/* s_lock held */
static void stage_drain(void)
{
    for (;;) {
        char t[WEB_STAGE_TEXT];
        uint32_t ms;
        portENTER_CRITICAL(&s_st_mux);
        bool have = s_st_tail != s_st_head;
        if (have) {
            memcpy(t, s_stage[s_st_tail].t, sizeof t);
            ms = s_stage[s_st_tail].ms;
            s_st_tail = (uint8_t)((s_st_tail + 1u) % WEB_STAGE_N);
        } else {
            ms = 0;
        }
        portEXIT_CRITICAL(&s_st_mux);
        if (!have) {
            return;
        }
        t[sizeof t - 1u] = '\0';
        (void)cn_weblog_add_esp(&s_web.log, ms, t);
    }
}

static void on_level(void *ctx, uint8_t lv)
{
    (void)ctx;
    s_cap = lv;                                   /* RAM only; nothing here reaches the bus */
    esp_log_level_t m = lv > (uint8_t)s_log_default ? (esp_log_level_t)lv : s_log_default;   /* only ever more verbose than boot */
    esp_log_level_set("*", m);
}

static void log_quiet(void)                       /* s_lock held: back to the quiet boot state */
{
    cn_weblog_init(&s_web.log);
    s_cap = 0;
    esp_log_level_set("*", s_log_default);
#ifdef CN_WEB_PERMANENT
    cn_weblog_set_secret(&s_web.log, 2, s_psk);   /* the owner passphrase is never shown in any log line */
#endif
}

/* ------------------------------------------------------------------ notification mailbox */

void ota_web_on_notify(const uint8_t *b, size_t n)
{
    if (!s_started || b == NULL || n == 0u || n > CN_OTA_RESP_LEN) {
        return;
    }
    if (b[0] != CN_OTA_N_RESP && b[0] != CN_OTA_N_ACK && b[0] != CN_OTA_N_NAK && b[0] != CN_OTA_N_EVENT) {
        return;
    }
    portENTER_CRITICAL(&s_mb_mux);
    uint8_t nx = (uint8_t)((s_mb_head + 1u) % WEB_MB_N);
    if (nx != s_mb_tail) {
        s_mb[s_mb_head].n = (uint8_t)n;
        memcpy(s_mb[s_mb_head].b, b, n);
        s_mb_head = nx;
    }
    portEXIT_CRITICAL(&s_mb_mux);
}

/* s_lock held */
static void mb_drain(uint32_t now)
{
    for (;;) {
        uint8_t b[CN_OTA_RESP_LEN];
        uint8_t n = 0;
        portENTER_CRITICAL(&s_mb_mux);
        if (s_mb_tail != s_mb_head) {
            n = s_mb[s_mb_tail].n;
            memcpy(b, s_mb[s_mb_tail].b, n);
            s_mb_tail = (uint8_t)((s_mb_tail + 1u) % WEB_MB_N);
        }
        portEXIT_CRITICAL(&s_mb_mux);
        if (n == 0u) {
            return;
        }
        cn_web_up_on_notify(&s_up, b, n, now);
    }
}

/* ------------------------------------------------------------------ BLE WIFI_ON (OTA task) */

void ota_web_on_wifi_on(const cn_ota_env_t *e, uint16_t mtu, uint32_t now, bool ota_window_open, ota_web_notify_fn notify)
{
    uint8_t resp[CN_OTA_RESP_LEN];
    uint8_t cred[CN_WEB_N_WIFI_LEN];
    uint16_t err;
    bool ok = false;
    if (!s_started) {
        err = CN_WEB_ERR_NOT_BUILT;
    } else if (s_web.win.permanent) {
        err = CN_WEB_ERR_PERMANENT;               /* permanent mode: no window, no credentials (cn_webwin_open says the same) */
    } else if (mtu < CN_WEB_WIFI_MIN_MTU) {
        err = CN_OTA_ERR_BAD_LENGTH;              /* the 29-byte credentials do not fit: raise the ATT MTU first */
    } else if (xSemaphoreTake(s_lock, pdMS_TO_TICKS(200)) != pdTRUE) {
        err = CN_OTA_ERR_BUSY;
    } else {
        uint8_t rnd[CN_WEB_RND_BYTES];
        esp_fill_random(rnd, sizeof rnd);         /* hardware RNG (WiFi / BT on: true random) */
        bool gate = ota_window_open || (s_diag && (int32_t)(s_diag_until - now) > 0);
        bool was_off = s_web.win.st == CN_WEB_OFF;
        err = cn_webwin_open(&s_web.win, now, gate, e, (uint32_t)heap_caps_get_free_size(MALLOC_CAP_INTERNAL), rnd);
        memset(rnd, 0, sizeof rnd);
        if (err == CN_OTA_OK) {
            ok = true;
            if (was_off) {
                log_quiet();                      /* every window starts with the quiet log and an empty ring */
                cn_weblog_set_secret(&s_web.log, 0, s_web.win.pw);       /* never shown in any log line */
                cn_weblog_set_secret(&s_web.log, 1, s_web.win.token);
                ESP_LOGW(TAG, "web window OPEN for %u s (bonded phone asked)", (unsigned)(CN_WEB_WINDOW_MS / 1000u));
            }
            cn_web_wifi_notify(&s_web.win, now, cred);
        }
        xSemaphoreGive(s_lock);
    }
    cn_web_wifi_resp(err, ok ? 1u : 0u, resp);
    if (notify != NULL) {
        notify(NULL, resp, sizeof resp);
        if (ok) {
            notify(NULL, cred, sizeof cred);
        }
    }
    memset(cred, 0, sizeof cred);
}

/* ------------------------------------------------------------------ SoftAP + HTTP server */

static esp_err_t h_any(httpd_req_t *r);
static esp_err_t h_upload(httpd_req_t *r, cn_web_req_t *rq);
#ifdef CN_WEB_PERMANENT
static esp_err_t h_raw_update(httpd_req_t *r, cn_web_req_t *rq);
#endif

static bool ap_start(const char *pw)
{
    if (esp_netif_init() != ESP_OK) {
        return false;
    }
    esp_err_t e = esp_event_loop_create_default();
    if (e != ESP_OK && e != ESP_ERR_INVALID_STATE) {
        return false;
    }
    s_netif = esp_netif_create_default_wifi_ap();            /* 192.168.4.1/24, DHCP server, no DNS hijack */
    if (s_netif == NULL) {
        return false;
    }
    wifi_init_config_t cfg = WIFI_INIT_CONFIG_DEFAULT();
    if (esp_wifi_init(&cfg) != ESP_OK) {
        esp_netif_destroy_default_wifi(s_netif);
        s_netif = NULL;
        return false;
    }
    wifi_config_t wc;
    memset(&wc, 0, sizeof wc);
    int sl = snprintf((char *)wc.ap.ssid, sizeof wc.ap.ssid, "CarNav-%02X%02X", (unsigned)s_mac[4], (unsigned)s_mac[5]);
    wc.ap.ssid_len = (uint8_t)(sl > 0 ? sl : 0);
    strncpy((char *)wc.ap.password, pw, sizeof wc.ap.password - 1u);
#ifdef CN_WEB_PERMANENT
    /* permanent mode (owner decision 2026-12-03): OPEN unless the owner set a WPA2 passphrase on the page (pw = s_psk copy) */
    wc.ap.authmode = pw[0] == '\0' ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;
#else
    wc.ap.authmode = WIFI_AUTH_WPA2_PSK;                      /* windowed mode: never open */
#endif
    wc.ap.channel = 1;
    wc.ap.max_connection = 1;                                 /* one station */
    wc.ap.ssid_hidden = 0;
    wc.ap.pairwise_cipher = WIFI_CIPHER_TYPE_CCMP;
    bool ok = esp_wifi_set_storage(WIFI_STORAGE_RAM) == ESP_OK && esp_wifi_set_mode(WIFI_MODE_AP) == ESP_OK &&
              esp_wifi_set_config(WIFI_IF_AP, &wc) == ESP_OK && esp_wifi_start() == ESP_OK;
    memset(&wc, 0, sizeof wc);
    if (!ok) {
        (void)esp_wifi_deinit();
        esp_netif_destroy_default_wifi(s_netif);
        s_netif = NULL;
        return false;
    }
    httpd_config_t hc = HTTPD_DEFAULT_CONFIG();
    hc.uri_match_fn = httpd_uri_match_wildcard;
    hc.max_uri_handlers = 3;
#ifdef CN_WEB_PERMANENT
    hc.max_open_sockets = 4;                                  /* the dashboard loads page, script, style and polls in parallel */
    hc.stack_size = 8192;                                     /* the raw update writes the flash from the handler */
#else
    hc.max_open_sockets = 2;
    hc.stack_size = 6144;
#endif
    hc.max_resp_headers = 10;
    hc.task_priority = 3;                                     /* below the OTA task (4) and the owner task (5) */
    hc.lru_purge_enable = true;
    hc.recv_wait_timeout = 10;
    hc.send_wait_timeout = 10;
    static const httpd_method_t methods[3] = { HTTP_GET, HTTP_POST, HTTP_PUT };
    if (httpd_start(&s_httpd, &hc) != ESP_OK) {
        s_httpd = NULL;
        (void)esp_wifi_stop();
        (void)esp_wifi_deinit();
        esp_netif_destroy_default_wifi(s_netif);
        s_netif = NULL;
        return false;
    }
    for (size_t i = 0; i < 3; i++) {
        httpd_uri_t u = { .uri = "/\x2a", .method = methods[i], .handler = h_any, .user_ctx = NULL };
        (void)httpd_register_uri_handler(s_httpd, &u);
    }
#ifdef CN_WEB_PERMANENT
    ESP_LOGW(TAG, "AP up: CarNav-%02X%02X, %s, 1 station, http://" CN_WEB_HOST_IP "/", (unsigned)s_mac[4], (unsigned)s_mac[5],
             pw[0] == '\0' ? "OPEN" : "WPA2");
#else
    ESP_LOGW(TAG, "AP up (WPA2, 1 station)");
#endif
    return true;
}

static void ap_stop(void)
{
    if (s_httpd != NULL) {
        (void)httpd_stop(s_httpd);
        s_httpd = NULL;
    }
    (void)esp_wifi_stop();
    (void)esp_wifi_deinit();
    if (s_netif != NULL) {
        esp_netif_destroy_default_wifi(s_netif);
        s_netif = NULL;
    }
    ESP_LOGW(TAG, "AP down");
}

static void web_task(void *arg)
{
    (void)arg;
    uint32_t retry_at = 0;
    uint32_t retry_gap = 2000u;                               /* 10u: back-off of a failed AP start: 2, 4, 8, 16, 30 s (was a fixed 30 s) */
    for (;;) {
        vTaskDelay(pdMS_TO_TICKS(WEB_TICK_MS));
        uint32_t now = now_ms();
        char pw[CN_WEB_PSK_MAX + 1u];
        bool want, hold;
        bool restart = false;
        bool cancel_poll = false;
        xSemaphoreTake(s_lock, portMAX_DELAY);
        stage_drain();
        mb_drain(now);
        cn_ota_env_t env;
        ota_glue_get_env(&env);
        bool gate = ota_glue_window_open() || (s_diag && (int32_t)(s_diag_until - now) > 0);
#ifdef CN_WEB_PERMANENT
        uint8_t oreq = s_owner_req;
        if (oreq != 0xFFu) {                                  /* BLE Control 0x24 (owner task left the request): apply, store, cancel a page batch */
            s_owner_req = 0xFFu;
            cn_web_owner_result_t orr = cn_web_owner_apply(&s_web.win, now, oreq, s_up_busy || ota_glue_busy());
            if (orr.res == CN_WEB_OWN_APPLIED) {
                if (orr.store && woff_store(orr.stored_off) != 0) {
                    ESP_LOGE(TAG, "owner switch: could not store the setting (NVS): it holds until the next restart");
                }
                s_owner_off = s_web.win.owner_off;
                cancel_poll = orr.cancel_poll;
                ESP_LOGW(TAG, "owner switch (app): mode %u, web %s", (unsigned)oreq, cn_webwin_owner_name(&s_web.win));
            } else {
                ESP_LOGW(TAG, "owner switch (app): mode %u refused (%s)", (unsigned)oreq, orr.res == CN_WEB_OWN_BUSY ? "an update runs" : "bad mode");
            }
        }
#endif
        cn_webwin_tick(&s_web.win, now, gate, &env);          /* permanent mode: the park rules (gate ignored) */
        want = cn_webwin_ap_wanted(&s_web.win);
        hold = want || cn_webwin_sleep_hold(&s_web.win);       /* 10v: under the lock; the quiet deep sleep also waits while the page close holds the AP off and the car is radio-awake */
        memset(pw, 0, sizeof pw);
#ifdef CN_WEB_PERMANENT
        memcpy(pw, s_psk, sizeof pw);
        if (s_ap_restart && (int32_t)(now - s_ap_restart_at) >= 0) {
            s_ap_restart = false;
            restart = s_ap_up;                                /* the passphrase changed: the AP comes back with it */
        }
#else
        memcpy(pw, s_web.win.pw, sizeof s_web.win.pw);
#endif
        if (!want && s_was_wanted) {
            ESP_LOGW(TAG, "AP close: reason %s, 12 V %u mV (%s), lock gate %s", cn_web_close_name(s_web.win.reason), (unsigned)env.v12_mv, env.v12_valid ? "valid" : "no reading",
                     env.lock_gate ? "closed" : "open");      /* 10r (F5): why the AP went down, and what the 12 V was */
            log_quiet();                                      /* window over / AP down: the log switches are quiet again */
        }
        s_was_wanted = want;
        xSemaphoreGive(s_lock);
#ifdef CN_WEB_PERMANENT
        ota_glue_set_web_hold(hold);                          /* AP wanted (or the page-close hold, 10v): the quiet / requested deep sleep waits (never the UV sleep) */
        if (cancel_poll) {
            on_poll(NULL, CN_WEB_POLL_STOP);                           /* switched off: a batch started from the page is cancelled, the gate loses the web_poll permit */
        }
#else
        (void)cancel_poll;
        (void)hold;
#endif
        if (restart) {
            ap_stop();
            s_ap_up = false;
        }
        if (want && !s_ap_up) {                               /* brought up / down outside the lock: httpd_stop waits for handlers */
#ifdef CN_WEB_PERMANENT
            if ((int32_t)(now - retry_at) >= 0) {
                s_ap_up = ap_start(pw);
                uint32_t start_took = now_ms() - now;         /* 10w diagnostics: web.ap_start_ms (Wi-Fi + HTTP server start) */
                if (!s_ap_up) {
                    retry_at = now + retry_gap;               /* the permanent AP never gives up: back-off 2 .. 30 s */
                    ESP_LOGE(TAG, "AP could not be started: retry in %u s", (unsigned)(retry_gap / 1000u));
                    retry_gap = retry_gap >= 16000u ? 30000u : retry_gap * 2u;
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    if (s_web.win.start_fail_n < 0xFFFFu) {
                        s_web.win.start_fail_n++;
                    }
                    xSemaphoreGive(s_lock);
                } else {
                    retry_gap = 2000u;
                    xSemaphoreTake(s_lock, portMAX_DELAY);
                    s_web.win.ap_start_ms = start_took;
                    xSemaphoreGive(s_lock);
                }
            }
#else
            (void)retry_at;
            s_ap_up = ap_start(pw);
            if (!s_ap_up) {
                ESP_LOGE(TAG, "AP could not be started: window closed");
                xSemaphoreTake(s_lock, portMAX_DELAY);
                cn_webwin_close(&s_web.win, now_ms(), CN_WEB_CLOSE_LOCKOUT);
                xSemaphoreGive(s_lock);
            }
#endif
        } else if (!want && s_ap_up) {
            ap_stop();
            s_ap_up = false;
        }
        memset(pw, 0, sizeof pw);
    }
}

/* ------------------------------------------------------------------ HTTP handlers */

static const char *status_text(int s)
{
    switch (s) {
    case 200: return "200 OK";
    case 400: return "400 Bad Request";
    case 401: return "401 Unauthorized";
    case 403: return "403 Forbidden";
    case 404: return "404 Not Found";
    case 405: return "405 Method Not Allowed";
    case 408: return "408 Request Timeout";
    case 409: return "409 Conflict";
    case 411: return "411 Length Required";
    case 413: return "413 Payload Too Large";
    case 415: return "415 Unsupported Media Type";
    case 422: return "422 Unprocessable Entity";
    case 423: return "423 Locked";
    case 429: return "429 Too Many Requests";
    case 503: return "503 Service Unavailable";
    default: return "500 Internal Server Error";
    }
}

static void common_headers(httpd_req_t *r)
{
    (void)httpd_resp_set_hdr(r, "Content-Security-Policy", CN_WEB_CSP);
    (void)httpd_resp_set_hdr(r, "X-Content-Type-Options", "nosniff");
    (void)httpd_resp_set_hdr(r, "Cache-Control", "no-store");
    (void)httpd_resp_set_hdr(r, "Referrer-Policy", "no-referrer");
    (void)httpd_resp_set_hdr(r, "Connection", "close");       /* no keep-alive reuse */
}

static esp_err_t send_json(httpd_req_t *r, int status, const char *body, size_t len)
{
    common_headers(r);
    (void)httpd_resp_set_status(r, status_text(status));
    (void)httpd_resp_set_type(r, "application/json; charset=utf-8");
    return httpd_resp_send(r, body, (ssize_t)len);
}

/* a request header into buf: NULL = absent, "?" = present but too long (it then fails every comparison) */
static const char *hdr(httpd_req_t *r, const char *name, char *buf, size_t n)
{
    esp_err_t e = httpd_req_get_hdr_value_str(r, name, buf, n);
    if (e == ESP_OK) {
        return buf;
    }
    if (e == ESP_ERR_HTTPD_RESULT_TRUNC) {
        strcpy(buf, "?");
        return buf;
    }
    return NULL;
}

static esp_err_t h_any(httpd_req_t *r)
{
    char path[64], query[128], host[40], origin[64], referer[128], token[48], ctype[64];
    cn_web_req_t rq;
    memset(&rq, 0, sizeof rq);
    rq.method = r->method == HTTP_GET ? "GET" : r->method == HTTP_POST ? "POST" : r->method == HTTP_PUT ? "PUT" : "";
    const char *q = strchr(r->uri, '?');
    size_t pl = q != NULL ? (size_t)(q - r->uri) : strlen(r->uri);
    if (pl >= sizeof path || (q != NULL && strlen(q + 1) >= sizeof query)) {
        return send_json(r, 400, "{\"error\":\"uri too long\"}", 24);
    }
    memcpy(path, r->uri, pl);
    path[pl] = '\0';
    if (q != NULL) {
        strcpy(query, q + 1);
        rq.query = query;
    }
    rq.path = path;
    rq.host = hdr(r, "Host", host, sizeof host);
    rq.origin = hdr(r, "Origin", origin, sizeof origin);
    rq.referer = hdr(r, "Referer", referer, sizeof referer);
    rq.token = hdr(r, "X-CN-Token", token, sizeof token);
    rq.ctype = hdr(r, "Content-Type", ctype, sizeof ctype);
    rq.has_clen = r->content_len > 0u;
    rq.clen = (uint32_t)(r->content_len > 0xFFFFFFFFu ? 0xFFFFFFFFu : r->content_len);
    if (cn_web_is_upload(&rq)) {
        return h_upload(r, &rq);
    }
#ifdef CN_WEB_PERMANENT
    if (cn_web_is_raw_update(&rq)) {
        return h_raw_update(r, &rq);
    }
    char pbody[CN_WEB_PSK_MAX + 1u];                          /* POST /api/wifi/psk: the passphrase is the body (0 .. 63 bytes) */
    memset(pbody, 0, sizeof pbody);
    if (r->method == HTTP_POST && (strcmp(path, "/api/wifi/psk") == 0 || strcmp(path, "/api/bond/release") == 0)) {
        size_t want = r->content_len;
        if (want > CN_WEB_PSK_MAX) {
            rq.body = pbody;
            rq.body_len = CN_WEB_PSK_MAX + 1u;                /* too long: cn_web refuses it by its length (nothing read) */
        } else {
            size_t got = 0;
            while (got < want) {
                int n = httpd_req_recv(r, &pbody[got], want - got);
                if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                    continue;
                }
                if (n <= 0) {
                    return send_json(r, 400, "{\"error\":\"body\"}", 16);
                }
                got += (size_t)n;
            }
            rq.body = pbody;
            rq.body_len = got;
        }
    }
#endif
    char *buf = malloc(CN_WEB_RESP_MAX);
    if (buf == NULL) {
        return send_json(r, 503, "{\"error\":\"no memory\"}", 21);
    }
    cn_web_resp_t rs;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    stage_drain();
    ota_glue_get_env(&s_web.env);                            /* 2026-12-10h: the new endpoints need the car awake (cn_web_car_awake): the environment as of this request */
    s_web.have_env = true;
    cn_web_handle(&s_web, &rq, buf, CN_WEB_RESP_MAX, now_ms(), &rs);
    xSemaphoreGive(s_lock);
    common_headers(r);
    (void)httpd_resp_set_status(r, status_text(rs.status));
    (void)httpd_resp_set_type(r, rs.ctype != NULL ? rs.ctype : "text/plain");
    char cd[72];
    if (rs.attachment) {
        (void)snprintf(cd, sizeof cd, "attachment; filename=\"%s\"", rs.fname != NULL ? rs.fname : "carnav-log.txt");
        (void)httpd_resp_set_hdr(r, "Content-Disposition", cd);
    }
    if (rs.x_next[0] != '\0') {
        (void)httpd_resp_set_hdr(r, "X-CN-Next", rs.x_next);
    }
    esp_err_t e = httpd_resp_send(r, rs.body, (ssize_t)rs.len);
    free(buf);
#ifdef CN_WEB_PERMANENT
    memset(pbody, 0, sizeof pbody);
#endif
    return e;
}

static int up_ctl(void *ctx, const uint8_t *b, size_t n)
{
    (void)ctx;
    return ota_glue_web_ctl(b, n);
}

static int up_data(void *ctx, const uint8_t *b, size_t n)
{
    (void)ctx;
    return ota_glue_web_data(b, n);
}

/* PUT /api/ota/upload: header | signature | image. The whole decision chain is cn_web_upload_check (Host / Origin / token /
 * limits) and then cn_ota via the OTA task. This handler only moves bytes. */
static esp_err_t h_upload(httpd_req_t *r, cn_web_req_t *rq)
{
    xSemaphoreTake(s_lock, portMAX_DELAY);
    int st = cn_web_upload_check(&s_web, rq, now_ms());
    if (st == 0 && s_up_busy) {
        st = 409;
    }
    if (st == 0) {
        cn_web_up_io_t io = { NULL, up_ctl, up_data };
        uint16_t e = cn_web_up_start(&s_up, &io, true, rq->clen, now_ms());
        if (e != 0u) {
            st = cn_web_err_http(e);
        } else {
            up_busy_set(true);
        }
    }
    xSemaphoreGive(s_lock);
    if (st != 0) {
        char j[64];
        int n = snprintf(j, sizeof j, "{\"error\":\"refused\",\"status\":%d}", st);
        return send_json(r, st, j, n > 0 ? (size_t)n : 0u);
    }
    uint8_t *buf = malloc(WEB_UP_BUF);
    if (buf == NULL) {
        xSemaphoreTake(s_lock, portMAX_DELAY);
        cn_web_up_abort(&s_up, CN_UP_E_IO);
        up_busy_set(false);
        xSemaphoreGive(s_lock);
        return send_json(r, 503, "{\"error\":\"no memory\"}", 21);
    }
    size_t remaining = r->content_len;
    cn_up_state_t us = CN_UP_HDR;
    bool lost = false;
    while (remaining > 0u && !lost) {
        int n = httpd_req_recv(r, (char *)buf, remaining < WEB_UP_BUF ? remaining : WEB_UP_BUF);
        if (n == HTTPD_SOCK_ERR_TIMEOUT) {
            xSemaphoreTake(s_lock, portMAX_DELAY);
            cn_web_up_tick(&s_up, now_ms());                  /* 60 s idle / 10 min total end it */
            us = s_up.st;
            xSemaphoreGive(s_lock);
            if (us == CN_UP_FAIL) {
                break;
            }
            continue;
        }
        if (n <= 0) {
            lost = true;                                      /* connection closed / error */
            break;
        }
        size_t off = 0;
        while (off < (size_t)n) {
            size_t used = 0;
            xSemaphoreTake(s_lock, portMAX_DELAY);
            uint32_t now = now_ms();
            mb_drain(now);
            if (s_web.win.st != CN_WEB_ON) {
                cn_web_up_abort(&s_up, CN_OTA_ERR_ABORTED);   /* window closed (bus active, car awake, V12, expiry ...) */
            }
            us = cn_web_up_feed(&s_up, &buf[off], (size_t)n - off, &used, now);
            if (used == 0u) {
                cn_web_up_tick(&s_up, now);
                us = s_up.st;
            }
            xSemaphoreGive(s_lock);
            off += used;
            if (us == CN_UP_FAIL || us == CN_UP_DONE) {
                break;
            }
            if (used == 0u) {
                vTaskDelay(pdMS_TO_TICKS(5));                 /* waiting for the OTA task: window / queue / BEGIN answer */
            }
        }
        remaining -= (size_t)n;
        if (us == CN_UP_FAIL || us == CN_UP_DONE) {
            break;
        }
    }
    free(buf);
    for (;;) {                                                /* the last chunks, then FINISH and its answer */
        xSemaphoreTake(s_lock, portMAX_DELAY);
        uint32_t now = now_ms();
        mb_drain(now);
        if (lost) {
            cn_web_up_abort(&s_up, CN_OTA_ERR_ABORTED);
        }
        if (s_web.win.st != CN_WEB_ON) {
            cn_web_up_abort(&s_up, CN_OTA_ERR_ABORTED);
        }
        size_t used = 0;
        us = cn_web_up_feed(&s_up, NULL, 0, &used, now);
        cn_web_up_tick(&s_up, now);
        us = s_up.st;
        xSemaphoreGive(s_lock);
        if (us == CN_UP_FAIL || us == CN_UP_DONE || us == CN_UP_IDLE) {
            break;
        }
        vTaskDelay(pdMS_TO_TICKS(10));
    }
    char j[160];
    xSemaphoreTake(s_lock, portMAX_DELAY);
    size_t jn = cn_web_up_json(&s_up, j, sizeof j);
    int hs = cn_web_up_http(&s_up);
    if (s_up.ever_began && !s_web.win.permanent) {
        cn_webwin_close(&s_web.win, now_ms(), CN_WEB_CLOSE_SESSION_END);   /* the update session ended: the AP follows after the grace period */
    }
    up_busy_set(false);
    xSemaphoreGive(s_lock);
    return send_json(r, hs, j, jn);
}

#ifdef CN_WEB_PERMANENT
/* POST /update (permanent mode, owner decision 2026-12-03): the body is a raw application image (build/carnav_adapter.bin; the page
 * cuts a .cnota package down to its image). The decisions are cn_web's: cn_web_raw_update_check (Host / Origin, AP on, size, type,
 * car parked) before a byte is read, the session interlock on every block (car wakes, bus active, V12 >= 13 V or < 12.0 V: abort),
 * the commit interlock before the boot switch and again before the restart. Flash only through ota_glue_web_raw_* (never the
 * running slot, esp_ota_end validates the image, the new image starts PENDING_VERIFY and rolls back unless its self-test passes). */
static esp_err_t raw_answer(httpd_req_t *r, int st, const char *err, uint16_t code)
{
    char j[200];
    int n = snprintf(j, sizeof j, "{\"ok\":false,\"error\":\"%s\",\"code\":%u}", err, (unsigned)code);
    ESP_LOGW(TAG, "raw update refused (%d): %s", st, err);
    return send_json(r, st, j, n > 0 && (size_t)n < sizeof j ? (size_t)n : 0u);
}

static esp_err_t h_raw_update(httpd_req_t *r, cn_web_req_t *rq)
{
    cn_ota_env_t env;
    uint16_t why = 0;
    xSemaphoreTake(s_lock, portMAX_DELAY);
    ota_glue_get_env(&env);
    int st = cn_web_raw_update_check(&s_web, rq, &env, now_ms(), &why);
    if (st == 0 && s_up_busy) {
        st = 409;
    }
    if (st == 0) {
        up_busy_set(true);
    }
    xSemaphoreGive(s_lock);
    if (st != 0) {
        return raw_answer(r, st, st == 409 && why != 0u ? cn_web_err_name(why) : st == 409 ? "another upload runs" : "refused", why);
    }
    const char *err = NULL;
    uint16_t code = 0;
    int estat = 500;
    bool begun = false;
    size_t got = 0;
    uint8_t *buf = malloc(WEB_UP_BUF);
    if (buf == NULL) {
        err = "no memory";
        estat = 503;
    } else if (ota_glue_web_raw_begin(rq->clen) != 0) {
        err = "cannot start the flash write (an update session exists, or no inactive slot)";
        estat = 409;
    } else {
        begun = true;
        size_t remaining = r->content_len;
        unsigned idle = 0;
        while (remaining > 0u) {
            int n = httpd_req_recv(r, (char *)buf, remaining < WEB_UP_BUF ? remaining : WEB_UP_BUF);
            if (n == HTTPD_SOCK_ERR_TIMEOUT) {
                if (++idle > 6u) {                            /* about 60 s without a byte */
                    err = "timeout";
                    estat = 408;
                    break;
                }
                continue;
            }
            if (n <= 0) {
                err = "connection lost";
                estat = 400;
                break;
            }
            idle = 0;
            if (got == 0u && buf[0] != CN_WEB_RAW_IMG_MAGIC) {
                err = "not an ESP32 application image (first byte is not 0xE9)";
                estat = 422;
                break;
            }
            ota_glue_get_env(&env);
            uint16_t il = cn_web_raw_interlock(&env, false);
            if (il == CN_OTA_OK && s_web.win.st != CN_WEB_ON) {
                il = CN_OTA_ERR_ABORTED;                      /* the AP is going down (12 V low, closed from the page) */
            }
            if (il != CN_OTA_OK) {
                err = cn_web_err_name(il);
                code = il;
                estat = 409;
                break;
            }
            if (ota_glue_web_raw_write(buf, (size_t)n) != 0) {
                err = "flash write failed";
                break;
            }
            remaining -= (size_t)n;
            got += (size_t)n;
        }
    }
    free(buf);
    if (begun) {
        if (err == NULL) {
            ota_glue_get_env(&env);
            uint16_t il = cn_web_raw_interlock(&env, true);   /* the boot switch only on a parked car */
            if (il != CN_OTA_OK) {
                err = cn_web_err_name(il);
                code = il;
                estat = 409;
            }
        }
        if (err != NULL) {
            ota_glue_web_raw_abort();
        } else if (ota_glue_web_raw_finish() != 0) {
            err = "image check failed (esp_ota_end) or the boot partition could not be set";
            estat = 422;
        }
    }
    xSemaphoreTake(s_lock, portMAX_DELAY);
    up_busy_set(false);
    xSemaphoreGive(s_lock);
    if (err != NULL) {
        return raw_answer(r, estat, err, code);
    }
    /* written and activated: restart now if the car is still parked; otherwise the adapter resets into it at its next sleep
     * (ota_glue_reset_instead_of_sleep: an activated image is never skipped by a deep-sleep wake) */
    ota_glue_get_env(&env);
    uint16_t il = cn_web_raw_interlock(&env, true);
    char j[200];
    int jn = snprintf(j, sizeof j, "{\"ok\":true,\"bytes\":%u,\"restart\":%s,\"why\":\"%s\"}", (unsigned)got,
                      il == CN_OTA_OK ? "true" : "false", il == CN_OTA_OK ? "" : cn_web_err_name(il));
    esp_err_t e = send_json(r, 200, j, jn > 0 && (size_t)jn < sizeof j ? (size_t)jn : 0u);
    if (il == CN_OTA_OK) {
        vTaskDelay(pdMS_TO_TICKS(1500));                      /* let the answer leave before the AP goes away */
        ota_glue_get_env(&env);
        if (cn_web_raw_interlock(&env, true) == CN_OTA_OK) {
            ota_glue_web_raw_reboot();
        } else {
            ESP_LOGW(TAG, "raw update: the car woke up: restart deferred to the next sleep");
        }
    } else {
        ESP_LOGW(TAG, "raw update: restart deferred (%s): the new image starts at the next sleep", cn_web_err_name(il));
    }
    return e;
}
#endif

/* ------------------------------------------------------------------ public */

static int web_ota_ctl(void *ctx, uint8_t op)
{
    (void)ctx;
    return ota_glue_web_ctl(&op, 1);                          /* REBOOT only: cn_ota re-checks state, window and interlocks */
}

void ota_web_post(const cn_web_in_t *in)
{
    if (!s_started || in == NULL) {
        return;
    }
    if (xSemaphoreTake(s_lock, 0) != pdTRUE) {                /* never make the owner task wait */
        return;
    }
    s_web.in = *in;
    s_web.have_in = true;
    xSemaphoreGive(s_lock);
}

esp_err_t ota_web_start(const cn_web_dlog_src_t *dlog, bool gesture, const uint8_t bt_mac[6], bool boot_awake, bool repair_gesture)
{
    static cn_web_dlog_src_t s_dl;
    s_lock = xSemaphoreCreateMutex();
    if (s_lock == NULL) {
        return ESP_ERR_NO_MEM;
    }
    cn_web_init(&s_web);
    if (dlog != NULL) {
        s_dl = *dlog;
        s_web.dlog = &s_dl;
    }
    s_web.on_level = on_level;
    s_web.on_poll = on_poll;
    s_web.on_job = on_job;
    s_web.on_cancel = on_cancel;
    s_web.ota_ctl = web_ota_ctl;
#if defined(CONFIG_LOG_MAXIMUM_LEVEL) && CONFIG_LOG_MAXIMUM_LEVEL >= 4
    s_web.log_max = CN_WL_DEBUG;
#else
    s_web.log_max = CN_WL_INFO;                               /* sdkconfig.defaults: LOG_MAXIMUM_LEVEL_INFO: debug lines are compiled out */
#endif
    memcpy(s_mac, bt_mac, 6);
    s_log_default = esp_log_level_get("*");
    s_diag = gesture;
    s_diag_until = now_ms() + CN_WEB_DIAG_GATE_MS;
#ifdef CN_WEB_PERMANENT
    /* permanent mode: AP from the boot (not after a timer wake), on while the car is awake and CONFIG_CARNAV_WEB_PARK_HOLD_MIN after
     * it went to sleep; open unless the owner stored a WPA2 passphrase */
    psk_load();
    cn_web_owner_boot_t ob = cn_web_owner_boot(woff_load(), gesture, repair_gesture);   /* stored switch; 2 power cycles = on once; 3 = erased, web on */
    if (ob.erase_stored && woff_store(false) != 0) {
        ESP_LOGE(TAG, "owner switch: the stored setting could not be erased (3 power cycles)");
    }
    s_owner_off = ob.owner_off;
    cn_webwin_owner_init(&s_web.win, ob.owner_off, ob.once);
    cn_webwin_set_permanent(&s_web.win, now_ms(), (uint32_t)CONFIG_CARNAV_WEB_PARK_HOLD_MIN * 60000u, boot_awake);
    s_web.win.ap_protected = s_psk[0] != '\0';
    (void)snprintf(s_web.win.ssid, sizeof s_web.win.ssid, "CarNav-%02X%02X", (unsigned)bt_mac[4], (unsigned)bt_mac[5]);
    s_web.on_psk = on_psk;
    s_web.on_release_bond = on_release_bond;
    cn_weblog_set_secret(&s_web.log, 2, s_psk);
    ESP_LOGW(TAG, "permanent web UI: %s, %s, park hold %u min, %s, owner switch %s", s_web.win.ssid, s_psk[0] != '\0' ? "WPA2" : "OPEN",
             (unsigned)CONFIG_CARNAV_WEB_PARK_HOLD_MIN, boot_awake ? "AP up from the boot" : "timer wake: AP when the car wakes",
             cn_webwin_owner_name(&s_web.win));
#else
    (void)boot_awake;
    (void)repair_gesture;
#endif
    s_prev_vprintf = esp_log_set_vprintf(web_vprintf);
    s_started = true;
    if (xTaskCreate(web_task, "cn_web", 6144, NULL, 3, NULL) != pdPASS) {
        s_started = false;
        return ESP_ERR_NO_MEM;
    }
    return ESP_OK;
}
