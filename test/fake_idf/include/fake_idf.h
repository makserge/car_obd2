/* SPDX-License-Identifier: Apache-2.0
 * MED-A: thin FAKE ESP-IDF / FreeRTOS / NimBLE API, just enough to compile the production glue (hal_esp32s3.c,
 * ble_gatt.c, main.c) on the host and to RECORD what it does. Written from the public API shapes only (types, names,
 * argument order); no ESP-IDF or NimBLE source is copied. Every stub header in this directory includes this file.
 *
 * Recording: every call that touches the outside world (GPIO, TWAI, sleep, restart, NVS, BLE GAP/GATT, timers, tasks)
 * appends one text line to a call log (fake_calls), e.g. "gpio_set_level 6 1". Tests search that log for order and
 * count. Logging (ESP_LOGx) is captured separately, and a log call made while a critical section is held is counted as a
 * violation (it would assert on the target). Functions that never return on the target (esp_restart,
 * esp_deep_sleep_start) and the endless owner-task loop leave through longjmp to fake_jmp.
 *
 * This is test code: it is never on an ESP-IDF include path. */
#ifndef FAKE_IDF_H
#define FAKE_IDF_H

#include <setjmp.h>
#include <stdbool.h>
/* like the IDF headers, the fake ones make the Kconfig values visible (the test build puts a fake sdkconfig.h first) */
#include "sdkconfig.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

/* ================================================================== esp_err / attrs */
typedef int esp_err_t;
#define ESP_OK                        0
#define ESP_FAIL                      (-1)
#define ESP_ERR_NO_MEM                0x101
#define ESP_ERR_INVALID_ARG           0x102
#define ESP_ERR_INVALID_STATE         0x103
#define ESP_ERR_NOT_FOUND             0x105
#define ESP_ERR_NOT_SUPPORTED         0x106
#define ESP_ERR_NVS_NOT_FOUND         0x1102
#define ESP_ERR_NVS_NO_FREE_PAGES     0x110d
#define ESP_ERR_NVS_NEW_VERSION_FOUND 0x1110
const char *esp_err_to_name(esp_err_t e);
#define RTC_NOINIT_ATTR
#define IRAM_ATTR

/* ================================================================== log */
typedef enum { ESP_LOG_NONE, ESP_LOG_ERROR, ESP_LOG_WARN, ESP_LOG_INFO, ESP_LOG_DEBUG, ESP_LOG_VERBOSE } esp_log_level_t;
void fake_log(char level, const char *tag, const char *fmt, ...) __attribute__((format(printf, 3, 4)));
#define ESP_LOGE(tag, ...) fake_log('E', tag, __VA_ARGS__)
#define ESP_LOGW(tag, ...) fake_log('W', tag, __VA_ARGS__)
#define ESP_LOGI(tag, ...) fake_log('I', tag, __VA_ARGS__)
#define ESP_LOGD(tag, ...) fake_log('D', tag, __VA_ARGS__)
void esp_log_level_set(const char *tag, esp_log_level_t level);

/* ================================================================== FreeRTOS */
typedef struct { int owner; int count; } portMUX_TYPE;
#define portMUX_INITIALIZER_UNLOCKED { 0, 0 }
void fake_crit_enter(portMUX_TYPE *m);
void fake_crit_exit(portMUX_TYPE *m);
#define portENTER_CRITICAL(m) fake_crit_enter(m)
#define portEXIT_CRITICAL(m) fake_crit_exit(m)
typedef void *TaskHandle_t;
typedef uint32_t TickType_t;
typedef int BaseType_t;
typedef unsigned UBaseType_t;
#define pdMS_TO_TICKS(ms) ((TickType_t)(ms))
#define pdTRUE 1
#define pdFALSE 0
#define pdPASS 1
typedef void (*TaskFunction_t)(void *);
TaskHandle_t xTaskGetCurrentTaskHandle(void);
void vTaskDelay(TickType_t ticks);
TickType_t xTaskGetTickCount(void);
void vTaskDelayUntil(TickType_t *prev, TickType_t inc);
void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *hp);          /* 2026-12-10h: counted in fk.notify_gives */
uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks);        /* the fake never blocks and never reports a notification: 0 (timeout) */
BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out);
typedef struct fake_queue *QueueHandle_t;
QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item_size);
BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait);
BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t wait);

/* ================================================================== system, clock, sleep */
typedef enum {
    ESP_RST_UNKNOWN = 0, ESP_RST_POWERON, ESP_RST_EXT, ESP_RST_SW, ESP_RST_PANIC, ESP_RST_INT_WDT, ESP_RST_TASK_WDT,
    ESP_RST_WDT, ESP_RST_DEEPSLEEP, ESP_RST_BROWNOUT, ESP_RST_SDIO
} esp_reset_reason_t;
esp_reset_reason_t esp_reset_reason(void);
void esp_restart(void) __attribute__((noreturn));
int64_t esp_timer_get_time(void);
uint64_t esp_clk_rtc_time(void);
void esp_rom_delay_us(uint32_t us);
uint32_t esp_random(void);
typedef enum { ESP_MAC_WIFI_STA = 0, ESP_MAC_WIFI_SOFTAP, ESP_MAC_BT } esp_mac_type_t;
esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type);
esp_err_t esp_task_wdt_add(TaskHandle_t t);
esp_err_t esp_task_wdt_reset(void);

typedef enum {
    ESP_SLEEP_WAKEUP_UNDEFINED = 0, ESP_SLEEP_WAKEUP_ALL, ESP_SLEEP_WAKEUP_EXT0, ESP_SLEEP_WAKEUP_EXT1,
    ESP_SLEEP_WAKEUP_TIMER
} esp_sleep_source_t;
typedef esp_sleep_source_t esp_sleep_wakeup_cause_t;
typedef enum { ESP_EXT1_WAKEUP_ANY_LOW = 0, ESP_EXT1_WAKEUP_ANY_HIGH = 1 } esp_sleep_ext1_wakeup_mode_t;
esp_sleep_wakeup_cause_t esp_sleep_get_wakeup_cause(void);
esp_err_t esp_sleep_disable_wakeup_source(esp_sleep_source_t s);
esp_err_t esp_sleep_enable_ext1_wakeup_io(uint64_t mask, esp_sleep_ext1_wakeup_mode_t mode);
esp_err_t esp_sleep_enable_timer_wakeup(uint64_t us);
void esp_deep_sleep_start(void) __attribute__((noreturn));

typedef struct fake_timer *esp_timer_handle_t;
typedef void (*esp_timer_cb_t)(void *arg);
typedef enum { ESP_TIMER_TASK = 0, ESP_TIMER_ISR } esp_timer_dispatch_t;
typedef struct {
    esp_timer_cb_t callback;
    void *arg;
    esp_timer_dispatch_t dispatch_method;
    const char *name;
    bool skip_unhandled_events;
} esp_timer_create_args_t;
esp_err_t esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *out);
esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us);
esp_err_t esp_timer_stop(esp_timer_handle_t t);

/* ================================================================== GPIO */
typedef int gpio_num_t;
typedef enum { GPIO_MODE_DISABLE = 0, GPIO_MODE_INPUT = 1, GPIO_MODE_OUTPUT = 2, GPIO_MODE_INPUT_OUTPUT = 3 } gpio_mode_t;
typedef enum { GPIO_PULLUP_DISABLE = 0, GPIO_PULLUP_ENABLE = 1 } gpio_pullup_t;
typedef enum { GPIO_PULLDOWN_DISABLE = 0, GPIO_PULLDOWN_ENABLE = 1 } gpio_pulldown_t;
typedef enum { GPIO_INTR_DISABLE = 0 } gpio_int_type_t;
typedef enum { GPIO_PULLUP_ONLY = 0, GPIO_PULLDOWN_ONLY, GPIO_PULLUP_PULLDOWN, GPIO_FLOATING } gpio_pull_mode_t;
#define UART_PIN_NO_CHANGE (-1)
esp_err_t uart_set_pin(int uart_num, int tx, int rx, int rts, int cts);
typedef struct {
    uint64_t pin_bit_mask;
    gpio_mode_t mode;
    gpio_pullup_t pull_up_en;
    gpio_pulldown_t pull_down_en;
    gpio_int_type_t intr_type;
} gpio_config_t;
esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level);
esp_err_t gpio_set_direction(gpio_num_t pin, gpio_mode_t mode);
esp_err_t gpio_hold_en(gpio_num_t pin);
esp_err_t gpio_hold_dis(gpio_num_t pin);
void gpio_deep_sleep_hold_en(void);
esp_err_t gpio_reset_pin(gpio_num_t pin);
int gpio_get_level(gpio_num_t pin);
esp_err_t gpio_config(const gpio_config_t *c);

/* ================================================================== ADC */
typedef enum { ADC_UNIT_1 = 0, ADC_UNIT_2 = 1 } adc_unit_t;
typedef int adc_channel_t;
typedef enum { ADC_ATTEN_DB_0 = 0, ADC_ATTEN_DB_2_5, ADC_ATTEN_DB_6, ADC_ATTEN_DB_12 } adc_atten_t;
typedef enum { ADC_BITWIDTH_DEFAULT = 0, ADC_BITWIDTH_12 = 12 } adc_bitwidth_t;
typedef struct fake_adc_unit *adc_oneshot_unit_handle_t;
typedef struct fake_adc_cali *adc_cali_handle_t;
typedef struct { adc_unit_t unit_id; int clk_src; int ulp_mode; } adc_oneshot_unit_init_cfg_t;
typedef struct { adc_atten_t atten; adc_bitwidth_t bitwidth; } adc_oneshot_chan_cfg_t;
typedef struct { adc_unit_t unit_id; adc_channel_t chan; adc_atten_t atten; adc_bitwidth_t bitwidth; } adc_cali_curve_fitting_config_t;
esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *c, adc_oneshot_unit_handle_t *out);
esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t h, adc_channel_t ch, const adc_oneshot_chan_cfg_t *c);
esp_err_t adc_cali_create_scheme_curve_fitting(const adc_cali_curve_fitting_config_t *c, adc_cali_handle_t *out);
esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t h, adc_channel_t ch, int *raw);
esp_err_t adc_cali_raw_to_voltage(adc_cali_handle_t h, int raw, int *mv);

/* ================================================================== NVS */
typedef uint32_t nvs_handle_t;
typedef enum { NVS_READONLY = 0, NVS_READWRITE = 1 } nvs_open_mode_t;
esp_err_t nvs_flash_init(void);
esp_err_t nvs_flash_erase(void);
esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out);
esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out);
esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v);
esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out);
esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v);
esp_err_t nvs_commit(nvs_handle_t h);
void nvs_close(nvs_handle_t h);

/* ================================================================== TWAI (IDF 5.5 node API shapes) */
typedef struct fake_twai_node *twai_node_handle_t;
typedef struct {
    uint32_t id : 29;
    uint32_t dlc : 4;
    uint32_t ide : 1;
    uint32_t rtr : 1;
    uint32_t fdf : 1;
    uint32_t brs : 1;
    uint32_t esi : 1;
    uint64_t timestamp;
} twai_frame_header_t;
typedef struct {
    twai_frame_header_t header;
    uint8_t *buffer;
    size_t buffer_len;
} twai_frame_t;
typedef enum { TWAI_ERROR_ACTIVE, TWAI_ERROR_WARNING, TWAI_ERROR_PASSIVE, TWAI_ERROR_BUS_OFF } twai_error_state_t;
typedef struct { int dummy; } twai_rx_done_event_data_t;
typedef struct { const twai_frame_t *done_tx_frame; bool is_tx_success; } twai_tx_done_event_data_t;
typedef struct { uint32_t err_flags; } twai_error_event_data_t;
typedef struct { twai_error_state_t old_sta; twai_error_state_t new_sta; } twai_state_change_event_data_t;
typedef struct {
    bool (*on_tx_done)(twai_node_handle_t h, const twai_tx_done_event_data_t *e, void *u);
    bool (*on_rx_done)(twai_node_handle_t h, const twai_rx_done_event_data_t *e, void *u);
    bool (*on_state_change)(twai_node_handle_t h, const twai_state_change_event_data_t *e, void *u);
    bool (*on_error)(twai_node_handle_t h, const twai_error_event_data_t *e, void *u);
} twai_event_callbacks_t;
typedef struct { twai_error_state_t state; uint16_t tx_error_count; uint16_t rx_error_count; } twai_node_status_t;
typedef struct { uint32_t bus_err_num; } twai_node_record_t;
typedef struct {
    struct { gpio_num_t tx; gpio_num_t rx; gpio_num_t quanta_clk_out; gpio_num_t bus_off_indicator; } io_cfg;
    int clk_src;
    struct { uint32_t bitrate; uint16_t sp_permill; uint16_t ssp_permill; } bit_timing;
    struct { uint32_t bitrate; uint16_t sp_permill; uint16_t ssp_permill; } data_timing;
    int8_t fail_retry_cnt;
    uint32_t tx_queue_depth;
    int intr_priority;
    struct {
        uint32_t enable_self_test : 1;
        uint32_t enable_loopback : 1;
        uint32_t enable_listen_only : 1;
        uint32_t no_receive_rtr : 1;
    } flags;
} twai_onchip_node_config_t;
esp_err_t twai_new_node_onchip(const twai_onchip_node_config_t *c, twai_node_handle_t *out);
esp_err_t twai_node_register_event_callbacks(twai_node_handle_t h, const twai_event_callbacks_t *cb, void *user);
esp_err_t twai_node_enable(twai_node_handle_t h);
esp_err_t twai_node_disable(twai_node_handle_t h);
esp_err_t twai_node_delete(twai_node_handle_t h);
esp_err_t twai_node_receive_from_isr(twai_node_handle_t h, twai_frame_t *f);
esp_err_t twai_node_get_info(twai_node_handle_t h, twai_node_status_t *st, twai_node_record_t *rec);
/* Declared (the real API has it) and RECORDED: the tests assert that nothing ever calls it. */
esp_err_t twai_node_transmit(twai_node_handle_t h, const twai_frame_t *f, int timeout_ms);
#define TWAI_LL_GET_HW(n) ((void *)0)
#define TWAI_LL_STATUS_DOS (1u << 1)
#define TWAI_LL_STATUS_MS  (1u << 8)
uint32_t twai_ll_get_status(void *hw);

/* ================================================================== NimBLE (host API shapes) */
typedef struct { uint8_t type; } ble_uuid_t;
typedef struct { ble_uuid_t u; uint8_t value[16]; } ble_uuid128_t;
#define BLE_UUID_TYPE_128 128
#define BLE_UUID128_INIT(...) { .u = { .type = BLE_UUID_TYPE_128 }, .value = { __VA_ARGS__ } }
typedef struct { uint8_t type; uint8_t val[6]; } ble_addr_t;
int ble_addr_cmp(const ble_addr_t *a, const ble_addr_t *b);

#define BLE_HS_CONN_HANDLE_NONE 0xffff
#define BLE_HS_FOREVER INT32_MAX
#define BLE_HS_EALREADY 2
#define BLE_HS_ENOTCONN 7
#define BLE_HS_ETIMEOUT 13
#define BLE_HS_ENOENT 5          /* as NimBLE ble_hs.h (stale-key ENC_CHANGE, ble_gatt.c 2026-12-03) */
#define BLE_HS_ENOMEM 6
#define BLE_ERR_AUTH_FAIL 0x05
#define BLE_ERR_REM_USER_CONN_TERM 0x13
#define BLE_ATT_ERR_INSUFFICIENT_AUTHEN 0x05
#define BLE_ATT_ERR_UNLIKELY 0x0e
#define BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN 0x0d
#define BLE_ATT_ERR_INSUFFICIENT_RES 0x11

#define BLE_GATT_CHR_F_READ 0x0002
#define BLE_GATT_CHR_F_WRITE_NO_RSP 0x0004
#define BLE_GATT_CHR_F_WRITE 0x0008
#define BLE_GATT_CHR_F_NOTIFY 0x0010
#define BLE_GATT_CHR_F_READ_ENC 0x0200
#define BLE_GATT_CHR_F_READ_AUTHEN 0x0400
#define BLE_GATT_CHR_F_WRITE_ENC 0x1000
#define BLE_GATT_CHR_F_WRITE_AUTHEN 0x2000
#define BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC 0x4000
#define BLE_GATT_CHR_F_NOTIFY_INDICATE_AUTHEN 0x8000
#define BLE_GATT_ACCESS_OP_READ_CHR 0
#define BLE_GATT_ACCESS_OP_WRITE_CHR 1
#define BLE_GATT_SVC_TYPE_PRIMARY 1

struct os_mbuf { uint8_t data[512]; uint16_t len; };
#define OS_MBUF_PKTLEN(om) ((om)->len)
int os_mbuf_append(struct os_mbuf *om, const void *data, uint16_t len);
struct os_mbuf *ble_hs_mbuf_from_flat(const void *buf, uint16_t len);
int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *flat, uint16_t max_len, uint16_t *out_len);

struct ble_gatt_access_ctxt { uint8_t op; struct os_mbuf *om; };
typedef int ble_gatt_access_fn(uint16_t conn_handle, uint16_t attr_handle, struct ble_gatt_access_ctxt *ctxt, void *arg);
struct ble_gatt_chr_def {
    const ble_uuid_t *uuid;
    ble_gatt_access_fn *access_cb;
    void *arg;
    void *descriptors;
    uint16_t flags;
    uint8_t min_key_size;
    uint16_t *val_handle;
};
struct ble_gatt_svc_def {
    uint8_t type;
    const ble_uuid_t *uuid;
    const struct ble_gatt_svc_def **includes;
    const struct ble_gatt_chr_def *characteristics;
};
int ble_gatts_count_cfg(const struct ble_gatt_svc_def *defs);
int ble_gatts_add_svcs(const struct ble_gatt_svc_def *defs);
int ble_gatts_notify_custom(uint16_t conn, uint16_t attr, struct os_mbuf *om);

struct ble_gap_sec_state {
    unsigned encrypted : 1;
    unsigned authenticated : 1;
    unsigned bonded : 1;
    unsigned key_size : 5;
};
struct ble_gap_conn_desc {
    struct ble_gap_sec_state sec_state;
    ble_addr_t our_id_addr, peer_id_addr, our_ota_addr, peer_ota_addr;
    uint16_t conn_handle;
    uint16_t conn_itvl, conn_latency, supervision_timeout;
};
struct ble_gap_upd_params { uint16_t itvl_min, itvl_max, latency, supervision_timeout, min_ce_len, max_ce_len; };
#define BLE_GAP_CONN_ITVL_MS(t) ((t) * 1000 / 1250)
#define BLE_GAP_ADV_ITVL_MS(t) ((t) * 1000 / 625)
struct ble_gap_adv_params {
    uint8_t conn_mode, disc_mode;
    uint16_t itvl_min, itvl_max;
    uint8_t channel_map, filter_policy, high_duty_cycle;
};
#define BLE_GAP_CONN_MODE_UND 2
#define BLE_GAP_DISC_MODE_GEN 2
#define BLE_HCI_ADV_FILT_NONE 0
#define BLE_HCI_ADV_FILT_CONN 2
struct ble_hs_adv_fields {
    uint8_t flags;
    ble_uuid128_t *uuids128;
    uint8_t num_uuids128;
    unsigned uuids128_is_complete : 1;
    const uint8_t *name;
    uint8_t name_len;
    unsigned name_is_complete : 1;
    const uint8_t *mfg_data;   /* scan response manufacturer data (ble_gatt.c 2026-12-03) */
    uint8_t mfg_data_len;
};
#define BLE_HS_ADV_F_DISC_GEN 0x02
#define BLE_HS_ADV_F_BREDR_UNSUP 0x04

struct ble_gap_passkey_params { uint8_t action; uint32_t numcmp; };
struct ble_sm_io {
    uint8_t action;
    union { uint32_t passkey; uint8_t oob[16]; uint8_t numcmp_accept; };
};
#define BLE_SM_IOACT_DISP 3

#define BLE_GAP_EVENT_CONNECT 0
#define BLE_GAP_EVENT_DISCONNECT 1
#define BLE_GAP_EVENT_CONN_UPDATE 3
#define BLE_GAP_EVENT_ADV_COMPLETE 9
#define BLE_GAP_EVENT_ENC_CHANGE 10
#define BLE_GAP_EVENT_PASSKEY_ACTION 11
#define BLE_GAP_EVENT_SUBSCRIBE 14
#define BLE_GAP_EVENT_MTU 15
#define BLE_GAP_EVENT_REPEAT_PAIRING 17
#define BLE_GAP_REPEAT_PAIRING_RETRY 1      /* as the NimBLE header (ble_gap.h) */
#define BLE_GAP_REPEAT_PAIRING_IGNORE 2
struct ble_gap_event {
    uint8_t type;
    union {
        struct { int status; uint16_t conn_handle; } connect;
        struct { int reason; struct ble_gap_conn_desc conn; } disconnect;
        struct { int status; uint16_t conn_handle; } enc_change;
        struct { int status; uint16_t conn_handle; } conn_update;
        struct { struct ble_gap_passkey_params params; uint16_t conn_handle; } passkey;
        struct { uint16_t conn_handle; uint16_t channel_id; uint16_t value; } mtu;
        struct { uint16_t conn_handle; uint16_t attr_handle; uint8_t reason; uint8_t prev_notify : 1; uint8_t cur_notify : 1; } subscribe;
        struct { int reason; } adv_complete;
        struct { uint16_t conn_handle; } repeat_pairing;
    };
};
typedef int ble_gap_event_fn(struct ble_gap_event *event, void *arg);
int ble_gap_adv_set_fields(const struct ble_hs_adv_fields *f);
int ble_gap_adv_rsp_set_fields(const struct ble_hs_adv_fields *f);
int ble_gap_adv_start(uint8_t own_addr_type, const ble_addr_t *direct, int32_t duration_ms,
                      const struct ble_gap_adv_params *p, ble_gap_event_fn *cb, void *arg);
int ble_gap_adv_stop(void);
int ble_gap_terminate(uint16_t conn, uint8_t reason);
int ble_gap_wl_set(const ble_addr_t *addrs, uint8_t count);
int ble_gap_update_params(uint16_t conn, const struct ble_gap_upd_params *p);
int ble_gap_conn_find(uint16_t conn, struct ble_gap_conn_desc *out);
int ble_sm_inject_io(uint16_t conn, struct ble_sm_io *io);
int ble_hs_util_ensure_addr(int prefer_random);
int ble_hs_id_infer_auto(int privacy, uint8_t *out_addr_type);
#define BLE_STORE_OBJ_TYPE_OUR_SEC 1
#define BLE_STORE_OBJ_TYPE_PEER_SEC 2
int ble_store_util_bonded_peers(ble_addr_t *out, int *out_num, int max);
int ble_store_clear(void);
int ble_store_util_count(int type, int *out_count);
int ble_store_util_delete_peer(const ble_addr_t *peer);
void ble_store_config_init(void);
struct ble_store_status_event { int event_code; };
#define BLE_STORE_EVENT_OVERFLOW 1
#define BLE_STORE_EVENT_FULL 2
typedef int ble_store_status_fn(struct ble_store_status_event *event, void *arg);
#define BLE_HS_IO_DISPLAY_ONLY 0
#define BLE_HS_IO_NO_INPUT_OUTPUT 3
#define BLE_SM_PAIR_KEY_DIST_ENC 0x01
#define BLE_SM_PAIR_KEY_DIST_ID 0x02
struct ble_hs_cfg {
    void (*reset_cb)(int reason);
    void (*sync_cb)(void);
    ble_store_status_fn *store_status_cb;
    unsigned sm_bonding : 1;
    unsigned sm_mitm : 1;
    unsigned sm_sc : 1;
    unsigned sm_sc_only : 1;
    uint8_t sm_io_cap;
    uint8_t sm_our_key_dist;
    uint8_t sm_their_key_dist;
};
extern struct ble_hs_cfg ble_hs_cfg;
esp_err_t nimble_port_init(void);
void nimble_port_run(void);
void nimble_port_freertos_init(TaskFunction_t host_task);
void nimble_port_freertos_deinit(void);
void ble_svc_gap_init(void);
void ble_svc_gatt_init(void);
void ble_svc_gatt_changed(uint16_t start_handle, uint16_t end_handle);
int ble_svc_gap_device_name_set(const char *name);
int ble_att_set_preferred_mtu(uint16_t mtu);

/* ================================================================== the recorder / fake world (fake_idf.c) */
#define FAKE_MAX_CALLS 20000
#define FAKE_CALL_LEN 72
#define FAKE_MAX_LOGS 4000
#define FAKE_LOG_LEN 160
#define FAKE_MAX_TIMERS 8
#define FAKE_MAX_BONDS 4

typedef struct {
    esp_timer_cb_t cb;
    void *arg;
    char name[24];
    bool armed;
    uint64_t due_us;
} fake_timer_t;

typedef struct {
    /* world */
    int64_t now_us;
    esp_reset_reason_t reset_reason;
    esp_sleep_wakeup_cause_t wake_cause;
    int adc_pin_mv;               /* value the calibrated ADC returns (pin side, mV) */
    bool adc_fail;                /* adc_oneshot_read fails */
    bool nvs_init_fail;
    /* TWAI */
    int nodes_created, nodes_alive;
    twai_onchip_node_config_t last_cfg;
    twai_event_callbacks_t cbs;
    void *cb_user;
    twai_node_handle_t node;
    uint32_t rx_pending;          /* frames the "controller" has latched for the next receive_from_isr calls */
    uint32_t rx_calls;            /* twai_node_receive_from_isr calls */
    uint32_t tx_calls;            /* twai_node_transmit calls: MUST stay 0 */
    uint32_t ll_status;
    twai_error_state_t twai_state; /* what twai_node_get_info reports (0 = error active) */
    uint16_t twai_tec, twai_rec;
    /* timers, tasks */
    fake_timer_t timers[FAKE_MAX_TIMERS];
    int n_timers;
    TaskFunction_t task_fn;
    void *task_arg;
    TaskFunction_t host_task;
    esp_err_t wdt_add_err;        /* result of esp_task_wdt_add (0 = ESP_OK) */
    int loop_budget;              /* vTaskDelayUntil iterations left before longjmp(2) */
    uint32_t notify_gives;        /* 2026-12-10h: vTaskNotifyGiveFromISR calls (the HAL RX wake) */
    void (*tick_hook)(void);      /* called once per owner-loop iteration (inject frames, events) */
    /* critical sections, logs */
    int crit_depth;
    uint32_t log_in_crit;         /* log calls inside a critical section (target would assert): MUST stay 0 */
    uint32_t crit_unbalanced;
    /* BLE */
    ble_addr_t bonds[FAKE_MAX_BONDS];
    int n_bonds;
    int store_clear_rc;           /* != 0: ble_store_clear fails and leaves the bonds */
    bool store_clear_partial;     /* 2026-12-09f: with store_clear_rc != 0 the failing ble_store_clear still removes the FIRST bond (a partial wipe) */
    int orphan_peers;             /* peer-key records without an our-key record (a half-written pairing); ble_store_clear removes them */
    int bonded_rc;                /* != 0: ble_store_util_bonded_peers fails */
    int count_rc;                 /* != 0: ble_store_util_count fails */
    bool delete_fail_set;         /* ble_store_util_delete_peer of delete_fail_peer fails (returns 9, the record stays) */
    ble_addr_t delete_fail_peer;
    int delete_partial_calls;     /* 2026-12-09f: the next N delete_peer calls for delete_partial_peer remove the bond record (OUR_SEC goes first in NimBLE) and STILL return 9 (a later record failed) */
    ble_addr_t delete_partial_peer;
    bool delete_partial_on;       /* the partial mode is armed for delete_partial_peer; deleting an ABSENT record then returns 0, like NimBLE (delete_all of nothing is success) */
    ble_addr_t last_deleted;      /* the last peer given to ble_store_util_delete_peer */
    int max_bonds;                /* glue helper glue_ble_pair: how many bonds the fake store holds (NimBLE CONFIG_BT_NIMBLE_MAX_BONDS; 0 = 2) */
    uint8_t rsp_mfg[16];          /* manufacturer data of the last scan response set by ble_gap_adv_rsp_set_fields */
    uint8_t rsp_mfg_len;
    struct ble_gap_conn_desc conn_desc;
    bool conn_found;
    const struct ble_gatt_svc_def *svcs;
    int adv_starts, adv_stops;
    uint8_t last_adv_filter;
    int wl_sets;
    uint8_t wl_count;
    int terminates;
    uint8_t last_term_reason;
    int notifies;
    uint16_t last_notify_attr;
    uint16_t last_notify_len;
    bool notify_in_crit;
    int crit_at_link_report;      /* set by tests: crit depth seen inside the on_link callback */
    /* exits */
    jmp_buf *jmp;                 /* where esp_restart / esp_deep_sleep_start / the loop budget end jump to */
    int restarts, deep_sleeps;
    uint64_t sleep_timer_us;
    /* OTA (esp_ota_ops.h): slot 0 = factory, 1 = ota_0, 2 = ota_1 */
    int ota_running;              /* partition index the app runs from */
    bool ota_pending;             /* the running image is PENDING_VERIFY */
    bool ota_mark_invalid_fails;  /* esp_ota_mark_app_invalid_rollback fails (no previous image to roll back to) */
    int ota_begin_calls, ota_end_calls, ota_abort_calls, ota_set_boot_calls, ota_valid_calls, ota_invalid_calls;
    int ota_set_boot_target;      /* partition index given to esp_ota_set_boot_partition, -1 none */
    uint32_t ota_written;
    int ota_end_rc;               /* != 0: esp_ota_end reports an invalid image */
} fake_world_t;

extern fake_world_t fk;
extern char fake_calls[FAKE_MAX_CALLS][FAKE_CALL_LEN];
extern int fake_ncalls;
extern char fake_logs[FAKE_MAX_LOGS][FAKE_LOG_LEN];
extern int fake_nlogs;

void fake_reset_world(void);            /* clears the world, the call log and the log capture (not the NVS store) */
void fake_clear_calls(void);
void fake_nvs_wipe(void);
void fake_nvs_set(const char *ns, const char *key, uint32_t v);
bool fake_nvs_get(const char *ns, const char *key, uint32_t *v);
void fake_rec(const char *fmt, ...) __attribute__((format(printf, 1, 2)));
int fake_find(int from, const char *prefix);       /* first call index >= from starting with prefix, -1 if none */
int fake_find_last(const char *prefix);
int fake_count(const char *prefix);                /* calls starting with prefix */
int fake_log_count(const char *substr);            /* captured log lines containing substr */
void fake_advance_ms(uint32_t ms);                 /* moves the clock and fires due one-shot timers */
fake_timer_t *fake_timer(const char *name);
bool fake_timer_fire(const char *name);            /* runs the callback of an armed timer now */

/* ---- esp_ota_ops.h / esp_partition.h (OTA glue) ---- */
typedef struct { int index; uint32_t size; const char *label; } esp_partition_t;
typedef uint32_t esp_ota_handle_t;
typedef enum { ESP_OTA_IMG_NEW = 0, ESP_OTA_IMG_PENDING_VERIFY = 1, ESP_OTA_IMG_VALID = 2, ESP_OTA_IMG_INVALID = 3,
               ESP_OTA_IMG_ABORTED = 4, ESP_OTA_IMG_UNDEFINED = -1 } esp_ota_img_states_t;
#define OTA_WITH_SEQUENTIAL_WRITES 0xfffffffeu
const esp_partition_t *esp_ota_get_running_partition(void);
const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *start);
esp_err_t esp_ota_get_state_partition(const esp_partition_t *p, esp_ota_img_states_t *st);
esp_err_t esp_ota_begin(const esp_partition_t *p, size_t image_size, esp_ota_handle_t *out);
esp_err_t esp_ota_write(esp_ota_handle_t h, const void *data, size_t size);
esp_err_t esp_ota_end(esp_ota_handle_t h);
esp_err_t esp_ota_abort(esp_ota_handle_t h);
esp_err_t esp_ota_set_boot_partition(const esp_partition_t *p);
esp_err_t esp_ota_mark_app_valid_cancel_rollback(void);
esp_err_t esp_ota_mark_app_invalid_rollback_and_reboot(void);
esp_err_t esp_ota_mark_app_invalid_rollback(void);


/* ---- adapter web UI glue (main/ota_web.c): declarations only, enough to type-check the file on the host. They follow the
 * ESP-IDF 5.5 signatures but are NOT the real headers: the real compile (idf.py) is what proves the API use. ---- */
#include <stdarg.h>
#include <sys/types.h>
typedef int (*vprintf_like_t)(const char *fmt, va_list ap);
vprintf_like_t esp_log_set_vprintf(vprintf_like_t func);
esp_log_level_t esp_log_level_get(const char *tag);
void esp_fill_random(void *buf, size_t len);
BaseType_t xPortInIsrContext(void);
#define portMAX_DELAY 0xFFFFFFFFu
typedef struct fake_sem *SemaphoreHandle_t;
SemaphoreHandle_t xSemaphoreCreateMutex(void);
BaseType_t xSemaphoreTake(SemaphoreHandle_t s, TickType_t wait);
BaseType_t xSemaphoreGive(SemaphoreHandle_t s);
#define MALLOC_CAP_INTERNAL 0x800u
size_t heap_caps_get_free_size(uint32_t caps);
esp_err_t esp_event_loop_create_default(void);
typedef struct esp_netif_obj esp_netif_t;
esp_err_t esp_netif_init(void);
esp_netif_t *esp_netif_create_default_wifi_ap(void);
void esp_netif_destroy_default_wifi(void *esp_netif);
typedef struct { int dummy[8]; } wifi_init_config_t;
#define WIFI_INIT_CONFIG_DEFAULT() { { 0 } }
typedef enum { WIFI_MODE_NULL = 0, WIFI_MODE_STA, WIFI_MODE_AP, WIFI_MODE_APSTA } wifi_mode_t;
typedef enum { WIFI_IF_STA = 0, WIFI_IF_AP = 1 } wifi_interface_t;
typedef enum { WIFI_STORAGE_FLASH, WIFI_STORAGE_RAM } wifi_storage_t;
typedef enum { WIFI_AUTH_OPEN = 0, WIFI_AUTH_WPA_PSK = 2, WIFI_AUTH_WPA2_PSK = 3 } wifi_auth_mode_t;
typedef enum { WIFI_CIPHER_TYPE_NONE = 0, WIFI_CIPHER_TYPE_CCMP = 3 } wifi_cipher_type_t;
typedef struct {
    uint8_t ssid[32];
    uint8_t password[64];
    uint8_t ssid_len;
    uint8_t channel;
    wifi_auth_mode_t authmode;
    uint8_t ssid_hidden;
    uint8_t max_connection;
    uint16_t beacon_interval;
    wifi_cipher_type_t pairwise_cipher;
} wifi_ap_config_t;
typedef union { wifi_ap_config_t ap; } wifi_config_t;
esp_err_t esp_wifi_init(const wifi_init_config_t *cfg);
esp_err_t esp_wifi_deinit(void);
esp_err_t esp_wifi_set_storage(wifi_storage_t s);
esp_err_t esp_wifi_set_mode(wifi_mode_t m);
esp_err_t esp_wifi_set_config(wifi_interface_t i, wifi_config_t *c);
esp_err_t esp_wifi_start(void);
esp_err_t esp_wifi_stop(void);
typedef void *httpd_handle_t;
typedef enum { HTTP_GET = 1, HTTP_POST = 3, HTTP_PUT = 4 } httpd_method_t;
typedef struct httpd_req { httpd_handle_t handle; int method; char uri[512]; size_t content_len; void *user_ctx; } httpd_req_t;
typedef bool (*httpd_uri_match_func_t)(const char *reference_uri, const char *uri_to_match, size_t match_upto);
typedef struct {
    uint16_t server_port, ctrl_port;
    size_t stack_size;
    unsigned task_priority;
    uint16_t max_open_sockets, max_uri_handlers, max_resp_headers;
    bool lru_purge_enable;
    uint16_t recv_wait_timeout, send_wait_timeout;
    httpd_uri_match_func_t uri_match_fn;
} httpd_config_t;
#define HTTPD_DEFAULT_CONFIG() { 80, 32768, 4096, 5, 7, 8, 8, false, 5, 5, 0 }
typedef struct { const char *uri; httpd_method_t method; esp_err_t (*handler)(httpd_req_t *r); void *user_ctx; } httpd_uri_t;
#define HTTPD_SOCK_ERR_TIMEOUT (-3)
#define ESP_ERR_HTTPD_RESULT_TRUNC 0xb004
bool httpd_uri_match_wildcard(const char *reference_uri, const char *uri_to_match, size_t match_upto);
esp_err_t httpd_start(httpd_handle_t *handle, const httpd_config_t *config);
esp_err_t httpd_stop(httpd_handle_t handle);
esp_err_t httpd_register_uri_handler(httpd_handle_t handle, const httpd_uri_t *uri_handler);
esp_err_t httpd_resp_set_hdr(httpd_req_t *r, const char *field, const char *value);
esp_err_t httpd_resp_set_status(httpd_req_t *r, const char *status);
esp_err_t httpd_resp_set_type(httpd_req_t *r, const char *type);
esp_err_t httpd_resp_send(httpd_req_t *r, const char *buf, ssize_t buf_len);
int httpd_req_recv(httpd_req_t *r, char *buf, size_t buf_len);
esp_err_t httpd_req_get_hdr_value_str(httpd_req_t *r, const char *field, char *val, size_t val_size);
#endif
