/* SPDX-License-Identifier: Apache-2.0
 * ESP32-S3 hardware layer for the CarNav safety core. See hal_esp32s3.h.
 *
 * TX path: hal_can_tx() below is the ONLY function in the firmware that may hold the TWAI transmit call, and it is
 * reachable only through cn_hal_t.can_tx, which only the safety core's TX gate calls (INV-4). The BLE components have no
 * include path to this file.
 *
 * WP3 (2026-12-02, owner decision): the real transmit call is BUILT IN (see the marker in hal_can_tx below). This build has exactly ONE
 * live call of the TWAI transmit API (scripts/check_hal_tx.sh enforces it), allows NORMAL controller mode once the core's
 * read-only TX gate (cn_uds_gate.c) is open, and the gate is still the only caller of hal_can_tx (INV-4). The whitelist stays
 * read-only: CONFIG_CARNAV_GATE_22_ONLY (default y) refuses every UDS service but 0x22 ReadDataByIdentifier; the hard-deny
 * list in cn_uds_gate.c refuses the rest regardless. Disable steps: PIN_VERIFICATION.md, section "TX is commented out". */
#include "hal_esp32s3.h"

#include <stdio.h>
#include <string.h>

#include "board_config.h"
#include "cn_dlog.h"
#include "cn_fw_version.h"
#include "cn_hal_pure.h"
#include "cn_vrise.h"
#include "cn_wake_backoff.h"
#include "driver/gpio.h"
#include "esp_adc/adc_cali.h"
#include "esp_adc/adc_cali_scheme.h"
#include "esp_adc/adc_oneshot.h"
#include "esp_log.h"
#include "esp_private/esp_clk.h"
#include "esp_rom_sys.h"
#include "esp_sleep.h"
#include "esp_system.h"
#include "esp_timer.h"
#include "esp_twai.h"
#include "esp_twai_onchip.h"
#include "hal/twai_ll.h"                 /* LOW-4: status register (data overrun / miss bits) */
#include "freertos/FreeRTOS.h"
#include "freertos/task.h"
#include "nvs.h"
#include "nvs_flash.h"

#if defined(CONFIG_CARNAV_WAKE_TRANSCEIVER_RXD) && (BOARD_WAKE_GPIO < 0)
#error "CONFIG_CARNAV_WAKE_TRANSCEIVER_RXD needs BOARD_WAKE_GPIO in board_config.h (TBM - waiting for schematic)"
#endif

static const char *TAG = "cn_hal";

/* WP3: 1, together with the live call in hal_can_tx below being uncommented. 0 ONLY together with commenting that call back
 * out (see PIN_VERIFICATION.md "TX is commented out"); scripts/check_hal_tx.sh checks that both stay in agreement. */
#define HAL_REAL_TX_BUILT 1

/* ------------------------------------------------------------------ OTA fw-info record (OTA_PROTOCOL.md 2.4)
 * Exactly one per image. Its TX_BUILT bit IS HAL_REAL_TX_BUILT: an image built with the transmit re-enabled marks itself,
 * tools/ota_sign.py refuses to sign it and the OTA core refuses it at FINISH (it must be flashed by USB cable). */
#if defined(CONFIG_CARNAV_BOARD_WICAN_S3_V300)
#define HAL_FWI_BOARD 1u
#elif defined(CONFIG_CARNAV_BOARD_WICAN_PRO_S3)
#define HAL_FWI_BOARD 2u
#else
#define HAL_FWI_BOARD 3u
#endif
#ifdef CONFIG_CARNAV_MOCK_CAN
#define HAL_FWI_MOCK 2u
#else
#define HAL_FWI_MOCK 0u
#endif
#define HAL_FWI_FLAGS ((unsigned)(HAL_REAL_TX_BUILT ? 1u : 0u) | HAL_FWI_MOCK)
#define HAL_LE32(v) (uint8_t)((v) & 0xFFu), (uint8_t)(((v) >> 8) & 0xFFu), (uint8_t)(((v) >> 16) & 0xFFu), \
                    (uint8_t)(((v) >> 24) & 0xFFu)
typedef struct {
    uint8_t head[32];                       /* magic (16), board, version, flags, reserved (u32 LE each) */
    char vstr[32];                          /* NUL padded */
} hal_fw_info_t;
_Static_assert(sizeof(hal_fw_info_t) == 64, "fw-info record must be 64 bytes");
static const hal_fw_info_t s_fw_info __attribute__((used, aligned(4))) = {
    { 0x43, 0x4E, 0x46, 0x57, 0x49, 0x4E, 0x46, 0x4F, 0xA5, 0x5A, 0xC3, 0x3C, 0x96, 0x69, 0x0F, 0xF0,
      HAL_LE32(HAL_FWI_BOARD), HAL_LE32(CN_FW_VERSION_NUM), HAL_LE32(HAL_FWI_FLAGS), HAL_LE32(0u) },
    CN_FW_VERSION_STR,
};

/* ------------------------------------------------------------------ transceiver silent pin
 * BOARD_CAN_STBY_GPIO < 0 means the board has NO standby pin that the firmware may drive (WICAN_S3_V300): every
 * function below then does nothing to any pin and no other GPIO is ever used as a stand-in (MED-5). */

static void standby_set(bool standby)
{
#if BOARD_CAN_STBY_GPIO >= 0 && !defined(CONFIG_CARNAV_MOCK_CAN)   /* LOW-1: a mock build never drives any CAN-side pin */
    int lvl = standby ? BOARD_CAN_STBY_LEVEL : !BOARD_CAN_STBY_LEVEL;
    gpio_set_level(BOARD_CAN_STBY_GPIO, lvl);          /* level first, then output, THEN release the hold: no glitch */
    gpio_set_direction(BOARD_CAN_STBY_GPIO, GPIO_MODE_OUTPUT);
    gpio_hold_dis(BOARD_CAN_STBY_GPIO);
#else
    (void)standby;
#endif
}

/* TXD idles recessive (HIGH) whenever the controller does not own the pin. The hold set before deep sleep persists
 * across a timer wake until it is released here. */
static void txd_idle_high(void)
{
    gpio_set_level(BOARD_CAN_TX_GPIO, 1);              /* level first, then output (this also detaches the TWAI signal */
    gpio_set_direction(BOARD_CAN_TX_GPIO, GPIO_MODE_OUTPUT);   /* from the pad), THEN release the hold: TXD never floats */
    gpio_hold_dis(BOARD_CAN_TX_GPIO);
}

void hal_early_silent(void)
{
#ifndef CONFIG_CARNAV_MOCK_CAN
    /* real mode only: the pin map of a mock build is not trusted (unverified), so nothing is driven there */
#if BOARD_CAN_STBY_GPIO >= 0
    gpio_set_level(BOARD_CAN_STBY_GPIO, BOARD_CAN_STBY_LEVEL);
    gpio_set_direction(BOARD_CAN_STBY_GPIO, GPIO_MODE_OUTPUT);
    gpio_hold_dis(BOARD_CAN_STBY_GPIO);
#endif
    txd_idle_high();
#endif
}

/* ------------------------------------------------------------------ clock */

uint32_t hal_clock_ms(void)
{
    return (uint32_t)(esp_timer_get_time() / 1000);       /* wraps after 49 days; users take differences */
}

static uint32_t h_clock(void *ctx)
{
    (void)ctx;
    return hal_clock_ms();
}

/* ------------------------------------------------------------------ persistent state */

#define RTC_MAGIC 0xC4A7B102u
typedef struct {
    uint32_t magic;
    uint32_t wdt_s[CN_WDT_RESETS_FAULT];       /* RTC time (s) of the last watchdog / brownout resets */
    uint8_t wdt_n;
    uint32_t fault_s[CN_FAULTS_24H_LATCH];     /* RTC time (s) of the last faults */
    uint8_t fault_n;
    uint8_t uv;                                /* copy of the NVS undervoltage latch, read by the wake fast path (no NVS there) */
    uint8_t cal_warned;                        /* LOW-8: the uncalibrated-ADC warning was logged since the last power-on */
    uint32_t sleep_why;                        /* 2026-12-10i: why the last deep sleep was entered (hal_note_sleep_why), cleared by hal_take_sleep_why */
    uint8_t vlow;                              /* 2026-12-09f (B1'): V12 was seen below CN_REPL_V_LOW_MV since the last replace window (the latch of the physical-wake rule, cn_vrise.h) */
    cn_wbo_t wbo;                              /* MED-C: poll back-off state (cn_wake_backoff.h) */
    uint32_t check;
} rtc_state_t;
/* Deliberately holds NO gate / mode / qualify data: after any reset the gate is closed (INV-14). */
static RTC_NOINIT_ATTR rtc_state_t s_rtc;

static uint32_t rtc_check(const rtc_state_t *r)
{
    const uint8_t *p = (const uint8_t *)r;
    uint32_t h = 2166136261u;
    for (size_t i = 0; i < offsetof(rtc_state_t, check); i++) {
        h = (h ^ p[i]) * 16777619u;
    }
    return h;
}

static void rtc_seal(void)
{
    s_rtc.check = rtc_check(&s_rtc);
}

static bool rtc_valid(void)
{
    return s_rtc.magic == RTC_MAGIC && s_rtc.check == rtc_check(&s_rtc) && s_rtc.wdt_n <= CN_WDT_RESETS_FAULT &&
           s_rtc.fault_n <= CN_FAULTS_24H_LATCH;
}

static uint32_t rtc_now_s(void)
{
    return (uint32_t)(esp_clk_rtc_time() / 1000000u);
}

static void rtc_push(uint32_t *ring, uint8_t *n, size_t cap, uint32_t v)
{
    if (*n < cap) {
        ring[(*n)++] = v;
    } else {
        memmove(ring, ring + 1, (cap - 1u) * sizeof ring[0]);
        ring[cap - 1u] = v;
    }
}

static uint8_t rtc_count_within(const uint32_t *ring, uint8_t n, uint32_t now_s, uint32_t window_s)
{
    uint8_t c = 0;
    for (uint8_t i = 0; i < n; i++) {
        if ((uint32_t)(now_s - ring[i]) <= window_s) {
            c++;
        }
    }
    return c;
}

static bool s_nvs_ok;

static bool nvs_get_flag(const char *key)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (!s_nvs_ok || nvs_open("carnav", NVS_READONLY, &h) != ESP_OK) {
        return false;
    }
    (void)nvs_get_u8(h, key, &v);
    nvs_close(h);
    return v != 0u;
}

static void nvs_set_flag(const char *key, uint8_t v)
{
    nvs_handle_t h;
    if (!s_nvs_ok || nvs_open("carnav", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    (void)nvs_set_u8(h, key, v);
    (void)nvs_commit(h);
    nvs_close(h);
}

/* ------------------------------------------------------------------ event sink / debug log
 * Debug log (cn_dlog.h): a bounded ring of numeric events in RTC no-init memory. It survives deep sleep and software,
 * watchdog and panic resets, so the events before a reset are printed after it. Read-only; printed on the UART console
 * by hal_dlog_print() from the owner task; no personal data (event code, numeric argument, uptime, boot number). */

static RTC_NOINIT_ATTR cn_dlog_t s_dlog;
static portMUX_TYPE s_log_mux = portMUX_INITIALIZER_UNLOCKED;
static bool s_dlog_open;

static void dlog_push(uint8_t ev, uint32_t arg)
{
    uint32_t ms = hal_clock_ms();
    portENTER_CRITICAL(&s_log_mux);
    if (s_dlog_open) {
        cn_dlog_push(&s_dlog, ms, ev, arg);
    }
    portEXIT_CRITICAL(&s_log_mux);
}

void hal_event(cn_event_t ev, uint32_t arg)
{
    dlog_push((uint8_t)ev, arg);                       /* printed within about 1 s by hal_dlog_print() */
    switch (ev) {
    case CN_EV_FAULT:
        rtc_push(s_rtc.fault_s, &s_rtc.fault_n, CN_FAULTS_24H_LATCH, rtc_now_s());
        rtc_seal();
        break;
    case CN_EV_NVS_FAULT_LATCH: nvs_set_flag("fault", 1); break;
    case CN_EV_NVS_FAULT_CLEAR: nvs_set_flag("fault", 0); break;
    case CN_EV_UV_LATCH: s_rtc.uv = 1; rtc_seal(); nvs_set_flag("uv", 1); break;
    case CN_EV_UV_CLEAR: s_rtc.uv = 0; rtc_seal(); nvs_set_flag("uv", 0); break;
    default: break;
    }
}

static void h_event(void *ctx, cn_event_t ev, uint32_t arg)
{
    (void)ctx;
    hal_event(ev, arg);
}

size_t hal_log_count(void)
{
    portENTER_CRITICAL(&s_log_mux);
    size_t n = s_dlog_open ? (size_t)cn_dlog_count(&s_dlog) : 0u;
    portEXIT_CRITICAL(&s_log_mux);
    return n;
}

bool hal_log_get(size_t idx, hal_log_entry_t *out)
{
    cn_dlog_entry_t e;
    if (out == NULL || idx >= CN_DLOG_N) {
        return false;
    }
    portENTER_CRITICAL(&s_log_mux);
    bool ok = s_dlog_open && cn_dlog_get(&s_dlog, (uint32_t)idx, &e);
    portEXIT_CRITICAL(&s_log_mux);
    if (ok) {
        out->ms = e.ms;
        out->ev = e.ev;
        out->arg = e.arg;
        out->boot = e.boot;
    }
    return ok;
}

uint32_t hal_log_written(void)
{
    uint32_t w = 0;
    portENTER_CRITICAL(&s_log_mux);
    if (s_dlog_open && cn_dlog_valid(&s_dlog)) {
        w = s_dlog.written;
    }
    portEXIT_CRITICAL(&s_log_mux);
    return w;
}

/* Owner task, about once per second: prints at most max_lines pending debug-log entries (never inside a critical
 * section: each entry is copied out first). */
void hal_dlog_print(unsigned max_lines)
{
    for (unsigned i = 0; i < max_lines; i++) {
        cn_dlog_entry_t e;
        uint32_t lost = 0;
        portENTER_CRITICAL(&s_log_mux);
        bool have = s_dlog_open && cn_dlog_next(&s_dlog, &e, &lost);
        portEXIT_CRITICAL(&s_log_mux);
        if (lost != 0u) {
            ESP_LOGW(TAG, "dlog: %u entries were overwritten before they were printed", (unsigned)lost);
        }
        if (!have) {
            return;
        }
        ESP_LOGI(TAG, "dlog boot %u t=%u ms %s arg 0x%x", (unsigned)e.boot, (unsigned)e.ms, cn_dlog_ev_name(e.ev),
                 (unsigned)e.arg);
    }
}

/* ------------------------------------------------------------------ 12 V ADC */

static adc_oneshot_unit_handle_t s_adc;
static adc_cali_handle_t s_cali;
static bool s_cali_ok;
static bool s_adc_ok;
static volatile bool s_adc_failed;

static esp_err_t adc_setup(void)
{
    if (s_adc_ok) {
        return ESP_OK;                  /* already done by the wake fast path */
    }
    adc_oneshot_unit_init_cfg_t uc = { .unit_id = BOARD_V12_ADC_UNIT };
    esp_err_t e = adc_oneshot_new_unit(&uc, &s_adc);
    if (e != ESP_OK) {
        return e;
    }
    adc_oneshot_chan_cfg_t cc = { .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
    e = adc_oneshot_config_channel(s_adc, BOARD_V12_ADC_CHANNEL, &cc);
    if (e != ESP_OK) {
        return e;
    }
    adc_cali_curve_fitting_config_t cf = { .unit_id = BOARD_V12_ADC_UNIT, .chan = BOARD_V12_ADC_CHANNEL,
                                           .atten = ADC_ATTEN_DB_12, .bitwidth = ADC_BITWIDTH_DEFAULT };
    s_cali_ok = adc_cali_create_scheme_curve_fitting(&cf, &s_cali) == ESP_OK;
    if (!s_cali_ok) {
        /* LOW-8: once per power-on (RTC flag), not on every 10 s fast path */
        bool first = true;
        if (rtc_valid()) {
            first = cn_once(&s_rtc.cal_warned);
            rtc_seal();
        }
        if (first) {
            ESP_LOGW(TAG, "ADC not calibrated (no eFuse calibration data): 12 V value is an estimate");
        }
    }
#if BOARD_V12_DIV_ENABLE_GPIO >= 0
    gpio_reset_pin(BOARD_V12_DIV_ENABLE_GPIO);
    gpio_set_direction(BOARD_V12_DIV_ENABLE_GPIO, GPIO_MODE_OUTPUT);
    gpio_set_level(BOARD_V12_DIV_ENABLE_GPIO, !BOARD_V12_DIV_ENABLE_LEVEL);
#endif
    s_adc_ok = true;
    return ESP_OK;
}

/* false = measurement failed. A failure is NEVER turned into a number here. */
bool hal_adc_read_v12(uint16_t *mv)
{
    if (!s_adc_ok || mv == NULL) {
        return false;
    }
#if BOARD_V12_DIV_ENABLE_GPIO >= 0
    gpio_set_level(BOARD_V12_DIV_ENABLE_GPIO, BOARD_V12_DIV_ENABLE_LEVEL);
    esp_rom_delay_us(500);
#endif
    uint32_t sum = 0;
    bool ok = true;
    for (int i = 0; i < BOARD_V12_SAMPLES; i++) {
        int raw = 0;
        if (adc_oneshot_read(s_adc, BOARD_V12_ADC_CHANNEL, &raw) != ESP_OK || raw < 0) {
            ok = false;
            break;
        }
        int pin_mv;
        if (s_cali_ok) {
            if (adc_cali_raw_to_voltage(s_cali, raw, &pin_mv) != ESP_OK) {
                ok = false;
                break;
            }
        } else {
            pin_mv = raw * (int)BOARD_V12_MAX_PIN_MV / 4095;
        }
        sum += (uint32_t)pin_mv;
    }
#if BOARD_V12_DIV_ENABLE_GPIO >= 0
    gpio_set_level(BOARD_V12_DIV_ENABLE_GPIO, !BOARD_V12_DIV_ENABLE_LEVEL);
#endif
    if (!ok) {
        return false;
    }
    uint32_t pin_mv = sum / BOARD_V12_SAMPLES;
    if (pin_mv >= BOARD_V12_MAX_PIN_MV) {
        return false;               /* at the converter limit: the reading is not trustworthy */
    }
    int32_t v = (int32_t)(pin_mv * (uint32_t)BOARD_V12_DIV_X1000 / 1000u) + BOARD_V12_OFFSET_MV;
    if (v < 0) {
        return false;
    }
    if (v > 0xFFFE) {
        return false;
    }
    *mv = (uint16_t)v;
    return true;
}

uint8_t hal_reset_raw(void)
{
    return (uint8_t)esp_reset_reason();
}

void hal_note_sleep_why(uint32_t why)
{
    s_rtc.sleep_why = why;
    rtc_seal();
}

uint32_t hal_take_sleep_why(void)
{
    uint32_t w = rtc_valid() ? s_rtc.sleep_why : 0u;
    if (w != 0u) {
        s_rtc.sleep_why = 0u;
        rtc_seal();
    }
    return w;
}

bool hal_adc_failed(void)
{
    return s_adc_failed;
}

/* The core's interface returns only a number. On failure it gets 0 mV, the fail-safe reading: it means "supply
 * dead" to the core (gate closed, polling stopped, no awake qualification), and the failure itself is
 * flagged (hal_adc_failed, Status v12 = 0xFFFF "not available"). */
#ifdef CONFIG_CARNAV_BENCH_USB_POWER
/* Kept in the image on purpose: tools/ota_sign.py refuses an ELF that contains it */
const char hal_bench_marker[] __attribute__((used)) = "BENCH-USB-POWER-V12";
#endif
static uint16_t h_adc_v12_mv(void *ctx)
{
    (void)ctx;
    uint16_t mv;
#ifdef CONFIG_CARNAV_BENCH_USB_POWER
    /* BENCH ONLY (Kconfig CARNAV_BENCH_USB_POWER, marker BENCH-USB-POWER-V12): no battery on the 12 V input = USB power on the table.
     * Report a healthy 12.6 V so the core does not put the adapter to sleep 250 ms after boot. Never in a car or release image. */
    if (!hal_adc_read_v12(&mv) || mv < 6000u) {
        static bool s_bench_logged;
        if (!s_bench_logged) {
            s_bench_logged = true;
            ESP_LOGW(TAG, "%s: 12 V input empty, reporting 12.6 V (bench image, never for a car)", hal_bench_marker);
        }
        s_adc_failed = false;
        return 12600u;
    }
    s_adc_failed = false;
    return mv;
#endif
    if (hal_adc_read_v12(&mv)) {
        s_adc_failed = false;
        return mv;
    }
    if (!s_adc_failed) {
        ESP_LOGE(TAG, "12 V ADC read failed: reporting 0 mV (fail-safe) and not-available");
    }
    s_adc_failed = true;
    return 0;
}

/* ------------------------------------------------------------------ TWAI
 * Interrupt <-> owner-task contract (cn_hal_pure.h, host-tested):
 *  - RX: IDF 5.5.5 calls on_rx_done once per frame and twai_node_receive_from_isr only parses the latched frame
 *    (it consumes nothing), so the callback calls it EXACTLY ONCE (BLK-2). Frames go to a 1024-entry ring; a full ring
 *    drops and counts, and a drop is reported to the core as an RX error (MED-2).
 *  - TX: one static frame, one outstanding transmit, never queued by the driver (HIGH-2).
 *  - Error flags: atomic bits, taken with one exchange (MED-3). */
#define RX_Q 1024u
static twai_node_handle_t s_node;
/* true while the live node was created listen-only. Set BEFORE the node is created (its state callback can fire during
 * enable) and cleared when it is deleted; read by on_state (interrupt) and h_can_status. See lo_artifact(). */
static volatile bool s_node_listen_only;
static cn_can_mode_t s_mode = CN_CAN_STOPPED;
static cn_can_frame_t s_rxq[RX_Q];
static cn_rxring_t s_ring;
static cn_rxwake_t s_rxwake;                      /* 2026-12-10h: wake the owner task from the RX interrupt while a request is outstanding */
static TaskHandle_t s_owner;                      /* the owner task (hal_set_owner_task): H1 owner check and the RX wake target */
static cn_errflags_t s_errf;
static uint32_t s_drops_reported;                 /* owner task only */
static cn_hwovr_t s_hwovr;                        /* LOW-4: hardware FIFO overrun episodes (counted in on_rx_done) */
static uint32_t s_hwovr_reported;                 /* owner task only */
static cn_txslot_t s_txslot;
static twai_frame_t s_txf;                        /* the driver keeps a POINTER to this: it must outlive the transmit */
static uint8_t s_txbuf[8];
static uint32_t s_tx_refused;                     /* frames + NORMAL-mode requests refused (real TX commented out) */
static uint32_t s_tx_refused_logged;              /* owner task only */
static uint32_t s_tx_refused_log_ms;
static bool s_tx_refused_log_any;

/* Owner task only (never from hal_can_tx: that runs inside the gate's critical section, where logging is not allowed).
 * Rate-limited: the first refusal at once, then at most one line per minute. */
static void tx_refused_log(void)
{
    uint32_t n = s_tx_refused;
    if (n == s_tx_refused_logged) {
        return;
    }
    uint32_t now = hal_clock_ms();
    if (s_tx_refused_log_any && (uint32_t)(now - s_tx_refused_log_ms) < 60000u) {
        return;
    }
    s_tx_refused_log_any = true;
    s_tx_refused_log_ms = now;
    s_tx_refused_logged = n;
    ESP_LOGW(TAG, "real CAN transmit is disabled in this build (commented out until the bench tests passed): %u refused",
             (unsigned)n);
    dlog_push(CN_DLOG_EV_TX_REFUSED, n);
}

/* Round-3 M2: the run-time refusal is derived from BOTH the macro and the fw-info record the image carries (TX_BUILT, bit 0
 * of the flags word at head[24]). The record is what tools/ota_sign.py and the device's OTA core look at, so the behaviour
 * can never be more permissive than what the record declares (an indented #undef / #define HAL_REAL_TX_BUILT 1 placed after
 * the record changes the macro but not the record: the transmit stays refused). The _Static_assert at the very end of this
 * file refuses such a redefinition at compile time as well. */
static bool h_tx_disabled(void *ctx)
{
    (void)ctx;
    return HAL_REAL_TX_BUILT == 0 || (s_fw_info.head[24] & 0x01u) == 0u;
}

static bool rx_parse(void *ctx, cn_rx_parsed_t *p)
{
    twai_node_handle_t h = (twai_node_handle_t)ctx;
    uint8_t buf[8] = { 0 };
    twai_frame_t f = { .buffer = buf, .buffer_len = sizeof buf };
    if (twai_node_receive_from_isr(h, &f) != ESP_OK) {
        return false;
    }
    p->id = f.header.id;
    p->ext = f.header.ide != 0u;
    p->dlc = f.header.dlc;
    memcpy(p->data, buf, sizeof p->data);
    return true;
}

static bool on_rx_done(twai_node_handle_t h, const twai_rx_done_event_data_t *e, void *u)
{
    (void)e; (void)u;
    uint32_t before = cn_rxring_dropped(&s_ring);
    (void)cn_rx_callback_step(&s_ring, rx_parse, h);
    if (cn_rxring_dropped(&s_ring) != before) {
        cn_errf_set(&s_errf, CN_ERRF_RX_OVERFLOW);
    }
    /* LOW-4: the IDF driver clears a hardware FIFO overrun silently; its DOS/MS status bit is still set while the
     * frames received before the lost one are delivered, so it is sampled here (see cn_hwovr_t). */
    if (cn_hwovr_observe(&s_hwovr, (twai_ll_get_status(TWAI_LL_GET_HW(0)) & (TWAI_LL_STATUS_DOS | TWAI_LL_STATUS_MS)) != 0u)) {
        cn_errf_set(&s_errf, CN_ERRF_RX_OVERFLOW);
    }
    /* 2026-12-10h: a frame arrived while a request is outstanding: wake the owner task so an ISO-TP flow control leaves within a
     * millisecond or two (the BMS gives up after about 75 ms). No frame is sent from here: the owner task does it, through the gate. */
    if (cn_rxwake_on_frame(&s_rxwake) && s_owner != NULL) {
        BaseType_t hp = pdFALSE;
        vTaskNotifyGiveFromISR(s_owner, &hp);
        return hp == pdTRUE;
    }
    return false;
}

static bool on_tx_done(twai_node_handle_t h, const twai_tx_done_event_data_t *e, void *u)
{
    (void)h; (void)e; (void)u;
    cn_txslot_release(&s_txslot);
    return false;
}

static bool on_error(twai_node_handle_t h, const twai_error_event_data_t *e, void *u)
{
    (void)h; (void)e; (void)u;
    cn_errf_set(&s_errf, CN_ERRF_RX_ERROR | CN_ERRF_ERROR_FRAME);
    return false;
}

/* The errata fix for listen-only mode (CONFIG_TWAI_ERRATA_FIX_LISTEN_ONLY_DOM, must stay on) starts a listen-only node
 * with REC = 128, so the driver says ERROR_PASSIVE on a healthy silent bus. true = that passive state is the artifact
 * and is ignored (cn_hal_pure.h). Never true in NORMAL mode, so a real error passive there still faults (INV-10). */
static inline bool lo_artifact(void)
{
#if defined(CONFIG_TWAI_ERRATA_FIX_LISTEN_ONLY_DOM)
    return cn_twai_lo_artifact(true, s_node_listen_only);
#else
    return cn_twai_lo_artifact(false, s_node_listen_only);
#endif
}

static inline cn_twai_st_t twai_st(twai_error_state_t s)
{
    if (s == TWAI_ERROR_PASSIVE) {
        return CN_TWAI_ST_PASSIVE;
    }
    if (s == TWAI_ERROR_BUS_OFF) {
        return CN_TWAI_ST_BUS_OFF;
    }
    return CN_TWAI_ST_OK;
}

static bool on_state(twai_node_handle_t h, const twai_state_change_event_data_t *e, void *u)
{
    (void)h; (void)u;
    unsigned bits = cn_twai_state_errf(twai_st(e->new_sta), lo_artifact());
    if (bits != 0u) {
        cn_errf_set(&s_errf, bits);
    }
    return false;
}

static void node_destroy(void)
{
    if (s_node != NULL) {
        (void)twai_node_disable(s_node);
        (void)twai_node_delete(s_node);
        s_node = NULL;
    }
    s_node_listen_only = false;                   /* no node, no listen-only artifact */
    cn_txslot_release(&s_txslot);                /* the node is gone: a pending transmit can no longer complete */
}

static esp_err_t node_create(bool listen_only)
{
    twai_onchip_node_config_t c;
    memset(&c, 0, sizeof c);
    /* Listen-only: the TX pin is not even routed to the controller (-1): it physically cannot drive the bus. */
    c.io_cfg.tx = listen_only ? (gpio_num_t)-1 : (gpio_num_t)BOARD_CAN_TX_GPIO;
    c.io_cfg.rx = (gpio_num_t)BOARD_CAN_RX_GPIO;
    c.io_cfg.quanta_clk_out = (gpio_num_t)-1;
    c.io_cfg.bus_off_indicator = (gpio_num_t)-1;
    c.bit_timing.bitrate = BOARD_CAN_BITRATE;
    c.fail_retry_cnt = 0;                    /* single shot: no automatic retransmission (spec 4.4 item 6) */
    /* depth 0 makes the driver create no TX queue, and twai_node_get_info then asserts on the NULL queue
     * (seen on the owner-accepted build). Depth 1 costs nothing: the TX pin is -1 in listen-only mode and TX is
     * commented out in the firmware, so no frame can leave the chip. */
    c.tx_queue_depth = 1u;
    c.intr_priority = 0;
    c.flags.enable_listen_only = listen_only ? 1u : 0u;
    /* set before the node exists: enable already stores the artificial passive state (see lo_artifact) */
    s_node_listen_only = listen_only;
    esp_err_t e = twai_new_node_onchip(&c, &s_node);
    if (e != ESP_OK) {
        s_node = NULL;
        s_node_listen_only = false;
        return e;
    }
    twai_event_callbacks_t cb = { .on_tx_done = on_tx_done, .on_rx_done = on_rx_done, .on_error = on_error,
                                  .on_state_change = on_state };
    e = twai_node_register_event_callbacks(s_node, &cb, NULL);
    if (e == ESP_OK) {
        e = twai_node_enable(s_node);
    }
    if (e != ESP_OK) {
        node_destroy();
    }
    return e;
}

static int h_can_set_mode(void *ctx, cn_can_mode_t m)
{
    (void)ctx;
    if (m == CN_CAN_NORMAL && h_tx_disabled(ctx)) {
        /* the transmit is commented out: NORMAL mode is refused too (a node in normal mode ACKs every frame and can send
         * error frames). Nothing changes: the controller stays as it is (listen-only or stopped). */
        s_tx_refused++;
        tx_refused_log();
        return -1;
    }
    if (m == s_mode) {
        return 0;
    }
    /* leaving NORMAL (or any change): transceiver to silent FIRST, then the controller goes away */
    standby_set(true);
    node_destroy();
    cn_rxring_flush(&s_ring);                     /* producer stopped (node deleted) */
    (void)cn_errf_take(&s_errf);
    s_drops_reported = cn_rxring_dropped(&s_ring);
    s_hwovr_reported = cn_hwovr_count(&s_hwovr);
    txd_idle_high();                           /* idle TXD recessive (high) while the controller does not own the pin */
    s_mode = CN_CAN_STOPPED;
    if (m == CN_CAN_STOPPED) {
        return 0;
    }
    esp_err_t e = node_create(m == CN_CAN_LISTEN_ONLY);
    if (e != ESP_OK) {
        ESP_LOGE(TAG, "TWAI start failed: %s", esp_err_to_name(e));
        return -1;
    }
    /* A true standby transceiver delivers nothing to RXD in standby, so passive listening needs it active. With
     * BOARD_CAN_STBY_GPIO < 0 there is no pin to drive and nothing happens here. In LISTEN_ONLY the controller TX
     * pin is not routed at all (tx = -1) and TXD idles recessive through the GPIO, so the bus cannot be driven. */
    standby_set(false);
    s_mode = m;
    return 0;
}

/* Passive capture of the ids on the bus (receive side only, nothing is transmitted from here): a line per new id and per
 * changed payload, the lock / ignition / door bits of the watched ids decoded, and a summary every 10 s. Lines are limited
 * to 20 per second and go to the log at info level (the log is off after a boot until the Log page switches it on). */
static cn_cap_t s_cap;
static uint32_t s_cap_tok_ms, s_cap_tok;

static void cap_print(const cn_can_frame_t *f, const cn_cap_ent_t *e, cn_cap_ev_t ev)
{
    uint32_t now = hal_clock_ms();
    if ((uint32_t)(now - s_cap_tok_ms) >= 1000u) {
        s_cap_tok_ms = now;
        s_cap_tok = 20u;
    }
    if (s_cap_tok == 0u) {
        return;
    }
    s_cap_tok--;
    char extra[96] = "";
    if (!f->ext && f->id == 0x583u) {
        (void)snprintf(extra, sizeof extra, " | ZV_02 locked_ext %u int %u safe %u armed DWA %u IRUE %u doors 0x%02x valid %u",
                       cn_cap_bit(f->data, 17), cn_cap_bit(f->data, 16), cn_cap_bit(f->data, 20), cn_cap_bit(f->data, 31),
                       cn_cap_bit(f->data, 30), (unsigned)(f->data[3] & 0x3Fu), cn_cap_bit(f->data, 54));
    } else if (!f->ext && f->id == 0x3C0u) {
        (void)snprintf(extra, sizeof extra, " | Klemmen KL15 %u S %u X %u", cn_cap_bit(f->data, 17), cn_cap_bit(f->data, 16),
                       cn_cap_bit(f->data, 18));
    } else if (!f->ext && f->id == 0x3D0u) {
        (void)snprintf(extra, sizeof extra, " | FT door open %u locked %u", cn_cap_bit(f->data, 0), cn_cap_bit(f->data, 1));
    }
    ESP_LOGI(TAG, "CAN %s 0x%X%s len %u data %02X %02X %02X %02X %02X %02X %02X %02X n=%u%s",
             ev == CN_CAP_NEW ? "new" : "chg", (unsigned)f->id, f->ext ? "x" : "", (unsigned)f->len, f->data[0], f->data[1],
             f->data[2], f->data[3], f->data[4], f->data[5], f->data[6], f->data[7], (unsigned)e->count, extra);
}

/* 2026-12-07: the frames THIS adapter transmits (the capture above is receive only): hal_can_tx stores each accepted
 * frame in a small ring (no logging there, it runs in the gate's critical section), the owner task prints them here, at
 * info level, as "CAN tx 0x<id> len .. data ..". A batch sends a few dozen frames at most. */
#define TXLOG_N 32u
static cn_can_frame_t s_txlog[TXLOG_N];
static uint32_t s_txlog_ms[TXLOG_N];             /* 2026-12-10h: the REAL send time of each logged frame (the line is printed later) */
static volatile uint32_t s_txlog_head, s_txlog_tail, s_txlog_lost;
static volatile uint32_t s_tx_failed, s_tx_failed_logged;   /* 2026-12-10h: twai_node_transmit refused a frame (counted in hal_can_tx, logged by the owner task) */

static void txlog_flush(void)
{
    while (s_txlog_tail != s_txlog_head) {
        const cn_can_frame_t *f = &s_txlog[s_txlog_tail % TXLOG_N];
        ESP_LOGI(TAG, "CAN tx 0x%X%s len %u data %02X %02X %02X %02X %02X %02X %02X %02X at %u ms", (unsigned)f->id, f->ext ? "x" : "",
                 (unsigned)f->len, f->data[0], f->data[1], f->data[2], f->data[3], f->data[4], f->data[5], f->data[6],
                 f->data[7], (unsigned)s_txlog_ms[s_txlog_tail % TXLOG_N]);
        s_txlog_tail++;
    }
    if (s_tx_failed != s_tx_failed_logged) {
        s_tx_failed_logged = s_tx_failed;
        ESP_LOGW(TAG, "CAN tx: %u transmit failures so far (twai_node_transmit)", (unsigned)s_tx_failed_logged);
    }
    if (s_txlog_lost != 0u) {
        ESP_LOGI(TAG, "CAN tx: %u frames not logged (ring full)", (unsigned)s_txlog_lost);
        s_txlog_lost = 0u;
    }
}

static int h_can_rx(void *ctx, cn_can_frame_t *f)
{
    (void)ctx;
    /* 2026-12-10h: the pending "CAN tx" lines are NOT printed before the frame is taken (a console line costs several ms, which delayed
     * the ISO-TP flow control): they are printed when the ring is empty. */
    if (!cn_rxring_pop(&s_ring, f)) {
        txlog_flush();
        return 0;
    }
    const cn_cap_ent_t *ent = NULL;
    cn_cap_ev_t ev = cn_cap_feed(&s_cap, f, hal_clock_ms(), &ent);
    if (ev != CN_CAP_NONE && ent != NULL) {
        cap_print(f, ent, ev);
    }
    uint32_t frames = 0;
    if (cn_cap_summary_due(&s_cap, hal_clock_ms(), 10000u, &frames)) {
        ESP_LOGI(TAG, "CAN summary: %u frames in 10 s, %u ids, %u ids did not fit", (unsigned)frames, (unsigned)s_cap.ids,
                 (unsigned)s_cap.lost_ids);
    }
    return 1;
}

/* Controller state / TEC / REC changes go to the log (and so to the web Log page), so a real bus problem can be seen
 * there. Owner task only. At most one line per 2 s: a change suppressed by the limit is logged later, because the
 * comparison is against the last LOGGED values. The raw driver values are printed; the listen-only artifact is named. */
static bool s_twai_log_any;
static uint32_t s_twai_log_ms;
static int s_twai_log_state = (int)TWAI_ERROR_ACTIVE;
static uint32_t s_twai_log_tec, s_twai_log_rec;

static void twai_state_log(twai_error_state_t state, uint32_t tec, uint32_t rec, bool art)
{
    /* the statics start as "error active, 0, 0" (TWAI_ERROR_ACTIVE is 0): a clean controller logs nothing */
    if (s_twai_log_state == (int)state && s_twai_log_tec == tec && s_twai_log_rec == rec) {
        return;
    }
    uint32_t now = hal_clock_ms();
    if (s_twai_log_any && (uint32_t)(now - s_twai_log_ms) < 2000u) {
        return;
    }
    s_twai_log_any = true;
    s_twai_log_ms = now;
    s_twai_log_state = (int)state;
    s_twai_log_tec = tec;
    s_twai_log_rec = rec;
    static const char *const names[] = { "error active", "error warning", "error passive", "bus off" };
    unsigned i = (unsigned)state;
    ESP_LOGW(TAG, "TWAI state %s, tec %u, rec %u%s", i < 4u ? names[i] : "unknown", (unsigned)tec, (unsigned)rec,
             (art && state == TWAI_ERROR_PASSIVE) ? " (listen-only errata artifact, ignored)" : "");
}

static void h_can_status(void *ctx, cn_can_status_t *st)
{
    (void)ctx;
    memset(st, 0, sizeof *st);
    unsigned bits = cn_errf_take(&s_errf);
    uint32_t d = cn_rxring_dropped(&s_ring);
    if (d != s_drops_reported) {                  /* MED-2: drops are never silent: logged and reported as an RX error */
        ESP_LOGE(TAG, "RX ring overflow: %u frames dropped", (unsigned)(d - s_drops_reported));
        s_drops_reported = d;
        bits |= CN_ERRF_RX_OVERFLOW;
    }
    uint32_t ho = cn_hwovr_count(&s_hwovr);
    if (ho != s_hwovr_reported) {                 /* LOW-4: hardware FIFO overrun = frames lost = an RX error */
        ESP_LOGE(TAG, "TWAI hardware RX FIFO overrun: %u episode(s)", (unsigned)(ho - s_hwovr_reported));
        s_hwovr_reported = ho;
        bits |= CN_ERRF_RX_OVERFLOW;
    }
    cn_errf_to_status(bits, st);
    tx_refused_log();                             /* a refusal is NOT a bus error: logged here, never reported as one */
    if (s_node != NULL) {
        twai_node_status_t ns;
        if (twai_node_get_info(s_node, &ns, NULL) == ESP_OK) {
            bool art = lo_artifact();
            cn_twai_state_to_status(twai_st(ns.state), ns.tx_error_count, ns.rx_error_count, art, st);
            twai_state_log(ns.state, ns.tx_error_count, ns.rx_error_count, art);
        }
    }
}

/* THE transmit function of the firmware (the only place that may hold the TWAI transmit call, INV-4). The frame lives in
 * static storage because the driver keeps a pointer to it, and a transmit is REFUSED while the previous one is still
 * outstanding (never queued).
 * WP3 (2026-12-02): the single live call below is reached only through cn_hal_t.can_tx, which only the
 * core's read-only TX gate calls (cn_uds_gate.c cn_can_tx_gate_submit): every frame that reaches here already passed the
 * gate's whitelist (service 0x22 only while CARNAV_GATE_22_ONLY, hard-deny list, rate limits, single-outstanding rule).
 * Runs inside the gate's critical section: no logging here (the owner task logs a refusal, rate-limited, tx_refused_log). */
static int hal_can_tx(void *ctx, const cn_can_frame_t *f, bool single_shot)
{
    (void)ctx;
    if (!single_shot || s_mode != CN_CAN_NORMAL || s_node == NULL || f == NULL || f->len > 8u) {
        return -1;                          /* the controller is configured single-shot only; refuse anything else */
    }
    if (!cn_txslot_try_acquire(&s_txslot)) {
        return -1;                          /* controller busy: the core gate treats this as a refused frame */
    }
    memcpy(s_txbuf, f->data, f->len);
    memset(&s_txf, 0, sizeof s_txf);
    s_txf.header.id = f->id;
    s_txf.header.dlc = f->len;
    s_txf.header.ide = f->ext ? 1u : 0u;
    s_txf.buffer = s_txbuf;
    s_txf.buffer_len = f->len;
    /* REAL-TX-ENABLED: to disable again (PIN_VERIFICATION.md "TX is commented out"), wrap the two lines below in a comment,
     * add back the three refusal lines (release the slot, count s_tx_refused, return -1), set HAL_REAL_TX_BUILT to 0, change
     * the INV-4 rule in scripts/check_hal_tx.sh and scripts/check_glue_invariants.sh back to ZERO live calls, run make test. */
    if (twai_node_transmit(s_node, &s_txf, 0) != ESP_OK) {
        cn_txslot_release(&s_txslot);
        s_tx_failed++;
        return -1;
    }
    if (s_txlog_head - s_txlog_tail < TXLOG_N) {
        s_txlog[s_txlog_head % TXLOG_N] = *f;
        s_txlog_ms[s_txlog_head % TXLOG_N] = hal_clock_ms();
        s_txlog_head++;
    } else {
        s_txlog_lost++;
    }
    return 0;
}

/* ------------------------------------------------------------------ deep sleep */

uint8_t hal_wake_is_can(void)
{
#ifdef CONFIG_CARNAV_WAKE_TRANSCEIVER_RXD
    return 1;
#else
    return 0;
#endif
}

/* Pins that must stay quiet while the chip sleeps: standby asserted (if the board has the pin) and TXD recessive,
 * both latched by the pad hold. A timer wake (fast path) does not release them. */
static void hold_quiet_pins(void)
{
#ifndef CONFIG_CARNAV_MOCK_CAN
    txd_idle_high();                                   /* LOW-3: the pin must be an OUTPUT at 1 before it is held, never the
                                                        * leftover signal of a deleted NORMAL-mode controller */
    gpio_hold_en(BOARD_CAN_TX_GPIO);
#if BOARD_CAN_STBY_GPIO >= 0
    gpio_hold_en(BOARD_CAN_STBY_GPIO);
#endif
    gpio_deep_sleep_hold_en();
#endif
}

#ifdef CONFIG_CARNAV_WAKE_TIMER_VOLTAGE_POLL
static cn_wbo_cfg_t wbo_cfg(void)
{
    return cn_wbo_cfg_make((uint32_t)CONFIG_CARNAV_WAKE_POLL_PERIOD_S, (uint32_t)CONFIG_CARNAV_WAKE_BACKOFF_MAX_S,
                           (uint8_t)CONFIG_CARNAV_WAKE_BACKOFF_QUIET_WAKES, (uint16_t)CONFIG_CARNAV_WAKE_BACKOFF_STEP_MV);
}
#endif

/* MED-C: the voltage-poll period is the base period backed off by cn_wake_backoff.h (state in the sealed RTC block; an
 * invalid block means no back-off). The guard-latched period is not touched. */
static uint64_t sleep_period_us(bool timer_wake)
{
#ifdef CONFIG_CARNAV_WAKE_TIMER_VOLTAGE_POLL
    uint64_t s_ = (uint64_t)CONFIG_CARNAV_WAKE_UV_PERIOD_S;
    if (timer_wake) {
        cn_wbo_cfg_t c = wbo_cfg();
        cn_wbo_t w;
        cn_wbo_init(&w);
        if (rtc_valid()) {
            w = s_rtc.wbo;
        }
        s_ = (uint64_t)cn_wbo_period_s(&c, &w);
    }
    return s_ * 1000000ULL;
#else
    (void)timer_wake;
    return (uint64_t)BOARD_TIMER_WAKE_S * 1000000ULL;
#endif
}

/* MED-C: end of an awake period, called by the core right before deep sleep */
static void h_wake_summary(void *ctx, const cn_wake_summary_t *s)
{
    (void)ctx;
#ifdef CONFIG_CARNAV_WAKE_TIMER_VOLTAGE_POLL
    if (rtc_valid()) {
        cn_wbo_t w = s_rtc.wbo;
        cn_wbo_on_wake_end(&w, s->timer_wake_boot && s->hv_confirmed, s->foreign_frames, s->phone_bonded);
        s_rtc.wbo = w;
        rtc_seal();
        cn_wbo_cfg_t c = wbo_cfg();
        ESP_LOGI(TAG, "awake %u ms, %u frames, phone=%d: quiet wakes %u, next poll period %u s", (unsigned)s->awake_ms,
                 (unsigned)s->foreign_frames, (int)s->phone_bonded, (unsigned)w.quiet_wakes,
                 (unsigned)cn_wbo_period_s(&c, &w));
    }
#else
    (void)s;
#endif
}

void hal_deep_sleep(bool timer_wake)
{
    node_destroy();
    standby_set(true);
    hold_quiet_pins();
#if BOARD_V12_DIV_ENABLE_GPIO >= 0
    gpio_set_level(BOARD_V12_DIV_ENABLE_GPIO, !BOARD_V12_DIV_ENABLE_LEVEL);
#endif
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
#ifdef CONFIG_CARNAV_WAKE_TRANSCEIVER_RXD
    esp_sleep_enable_ext1_wakeup_io(1ULL << BOARD_WAKE_GPIO,
                                    BOARD_WAKE_LEVEL ? ESP_EXT1_WAKEUP_ANY_HIGH : ESP_EXT1_WAKEUP_ANY_LOW);
    if (timer_wake) {
        esp_sleep_enable_timer_wakeup(sleep_period_us(true));
    }
#else
    esp_sleep_enable_timer_wakeup(sleep_period_us(timer_wake));
#endif
    ESP_LOGI(TAG, "deep sleep (timer_wake=%d, wake pin=%d)", (int)timer_wake, (int)hal_wake_is_can());
    esp_deep_sleep_start();
    for (;;) {
    }
}

static void h_enter_deep_sleep(void *ctx, bool timer_wake)
{
    (void)ctx;
    hal_deep_sleep(timer_wake);
}

/* ------------------------------------------------------------------ boot info, init */

void hal_boot_info(cn_boot_info_t *bi)
{
    memset(bi, 0, sizeof *bi);
    bi->init_ok = s_adc_ok && s_nvs_ok;
    switch (esp_sleep_get_wakeup_cause()) {
    case ESP_SLEEP_WAKEUP_EXT1: bi->wake = CN_WAKE_CAN; break;
    case ESP_SLEEP_WAKEUP_TIMER: bi->wake = CN_WAKE_TIMER; break;
    default: bi->wake = CN_WAKE_POWERON; break;
    }
    esp_reset_reason_t rr = esp_reset_reason();
    if (rr == ESP_RST_BROWNOUT) {
        bi->reset = CN_RST_BROWNOUT;
    } else if (rr == ESP_RST_TASK_WDT || rr == ESP_RST_INT_WDT || rr == ESP_RST_WDT) {
        bi->reset = CN_RST_WATCHDOG;
    }
    uint32_t now = rtc_now_s();
    bi->wdt_resets_1h = rtc_count_within(s_rtc.wdt_s, s_rtc.wdt_n, now, 3600u);
    bi->faults_24h = rtc_count_within(s_rtc.fault_s, s_rtc.fault_n, now, 86400u);
    bi->fault_latched_nvs = nvs_get_flag("fault");
    bi->uv_guard_latched = nvs_get_flag("uv");
    s_rtc.uv = bi->uv_guard_latched ? 1u : 0u;      /* the fast path reads this copy, it cannot read NVS */
    rtc_seal();
    bi->rtc_gate_open_stale = 0;           /* nothing about the gate is ever stored (INV-14) */
}

bool hal_button_pressed(void)
{
#if BOARD_BUTTON_GPIO >= 0
    return gpio_get_level(BOARD_BUTTON_GPIO) == BOARD_BUTTON_ACTIVE_LEVEL;
#else
    return false;
#endif
}

/* ---- optional hooks of cn_hal_t (H1 owner check, critical section for the gate, H2 reset, M3 mode read-back) ---- */
static volatile uint32_t s_owner_violations;
static portMUX_TYPE s_crit_mux = portMUX_INITIALIZER_UNLOCKED;

void hal_set_owner_task(void *t)
{
    s_owner = (TaskHandle_t)t;
}

/* 2026-12-10h, owner task: arm / disarm the RX wake (cn_hal_pure.h). Returns true when armed AND a received frame is already waiting in
 * the ring (it arrived before the arming: the caller must not wait for a notification that will not come). */
bool hal_rx_wake_arm(bool on)
{
    (void)cn_rxwake_arm(&s_rxwake, on);
    return on && cn_rxring_pending(&s_ring);
}

uint32_t hal_owner_violations(void)
{
    return s_owner_violations;
}

static void h_assert_owner(void *ctx)
{
    (void)ctx;
    if (s_owner != NULL && xTaskGetCurrentTaskHandle() != s_owner) {
        /* recorded, not fatal: the core's mailbox calls are the legal cross-task path. Round-2 LOW-2: the first one (and
         * every 256th) also goes to the debug log, so it shows on the console. No logging call here: this may run in
         * another task inside a critical section of the caller. */
        s_owner_violations++;
        if ((s_owner_violations & 0xFFu) == 1u) {
            dlog_push(CN_DLOG_EV_OWNER, s_owner_violations);
        }
    }
}

static void h_crit_enter(void *ctx)
{
    (void)ctx;
    portENTER_CRITICAL(&s_crit_mux);
}

static void h_crit_exit(void *ctx)
{
    (void)ctx;
    portEXIT_CRITICAL(&s_crit_mux);
}

/* LOW-2: before every restart the controller goes away, standby is asserted and TXD is driven HIGH and pad-held, so the
 * pin does not float while the chip resets (the hold survives a software reset; power-on and brownout still need the
 * external pull-up, PIN_VERIFICATION.md). The next boot releases it in hal_early_silent() with the level already set. */
static void h_reset_request(void *ctx)
{
    (void)ctx;
    node_destroy();
    standby_set(true);
    hold_quiet_pins();
    esp_restart();
}

static int h_can_get_mode(void *ctx)
{
    (void)ctx;
    /* read back what really exists, not what was asked for: no node = stopped */
    if (s_node == NULL) {
        return (int)CN_CAN_STOPPED;
    }
    twai_node_status_t ns;
    if (twai_node_get_info(s_node, &ns, NULL) != ESP_OK) {
        return -1;
    }
    return (int)s_mode;
}

static int h_can_hard_reset(void *ctx)
{
    (void)ctx;
    standby_set(true);
    node_destroy();
    txd_idle_high();                              /* LOW-3: do not leave the pin to the deleted controller */
    s_mode = CN_CAN_STOPPED;
    return s_node == NULL ? 0 : -1;
}

static cn_hal_t s_hal;

esp_err_t hal_init(void)
{
    cn_rxring_init(&s_ring, s_rxq, RX_Q);
    atomic_init(&s_errf, 0u);
    cn_txslot_init(&s_txslot);
    cn_hwovr_init(&s_hwovr);
    s_hwovr_reported = 0;
    if (!rtc_valid()) {
        memset(&s_rtc, 0, sizeof s_rtc);   /* power-on or corrupt: start clean (counters only, no gate data) */
        s_rtc.magic = RTC_MAGIC;
        rtc_seal();
    }
    esp_reset_reason_t rr = esp_reset_reason();
    if (rr == ESP_RST_BROWNOUT || rr == ESP_RST_TASK_WDT || rr == ESP_RST_INT_WDT || rr == ESP_RST_WDT) {
        rtc_push(s_rtc.wdt_s, &s_rtc.wdt_n, CN_WDT_RESETS_FAULT, rtc_now_s());
        rtc_seal();
    }
    portENTER_CRITICAL(&s_log_mux);
    (void)cn_dlog_open(&s_dlog);                    /* keeps the events of earlier boots unless the block is corrupt */
    s_dlog_open = true;
    portEXIT_CRITICAL(&s_log_mux);
    dlog_push(CN_DLOG_EV_BOOT, ((uint32_t)esp_sleep_get_wakeup_cause() << 8) | ((uint32_t)rr & 0xFFu));
    esp_err_t e = nvs_flash_init();
    if (e == ESP_ERR_NVS_NO_FREE_PAGES || e == ESP_ERR_NVS_NEW_VERSION_FOUND) {
        (void)nvs_flash_erase();
        e = nvs_flash_init();
    }
    s_nvs_ok = (e == ESP_OK);
    esp_err_t a = adc_setup();
    if (a != ESP_OK) {
        ESP_LOGE(TAG, "ADC setup failed: %s", esp_err_to_name(a));
    }
#if BOARD_BUTTON_GPIO >= 0
    gpio_config_t bc = { .pin_bit_mask = 1ULL << BOARD_BUTTON_GPIO, .mode = GPIO_MODE_INPUT,
                         .pull_up_en = BOARD_BUTTON_ACTIVE_LEVEL ? GPIO_PULLUP_DISABLE : GPIO_PULLUP_ENABLE,
                         .pull_down_en = BOARD_BUTTON_ACTIVE_LEVEL ? GPIO_PULLDOWN_ENABLE : GPIO_PULLDOWN_DISABLE };
    (void)gpio_config(&bc);
#endif
    s_hal.ctx = NULL;
    s_hal.clock_ms = h_clock;
    s_hal.can_tx = hal_can_tx;
    s_hal.can_rx = h_can_rx;
    s_hal.can_status = h_can_status;
    s_hal.can_set_mode = h_can_set_mode;
    s_hal.adc_v12_mv = h_adc_v12_mv;
    s_hal.enter_deep_sleep = h_enter_deep_sleep;
    s_hal.event = h_event;
    s_hal.assert_owner = h_assert_owner;
    s_hal.critical_enter = h_crit_enter;
    s_hal.critical_exit = h_crit_exit;
    s_hal.reset_request = h_reset_request;
    s_hal.can_get_mode = h_can_get_mode;
    s_hal.can_hard_reset = h_can_hard_reset;
    s_hal.wake_summary = h_wake_summary;
    s_hal.tx_disabled = h_tx_disabled;
    return (s_nvs_ok && s_adc_ok) ? ESP_OK : ESP_FAIL;
}

const cn_hal_t *hal_get(void)
{
    return &s_hal;
}

const uint8_t *hal_fw_info(void)
{
    return (const uint8_t *)&s_fw_info;
}

uint32_t hal_tx_refused_count(void)
{
    return s_tx_refused;
}

/* ------------------------------------------------------------------ wake fast path (HIGH-1)
 * Called FIRST in app_main, before NVS, BLE, the safety core or any logging. On a timer wake in voltage-poll mode the
 * chip reads the 12 V ADC (plausibility checked, cn_wake_fp_step) and goes straight back to deep sleep unless the
 * voltage condition says "car is on". An unknown ADC reading means stay asleep. Returns true = continue with the full
 * boot (*hv_confirmed tells the core that the voltage was confirmed high), false is never returned: sleep does not
 * return. Power-on resets and every other wake cause always run the full boot. */
static bool s_rise_wake;                              /* RAM: this boot's fast path saw a physical rise (set before anything else runs, cleared by every reset) */

bool hal_wake_rise_confirmed(void)
{
    return s_rise_wake;
}

bool hal_vlow_latch_get(void)
{
    return rtc_valid() && s_rtc.vlow != 0u;
}

void hal_vlow_latch_set(bool v)
{
    if (rtc_valid() && (s_rtc.vlow != 0u) != v) {
        s_rtc.vlow = v ? 1u : 0u;
        rtc_seal();
    }
}

bool hal_wake_fast_path(bool *hv_confirmed)
{
    if (hv_confirmed != NULL) {
        *hv_confirmed = false;
    }
    s_rise_wake = false;
#if defined(CONFIG_CARNAV_WAKE_TIMER_VOLTAGE_POLL) && !defined(CONFIG_CARNAV_MOCK_CAN)
    if (esp_sleep_get_wakeup_cause() != ESP_SLEEP_WAKEUP_TIMER) {
        return true;
    }
    unsigned uv = 2u;                                  /* unknown: strictest of both */
    bool rtc_ok = rtc_valid();
    if (rtc_ok && s_rtc.uv <= 1u) {
        uv = s_rtc.uv;
    }
    cn_wake_cfg_t cfg = cn_wake_cfg_make(uv, (uint32_t)CONFIG_CARNAV_WAKE_V_MV, (uint32_t)CONFIG_CARNAV_WAKE_HYST_MV,
                                         (uint32_t)CONFIG_CARNAV_WAKE_CONFIRM_MS, (uint32_t)CONFIG_CARNAV_WAKE_UV_CONFIRM_MS);
    cn_wake_fp_result_t r = CN_WAKE_FP_SLEEP;
    if (adc_setup() == ESP_OK) {
        cn_wake_fp_t st;
        cn_wake_fp_init(&st);
        uint32_t t0 = hal_clock_ms();
        bool have_first = false;
        uint16_t first_mv = 0;
        uint16_t last_mv = 0;                          /* 2026-12-09f: the last valid in-range sample (the confirming one) */
        for (;;) {
            uint16_t mv = 0;
            bool valid = hal_adc_read_v12(&mv);
            if (valid && !have_first && mv >= CN_ADC_MIN_MV && mv <= CN_ADC_MAX_MV) {
                have_first = true;
                first_mv = mv;
            }
            if (valid && mv >= CN_ADC_MIN_MV && mv <= CN_ADC_MAX_MV) {
                last_mv = mv;
            }
            r = cn_wake_fp_step(&cfg, &st, valid, mv, (uint32_t)(hal_clock_ms() - t0));
            if (r != CN_WAKE_FP_AGAIN) {
                break;
            }
            vTaskDelay(pdMS_TO_TICKS(50));
        }
        if (have_first && rtc_ok) {
            /* MED-C: a voltage STEP between two fast-path samples (DC/DC on, charger on/off) resets the poll back-off,
             * confirmed or not. RTC only, no NVS: the fast path stays ADC-only. */
            cn_wbo_cfg_t wc = wbo_cfg();
            cn_wbo_t w = s_rtc.wbo;
            (void)cn_wbo_on_voltage(&wc, &w, first_mv);
            s_rtc.wbo = w;
            /* 2026-12-09f (review 09e B1'): the physical-wake rule. The latch "V12 was low since the last window" lives in RTC memory; this wake
             * is a rise only if the latch was set and the confirmed voltage is at the DC/DC level (cn_vrise.h). A low sample sets the latch. */
#if CONFIG_CARNAV_BLE_REPLACE_WAKE_S != 0
            bool latch = s_rtc.vlow != 0u;
            s_rise_wake = cn_vrise_wake_step(&latch, have_first, first_mv, last_mv, r == CN_WAKE_FP_WAKE);
            s_rtc.vlow = latch ? 1u : 0u;
#else
            (void)last_mv;      /* 2026-12-09g: the car-wake replace window is OFF (WAKE_S = 0): no latch arming, no rise, s_rise_wake stays false */
#endif
            rtc_seal();
        }
    }
    if (r == CN_WAKE_FP_WAKE) {
        if (hv_confirmed != NULL) {
            *hv_confirmed = true;
        }
        return true;
    }
    /* not (yet) a car: back to sleep, no logging, no NVS, pins stay held quiet */
    hold_quiet_pins();
    esp_sleep_disable_wakeup_source(ESP_SLEEP_WAKEUP_ALL);
    esp_sleep_enable_timer_wakeup(sleep_period_us(uv != 1u));
    esp_deep_sleep_start();
    for (;;) {
    }
#else
    return true;
#endif
}

/* ------------------------------------------------------------------ small persistent helpers for the pairing policy */

bool hal_is_power_on_reset(void)
{
    return esp_reset_reason() == ESP_RST_POWERON;
}

uint8_t hal_pc_counter_get(void)
{
    nvs_handle_t h;
    uint8_t v = 0;
    if (!s_nvs_ok || nvs_open("carnav", NVS_READONLY, &h) != ESP_OK) {
        return 0;
    }
    (void)nvs_get_u8(h, "pc", &v);
    nvs_close(h);
    return v;
}

void hal_pc_counter_set(uint8_t v)
{
    nvs_set_flag("pc", v);                              /* nvs_set_flag stores any u8 */
}

/* Round-3 M2 / WP3: LAST statement of the file, after every possible redefinition of the macro (a later #undef / #define, an
 * #include that redefines it): the real transmit is built, exactly as the one live call above. Disabling it the documented
 * way (PIN_VERIFICATION.md) changes this line back on purpose. scripts/check_hal_tx.sh requires this exact line to be the
 * last code of the file. */
_Static_assert(HAL_REAL_TX_BUILT == 1, "HAL_REAL_TX_BUILT must stay 1: the real CAN transmit is built (WP3)");
