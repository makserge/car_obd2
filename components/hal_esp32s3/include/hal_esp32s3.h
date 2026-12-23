/* SPDX-License-Identifier: Apache-2.0
 * ESP32-S3 implementation of the safety core's injected interfaces (cn_hal.h). */
#ifndef HAL_ESP32S3_H
#define HAL_ESP32S3_H

#include "cn_hal.h"
#include "cn_adapter_fsm.h"
#include "esp_err.h"

#ifdef __cplusplus
extern "C" {
#endif

/* MUST be the first thing app_main does: drives the transceiver silent pin (if the board has one) to SILENT. */
void hal_early_silent(void);
/* Clock, ADC, NVS, RTC state. Does not start the CAN controller (the FSM does through can_set_mode). */
#if defined(__has_include)
#if __has_include("sdkconfig.h")
#include "sdkconfig.h"                           /* CONFIG_CARNAV_WEB_UI must be seen identically by every user of this header */
#endif
#endif
#ifdef CONFIG_CARNAV_WEB_UI
/* The WiFi PHY library (esp_wifi libpp.a, hal_mac.o) exports its own `hal_init`: with the web UI built in the two collide at link time
 * ("multiple definition of hal_init"). Only the symbol is renamed (every source still says hal_init); no behaviour changes, and
 * without the option nothing is renamed. */
#define hal_init cn_hal_init
#endif
esp_err_t hal_init(void);
/* The real HAL. Mock builds take cn_mock_hal() and override only clock/event/sleep with the helpers below. */
const cn_hal_t *hal_get(void);

uint32_t hal_clock_ms(void);
void hal_event(cn_event_t ev, uint32_t arg);          /* event sink: log ring + log output + persistence */
void hal_boot_info(cn_boot_info_t *bi);               /* wake cause, reset reason, counters, latches */
/* 2026-12-10i: restart diagnosis. hal_reset_raw = esp_reset_reason() as the raw number (1 power-on, 3 software, 4 panic, 5 int WDT, 6 task WDT, 7 other WDT, 8 deep sleep, 9 brownout;
 * ESP-IDF esp_reset_reason_t); hal_note_sleep_why stores (RTC memory, survives deep sleep) why the core entered deep sleep; hal_take_sleep_why returns it once at boot and clears it
 * (0 = no deep sleep was entered before this boot). */
uint8_t hal_reset_raw(void);
void hal_note_sleep_why(uint32_t why);
uint32_t hal_take_sleep_why(void);
bool hal_adc_failed(void);                            /* last 12 V measurement failed (value reported as 0 to the core) */
bool hal_adc_read_v12(uint16_t *mv);                  /* error-reporting variant: false on failure, *mv untouched */
uint8_t hal_wake_is_can(void);                        /* 1 = CAN wake pin configured, 0 = timer/voltage poll wake */
void hal_deep_sleep(bool timer_wake);                 /* never returns */
bool hal_button_pressed(void);
void hal_set_owner_task(void *freertos_task_handle);   /* the single task that owns the safety core (H1) */
uint32_t hal_owner_violations(void);
/* 2026-12-10h: owner task only. on = true while a request is outstanding: a frame received then wakes the owner task (task notification
 * from the RX interrupt) so the ISO-TP flow control leaves at once. Returns true when a frame is already waiting (do not block). */
bool hal_rx_wake_arm(bool on);
/* HIGH-1 wake fast path. Call it FIRST in app_main (before hal_early_silent, hal_init, NVS, BLE, logging). On a timer
 * wake in voltage-poll mode it reads the 12 V ADC and goes back to deep sleep without returning unless the voltage
 * condition says the car is on; then it returns true with *hv_confirmed = true and the full boot continues. For every
 * other wake cause, and in mock builds, it returns true at once with *hv_confirmed = false. */
bool hal_wake_fast_path(bool *hv_confirmed);
/* 2026-12-09f (review 09e B1'): physical-wake rule for the BLE replace window (cn_vrise.h). True only when this boot's fast path was a timer wake
 * with the voltage confirmed AND a rise: V12 below CN_REPL_V_LOW_MV was seen since the last window, and the confirmed samples are >= CN_REPL_V_HIGH_MV
 * (14.0 V). A rest voltage of 13.2 V never qualifies. False in mock builds and for every other wake cause. */
bool hal_wake_rise_confirmed(void);
/* The latch behind it ("V12 was low since the last window"), RTC memory, survives deep sleep; the run-time edge in main.c keeps it in step. */
bool hal_vlow_latch_get(void);
void hal_vlow_latch_set(bool v);

/* pairing policy helpers (HIGH-3) */
bool hal_is_power_on_reset(void);          /* true only for a real power-on reset, not deep-sleep wake/WDT/brownout/sw */
uint8_t hal_pc_counter_get(void);          /* persistent power-cycle counter (NVS) */
void hal_pc_counter_set(uint8_t v);

/* OTA (OTA_DESIGN.md): the 64-byte fw-info record of THIS image (board, version, TX_BUILT = HAL_REAL_TX_BUILT, mock),
 * and the number of transmit / NORMAL-mode requests the hardware layer refused since boot (self-test: must stay 0). */
const uint8_t *hal_fw_info(void);
uint32_t hal_tx_refused_count(void);

typedef struct { uint32_t ms; uint8_t ev; uint32_t arg; uint16_t boot; } hal_log_entry_t;
size_t hal_log_count(void);
bool hal_log_get(size_t idx_from_oldest, hal_log_entry_t *out);
/* entries ever written to the debug log (absolute counter: the web UI tails it without printing or consuming anything) */
uint32_t hal_log_written(void);
/* debug log (cn_dlog.h): print at most max_lines pending entries on the console (owner task, about once per second) */
void hal_dlog_print(unsigned max_lines);

#ifdef __cplusplus
}
#endif
#endif
