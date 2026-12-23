/* SPDX-License-Identifier: Apache-2.0
 * Recording fake of the ESP-IDF / FreeRTOS / NimBLE calls used by the glue (see include/fake_idf.h). Host test only. */
#define _POSIX_C_SOURCE 200809L
#include "fake_idf.h"

#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>

fake_world_t fk;
char fake_calls[FAKE_MAX_CALLS][FAKE_CALL_LEN];
int fake_ncalls;
char fake_logs[FAKE_MAX_LOGS][FAKE_LOG_LEN];
int fake_nlogs;
struct ble_hs_cfg ble_hs_cfg;

/* ------------------------------------------------------------------ recorder */

void fake_rec(const char *fmt, ...)
{
    if (fake_ncalls >= FAKE_MAX_CALLS) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(fake_calls[fake_ncalls], FAKE_CALL_LEN, fmt, ap);
    va_end(ap);
    fake_ncalls++;
}

static bool starts(const char *s, const char *p)
{
    return strncmp(s, p, strlen(p)) == 0;
}

int fake_find(int from, const char *prefix)
{
    for (int i = from < 0 ? 0 : from; i < fake_ncalls; i++) {
        if (starts(fake_calls[i], prefix)) {
            return i;
        }
    }
    return -1;
}

int fake_find_last(const char *prefix)
{
    for (int i = fake_ncalls - 1; i >= 0; i--) {
        if (starts(fake_calls[i], prefix)) {
            return i;
        }
    }
    return -1;
}

int fake_count(const char *prefix)
{
    int n = 0;
    for (int i = 0; i < fake_ncalls; i++) {
        if (starts(fake_calls[i], prefix)) {
            n++;
        }
    }
    return n;
}

int fake_log_count(const char *substr)
{
    int n = 0;
    for (int i = 0; i < fake_nlogs; i++) {
        if (strstr(fake_logs[i], substr) != NULL) {
            n++;
        }
    }
    return n;
}

void fake_clear_calls(void)
{
    fake_ncalls = 0;
    fake_nlogs = 0;
}

/* ------------------------------------------------------------------ NVS store (survives fake_reset_world, like flash) */

#define NVS_N 32
static struct { char ns[16]; char key[16]; uint32_t v; bool used; } s_nvs[NVS_N];
static bool s_nvs_ready;

void fake_nvs_wipe(void)
{
    memset(s_nvs, 0, sizeof s_nvs);
}

void fake_nvs_set(const char *ns, const char *key, uint32_t v)
{
    int free_i = -1;
    for (int i = 0; i < NVS_N; i++) {
        if (s_nvs[i].used && strcmp(s_nvs[i].ns, ns) == 0 && strcmp(s_nvs[i].key, key) == 0) {
            s_nvs[i].v = v;
            return;
        }
        if (!s_nvs[i].used && free_i < 0) {
            free_i = i;
        }
    }
    if (free_i >= 0) {
        s_nvs[free_i].used = true;
        (void)snprintf(s_nvs[free_i].ns, sizeof s_nvs[free_i].ns, "%s", ns);
        (void)snprintf(s_nvs[free_i].key, sizeof s_nvs[free_i].key, "%s", key);
        s_nvs[free_i].v = v;
    }
}

bool fake_nvs_get(const char *ns, const char *key, uint32_t *v)
{
    for (int i = 0; i < NVS_N; i++) {
        if (s_nvs[i].used && strcmp(s_nvs[i].ns, ns) == 0 && strcmp(s_nvs[i].key, key) == 0) {
            *v = s_nvs[i].v;
            return true;
        }
    }
    return false;
}

static char s_nvs_open_ns[8][16];

/* ------------------------------------------------------------------ world */

void fake_reset_world(void)
{
    memset(&fk, 0, sizeof fk);
    fk.now_us = 5000000;                    /* 5 s after "boot" */
    fk.reset_reason = ESP_RST_POWERON;
    fk.wake_cause = ESP_SLEEP_WAKEUP_UNDEFINED;
    fk.adc_pin_mv = 1700;                   /* x 7.25 = 12.3 V */
    fk.loop_budget = 1000000;
    memset(&ble_hs_cfg, 0, sizeof ble_hs_cfg);
    s_nvs_ready = false;
    fake_clear_calls();
}

static void fire_due_timers(void)
{
    for (int i = 0; i < fk.n_timers; i++) {
        fake_timer_t *t = &fk.timers[i];
        if (t->armed && (int64_t)t->due_us <= fk.now_us) {
            t->armed = false;
            if (t->cb != NULL) {
                t->cb(t->arg);
            }
        }
    }
}

void fake_advance_ms(uint32_t ms)
{
    fk.now_us += (int64_t)ms * 1000;
    fire_due_timers();
}

fake_timer_t *fake_timer(const char *name)
{
    for (int i = 0; i < fk.n_timers; i++) {
        if (strcmp(fk.timers[i].name, name) == 0) {
            return &fk.timers[i];
        }
    }
    return NULL;
}

bool fake_timer_fire(const char *name)
{
    fake_timer_t *t = fake_timer(name);
    if (t == NULL || !t->armed) {
        return false;
    }
    t->armed = false;
    t->cb(t->arg);
    return true;
}

static void leave(int code) __attribute__((noreturn));
static void leave(int code)
{
    if (fk.jmp == NULL) {
        fprintf(stderr, "fake_idf: a non-returning call without a jump target\n");
        abort();
    }
    longjmp(*fk.jmp, code);
}

/* ------------------------------------------------------------------ esp_err, log */

const char *esp_err_to_name(esp_err_t e)
{
    return e == ESP_OK ? "ESP_OK" : "ESP_ERR";
}

void fake_log(char level, const char *tag, const char *fmt, ...)
{
    if (fk.crit_depth > 0) {
        fk.log_in_crit++;
    }
    if (fake_nlogs >= FAKE_MAX_LOGS) {
        return;
    }
    char body[FAKE_LOG_LEN - 40];
    va_list ap;
    va_start(ap, fmt);
    (void)vsnprintf(body, sizeof body, fmt, ap);
    va_end(ap);
    (void)snprintf(fake_logs[fake_nlogs], FAKE_LOG_LEN, "%c %s: %s", level, tag, body);
    fake_nlogs++;
    if (getenv("FAKE_IDF_VERBOSE") != NULL) {
        printf("      [log] %c %s: %s\n", level, tag, body);
    }
}

void esp_log_level_set(const char *tag, esp_log_level_t level)
{
    fake_rec("esp_log_level_set %s %d", tag, (int)level);
}

/* ------------------------------------------------------------------ FreeRTOS */

void fake_crit_enter(portMUX_TYPE *m)
{
    m->count++;
    fk.crit_depth++;
}

void fake_crit_exit(portMUX_TYPE *m)
{
    if (m->count <= 0 || fk.crit_depth <= 0) {
        fk.crit_unbalanced++;
        return;
    }
    m->count--;
    fk.crit_depth--;
}

static int s_task_token;

TaskHandle_t xTaskGetCurrentTaskHandle(void)
{
    return &s_task_token;
}

void vTaskDelay(TickType_t ticks)
{
    fake_advance_ms(ticks);
}

TickType_t xTaskGetTickCount(void)
{
    return (TickType_t)(fk.now_us / 1000);
}

void vTaskDelayUntil(TickType_t *prev, TickType_t inc)
{
    *prev += inc;
    int64_t target = (int64_t)*prev * 1000;
    if (target > fk.now_us) {
        fake_advance_ms((uint32_t)((target - fk.now_us) / 1000));
    }
    if (--fk.loop_budget <= 0) {
        leave(2);
    }
    if (fk.tick_hook != NULL) {
        fk.tick_hook();
    }
}

void vTaskNotifyGiveFromISR(TaskHandle_t t, BaseType_t *hp)
{
    (void)t;
    fk.notify_gives++;
    if (hp != NULL) {
        *hp = pdFALSE;
    }
}

uint32_t ulTaskNotifyTake(BaseType_t clear, TickType_t ticks)
{
    (void)clear; (void)ticks;
    return 0;                                   /* the host loop is driven by vTaskDelayUntil; no notification is ever pending here */
}

BaseType_t xTaskCreate(TaskFunction_t fn, const char *name, uint32_t stack, void *arg, UBaseType_t prio, TaskHandle_t *out)
{
    fake_rec("xTaskCreate %s %u %u", name, (unsigned)stack, (unsigned)prio);
    fk.task_fn = fn;
    fk.task_arg = arg;
    if (out != NULL) {
        *out = &s_task_token;
    }
    return pdPASS;
}

#define Q_MAX 4
#define Q_BYTES 16384
struct fake_queue { uint8_t buf[Q_BYTES]; UBaseType_t len, item, head, n; };
static struct fake_queue s_q[Q_MAX];
static int s_q_used;

QueueHandle_t xQueueCreate(UBaseType_t len, UBaseType_t item_size)
{
    struct fake_queue *q = &s_q[s_q_used % Q_MAX];
    s_q_used++;
    memset(q, 0, sizeof *q);
    if (len * item_size > Q_BYTES) {
        return NULL;
    }
    q->len = len;
    q->item = item_size;
    return q;
}

BaseType_t xQueueSend(QueueHandle_t q, const void *item, TickType_t wait)
{
    (void)wait;
    if (q == NULL || q->n >= q->len) {
        return pdFALSE;
    }
    memcpy(&q->buf[((q->head + q->n) % q->len) * q->item], item, q->item);
    q->n++;
    return pdTRUE;
}

BaseType_t xQueueReceive(QueueHandle_t q, void *out, TickType_t wait)
{
    (void)wait;
    if (q == NULL || q->n == 0u) {
        return pdFALSE;
    }
    memcpy(out, &q->buf[q->head * q->item], q->item);
    q->head = (q->head + 1u) % q->len;
    q->n--;
    return pdTRUE;
}

/* ------------------------------------------------------------------ system, clock, sleep */

esp_reset_reason_t esp_reset_reason(void)
{
    return fk.reset_reason;
}

void esp_restart(void)
{
    fake_rec("esp_restart");
    fk.restarts++;
    leave(1);
}

int64_t esp_timer_get_time(void)
{
    return fk.now_us;
}

/* ------------------------------------------------------------------ esp_ota_ops (OTA glue) */

static const esp_partition_t s_parts[3] = { { 0, 0x100000u, "factory" }, { 1, 0x100000u, "ota_0" },
                                            { 2, 0x100000u, "ota_1" } };

const esp_partition_t *esp_ota_get_running_partition(void)
{
    return &s_parts[fk.ota_running];
}

const esp_partition_t *esp_ota_get_next_update_partition(const esp_partition_t *start)
{
    (void)start;
    return &s_parts[fk.ota_running == 1 ? 2 : 1];
}

esp_err_t esp_ota_get_state_partition(const esp_partition_t *p, esp_ota_img_states_t *st)
{
    if (p == NULL || p->index == 0) {
        return ESP_FAIL;                          /* factory has no otadata state */
    }
    *st = (p->index == fk.ota_running && fk.ota_pending) ? ESP_OTA_IMG_PENDING_VERIFY : ESP_OTA_IMG_VALID;
    return ESP_OK;
}

esp_err_t esp_ota_begin(const esp_partition_t *p, size_t image_size, esp_ota_handle_t *out)
{
    fake_rec("esp_ota_begin %d %u", p->index, (unsigned)image_size);
    fk.ota_begin_calls++;
    fk.ota_written = 0;
    *out = 7;
    return p->index == fk.ota_running ? ESP_FAIL : ESP_OK;
}

esp_err_t esp_ota_write(esp_ota_handle_t h, const void *data, size_t size)
{
    (void)h;
    (void)data;
    fk.ota_written += (uint32_t)size;
    return ESP_OK;
}

esp_err_t esp_ota_end(esp_ota_handle_t h)
{
    (void)h;
    fake_rec("esp_ota_end %u", (unsigned)fk.ota_written);
    fk.ota_end_calls++;
    return fk.ota_end_rc == 0 ? ESP_OK : ESP_FAIL;
}

esp_err_t esp_ota_abort(esp_ota_handle_t h)
{
    (void)h;
    fake_rec("esp_ota_abort");
    fk.ota_abort_calls++;
    return ESP_OK;
}

esp_err_t esp_ota_set_boot_partition(const esp_partition_t *p)
{
    fake_rec("esp_ota_set_boot_partition %d", p->index);
    fk.ota_set_boot_calls++;
    fk.ota_set_boot_target = p->index;
    return ESP_OK;
}

esp_err_t esp_ota_mark_app_valid_cancel_rollback(void)
{
    fake_rec("esp_ota_mark_app_valid_cancel_rollback");
    fk.ota_valid_calls++;
    fk.ota_pending = false;
    return ESP_OK;
}

esp_err_t esp_ota_mark_app_invalid_rollback_and_reboot(void)
{
    fake_rec("esp_ota_mark_app_invalid_rollback_and_reboot");
    fk.ota_invalid_calls++;
    esp_restart();
}

esp_err_t esp_ota_mark_app_invalid_rollback(void)
{
    fake_rec("esp_ota_mark_app_invalid_rollback");
    fk.ota_invalid_calls++;                   /* marked invalid; the caller restarts (through the HAL reset hook) */
    return (fk.ota_running != 0 && !fk.ota_mark_invalid_fails) ? ESP_OK : ESP_FAIL;
}

uint64_t esp_clk_rtc_time(void)
{
    return (uint64_t)fk.now_us;
}

void esp_rom_delay_us(uint32_t us)
{
    fk.now_us += us;
}

uint32_t esp_random(void)
{
    return 123456789u;
}

esp_err_t esp_read_mac(uint8_t *mac, esp_mac_type_t type)
{
    (void)type;
    static const uint8_t m[6] = { 0x02, 0x11, 0x22, 0x33, 0x44, 0x55 };
    memcpy(mac, m, 6);
    return ESP_OK;
}

esp_err_t esp_task_wdt_add(TaskHandle_t t)
{
    (void)t;
    fake_rec("esp_task_wdt_add");
    return fk.wdt_add_err;
}

esp_err_t esp_task_wdt_reset(void)
{
    fake_rec("esp_task_wdt_reset");
    return ESP_OK;
}

esp_sleep_wakeup_cause_t esp_sleep_get_wakeup_cause(void)
{
    fake_rec("esp_sleep_get_wakeup_cause");
    return fk.wake_cause;
}

esp_err_t esp_sleep_disable_wakeup_source(esp_sleep_source_t s)
{
    fake_rec("esp_sleep_disable_wakeup_source %d", (int)s);
    return ESP_OK;
}

esp_err_t esp_sleep_enable_ext1_wakeup_io(uint64_t mask, esp_sleep_ext1_wakeup_mode_t mode)
{
    fake_rec("esp_sleep_enable_ext1_wakeup_io 0x%llx %d", (unsigned long long)mask, (int)mode);
    return ESP_OK;
}

esp_err_t esp_sleep_enable_timer_wakeup(uint64_t us)
{
    fake_rec("esp_sleep_enable_timer_wakeup %llu", (unsigned long long)us);
    fk.sleep_timer_us = us;
    return ESP_OK;
}

void esp_deep_sleep_start(void)
{
    fake_rec("esp_deep_sleep_start");
    fk.deep_sleeps++;
    leave(3);
}

struct fake_timer { int idx; };
static struct fake_timer s_th[FAKE_MAX_TIMERS];

esp_err_t esp_timer_create(const esp_timer_create_args_t *a, esp_timer_handle_t *out)
{
    if (fk.n_timers >= FAKE_MAX_TIMERS) {
        return ESP_ERR_NO_MEM;
    }
    int i = fk.n_timers++;
    fk.timers[i].cb = a->callback;
    fk.timers[i].arg = a->arg;
    (void)snprintf(fk.timers[i].name, sizeof fk.timers[i].name, "%s", a->name != NULL ? a->name : "?");
    s_th[i].idx = i;
    *out = &s_th[i];
    return ESP_OK;
}

esp_err_t esp_timer_start_once(esp_timer_handle_t t, uint64_t us)
{
    if (t == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    fake_timer_t *x = &fk.timers[t->idx];
    x->armed = true;
    x->due_us = (uint64_t)fk.now_us + us;
    fake_rec("esp_timer_start_once %s %llu", x->name, (unsigned long long)us);
    return ESP_OK;
}

esp_err_t esp_timer_stop(esp_timer_handle_t t)
{
    if (t == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    fk.timers[t->idx].armed = false;
    return ESP_OK;
}

/* ------------------------------------------------------------------ GPIO */

esp_err_t gpio_set_level(gpio_num_t pin, uint32_t level)
{
    fake_rec("gpio_set_level %d %u", pin, (unsigned)level);
    return ESP_OK;
}

esp_err_t gpio_set_direction(gpio_num_t pin, gpio_mode_t mode)
{
    fake_rec("gpio_set_direction %d %d", pin, (int)mode);
    return ESP_OK;
}

esp_err_t gpio_hold_en(gpio_num_t pin)
{
    fake_rec("gpio_hold_en %d", pin);
    return ESP_OK;
}

esp_err_t gpio_hold_dis(gpio_num_t pin)
{
    fake_rec("gpio_hold_dis %d", pin);
    return ESP_OK;
}

void gpio_deep_sleep_hold_en(void)
{
    fake_rec("gpio_deep_sleep_hold_en");
}

esp_err_t gpio_reset_pin(gpio_num_t pin)
{
    fake_rec("gpio_reset_pin %d", pin);
    return ESP_OK;
}

int gpio_get_level(gpio_num_t pin)
{
    fake_rec("gpio_get_level %d", pin);
    return 1;
}

esp_err_t gpio_config(const gpio_config_t *c)
{
    fake_rec("gpio_config 0x%llx", (unsigned long long)c->pin_bit_mask);
    return ESP_OK;
}

/* ------------------------------------------------------------------ ADC (calibrated: raw == pin mV) */

struct fake_adc_unit { int u; };
struct fake_adc_cali { int c; };
static struct fake_adc_unit s_adc_unit;
static struct fake_adc_cali s_adc_cali;

esp_err_t adc_oneshot_new_unit(const adc_oneshot_unit_init_cfg_t *c, adc_oneshot_unit_handle_t *out)
{
    fake_rec("adc_oneshot_new_unit %d", (int)c->unit_id);
    *out = &s_adc_unit;
    return ESP_OK;
}

esp_err_t adc_oneshot_config_channel(adc_oneshot_unit_handle_t h, adc_channel_t ch, const adc_oneshot_chan_cfg_t *c)
{
    (void)h; (void)c;
    fake_rec("adc_oneshot_config_channel %d", ch);
    return ESP_OK;
}

esp_err_t adc_cali_create_scheme_curve_fitting(const adc_cali_curve_fitting_config_t *c, adc_cali_handle_t *out)
{
    (void)c;
    *out = &s_adc_cali;
    return ESP_OK;
}

esp_err_t adc_oneshot_read(adc_oneshot_unit_handle_t h, adc_channel_t ch, int *raw)
{
    (void)h; (void)ch;
    if (fk.adc_fail) {
        return ESP_FAIL;
    }
    static unsigned jitter;
    jitter++;
    *raw = fk.adc_pin_mv + (int)(jitter % 3u);   /* real ADC noise: a bit-identical reading for 20 s is a stuck ADC (M2) */
    return ESP_OK;
}

esp_err_t adc_cali_raw_to_voltage(adc_cali_handle_t h, int raw, int *mv)
{
    (void)h;
    *mv = raw;
    return ESP_OK;
}

/* ------------------------------------------------------------------ NVS */

esp_err_t nvs_flash_init(void)
{
    fake_rec("nvs_flash_init");
    if (fk.nvs_init_fail) {
        return ESP_FAIL;
    }
    s_nvs_ready = true;
    return ESP_OK;
}

esp_err_t nvs_flash_erase(void)
{
    fake_rec("nvs_flash_erase");
    fake_nvs_wipe();
    return ESP_OK;
}

esp_err_t nvs_open(const char *ns, nvs_open_mode_t mode, nvs_handle_t *out)
{
    (void)mode;
    if (!s_nvs_ready) {
        return ESP_ERR_INVALID_STATE;
    }
    for (uint32_t i = 0; i < 8u; i++) {
        if (s_nvs_open_ns[i][0] == '\0' || strcmp(s_nvs_open_ns[i], ns) == 0) {
            (void)snprintf(s_nvs_open_ns[i], sizeof s_nvs_open_ns[i], "%s", ns);
            *out = i + 1u;
            return ESP_OK;
        }
    }
    return ESP_ERR_NO_MEM;
}

static const char *hns(nvs_handle_t h)
{
    return (h >= 1u && h <= 8u) ? s_nvs_open_ns[h - 1u] : "?";
}

esp_err_t nvs_get_u8(nvs_handle_t h, const char *key, uint8_t *out)
{
    uint32_t v;
    if (!fake_nvs_get(hns(h), key, &v)) {
        return ESP_ERR_NVS_NOT_FOUND;
    }
    *out = (uint8_t)v;
    return ESP_OK;
}

esp_err_t nvs_set_u8(nvs_handle_t h, const char *key, uint8_t v)
{
    fake_rec("nvs_set_u8 %s %s %u", hns(h), key, (unsigned)v);
    fake_nvs_set(hns(h), key, v);
    return ESP_OK;
}

esp_err_t nvs_get_u32(nvs_handle_t h, const char *key, uint32_t *out)
{
    return fake_nvs_get(hns(h), key, out) ? ESP_OK : ESP_ERR_NVS_NOT_FOUND;
}

esp_err_t nvs_set_u32(nvs_handle_t h, const char *key, uint32_t v)
{
    fake_rec("nvs_set_u32 %s %s", hns(h), key);
    fake_nvs_set(hns(h), key, v);
    return ESP_OK;
}

esp_err_t nvs_commit(nvs_handle_t h)
{
    (void)h;
    return ESP_OK;
}

void nvs_close(nvs_handle_t h)
{
    (void)h;
}

/* ------------------------------------------------------------------ TWAI */

struct fake_twai_node { int id; };
static struct fake_twai_node s_node_obj;

esp_err_t twai_new_node_onchip(const twai_onchip_node_config_t *c, twai_node_handle_t *out)
{
    fake_rec("twai_new_node_onchip tx=%d rx=%d lom=%u q=%u retry=%d", c->io_cfg.tx, c->io_cfg.rx,
             (unsigned)c->flags.enable_listen_only, (unsigned)c->tx_queue_depth, (int)c->fail_retry_cnt);
    fk.last_cfg = *c;
    fk.nodes_created++;
    fk.nodes_alive++;
    fk.node = &s_node_obj;
    *out = &s_node_obj;
    return ESP_OK;
}

esp_err_t twai_node_register_event_callbacks(twai_node_handle_t h, const twai_event_callbacks_t *cb, void *user)
{
    (void)h;
    fake_rec("twai_node_register_event_callbacks");
    fk.cbs = *cb;
    fk.cb_user = user;
    return ESP_OK;
}

esp_err_t twai_node_enable(twai_node_handle_t h)
{
    (void)h;
    fake_rec("twai_node_enable");
    return ESP_OK;
}

esp_err_t twai_node_disable(twai_node_handle_t h)
{
    (void)h;
    fake_rec("twai_node_disable");
    return ESP_OK;
}

esp_err_t twai_node_delete(twai_node_handle_t h)
{
    (void)h;
    fake_rec("twai_node_delete");
    fk.nodes_alive--;
    fk.node = NULL;
    memset(&fk.cbs, 0, sizeof fk.cbs);
    return ESP_OK;
}

esp_err_t twai_node_receive_from_isr(twai_node_handle_t h, twai_frame_t *f)
{
    (void)h;
    fk.rx_calls++;
    if (fk.rx_pending == 0u) {
        return ESP_ERR_INVALID_STATE;
    }
    fk.rx_pending--;
    f->header.id = 0x100u + (fk.rx_calls & 0xFFu);
    f->header.ide = 0;
    f->header.dlc = 8;
    for (size_t i = 0; i < f->buffer_len && i < 8u; i++) {
        f->buffer[i] = (uint8_t)(0xA0u + i);
    }
    return ESP_OK;
}

esp_err_t twai_node_get_info(twai_node_handle_t h, twai_node_status_t *st, twai_node_record_t *rec)
{
    (void)h; (void)rec;
    memset(st, 0, sizeof *st);
    st->state = fk.twai_state;
    st->tx_error_count = fk.twai_tec;
    st->rx_error_count = fk.twai_rec;
    return ESP_OK;
}

esp_err_t twai_node_transmit(twai_node_handle_t h, const twai_frame_t *f, int timeout_ms)
{
    (void)h; (void)f;
    fake_rec("twai_node_transmit %d", timeout_ms);
    fk.tx_calls++;
    return ESP_OK;
}

uint32_t twai_ll_get_status(void *hw)
{
    (void)hw;
    return fk.ll_status;
}

/* ------------------------------------------------------------------ NimBLE */

int ble_addr_cmp(const ble_addr_t *a, const ble_addr_t *b)
{
    int t = (int)a->type - (int)b->type;
    return t != 0 ? t : memcmp(a->val, b->val, 6);
}

int os_mbuf_append(struct os_mbuf *om, const void *data, uint16_t len)
{
    if ((size_t)om->len + len > sizeof om->data) {
        return 1;
    }
    memcpy(&om->data[om->len], data, len);
    om->len = (uint16_t)(om->len + len);
    return 0;
}

static struct os_mbuf s_mb;

struct os_mbuf *ble_hs_mbuf_from_flat(const void *buf, uint16_t len)
{
    memset(&s_mb, 0, sizeof s_mb);
    (void)os_mbuf_append(&s_mb, buf, len);
    return &s_mb;
}

int ble_hs_mbuf_to_flat(const struct os_mbuf *om, void *flat, uint16_t max_len, uint16_t *out_len)
{
    uint16_t n = om->len < max_len ? om->len : max_len;
    memcpy(flat, om->data, n);
    if (out_len != NULL) {
        *out_len = n;
    }
    return 0;
}

int ble_gatts_count_cfg(const struct ble_gatt_svc_def *defs)
{
    (void)defs;
    return 0;
}

int ble_gatts_add_svcs(const struct ble_gatt_svc_def *defs)
{
    fake_rec("ble_gatts_add_svcs");
    fk.svcs = defs;
    uint16_t h = 10;
    for (const struct ble_gatt_svc_def *s = defs; s->type != 0; s++) {
        for (const struct ble_gatt_chr_def *c = s->characteristics; c != NULL && c->uuid != NULL; c++) {
            if (c->val_handle != NULL) {
                *c->val_handle = h;
            }
            h = (uint16_t)(h + 2u);
        }
    }
    return 0;
}

int ble_gatts_notify_custom(uint16_t conn, uint16_t attr, struct os_mbuf *om)
{
    fake_rec("ble_gatts_notify_custom %u %u %u", (unsigned)conn, (unsigned)attr, (unsigned)om->len);
    fk.notifies++;
    fk.last_notify_attr = attr;
    fk.last_notify_len = om->len;
    if (fk.crit_depth > 0) {
        fk.notify_in_crit = true;
    }
    return 0;
}

int ble_gap_adv_set_fields(const struct ble_hs_adv_fields *f)
{
    (void)f;
    return 0;
}

int ble_gap_adv_rsp_set_fields(const struct ble_hs_adv_fields *f)
{
    fk.rsp_mfg_len = 0;
    if (f->mfg_data != NULL && f->mfg_data_len <= sizeof fk.rsp_mfg) {
        memcpy(fk.rsp_mfg, f->mfg_data, f->mfg_data_len);
        fk.rsp_mfg_len = f->mfg_data_len;
    }
    return 0;
}

int ble_gap_adv_start(uint8_t own_addr_type, const ble_addr_t *direct, int32_t duration_ms,
                      const struct ble_gap_adv_params *p, ble_gap_event_fn *cb, void *arg)
{
    (void)own_addr_type; (void)direct; (void)duration_ms; (void)cb; (void)arg;
    fake_rec("ble_gap_adv_start filter=%u", (unsigned)p->filter_policy);
    fk.adv_starts++;
    fk.last_adv_filter = p->filter_policy;
    return 0;
}

int ble_gap_adv_stop(void)
{
    fake_rec("ble_gap_adv_stop");
    fk.adv_stops++;
    return 0;
}

int ble_gap_terminate(uint16_t conn, uint8_t reason)
{
    fake_rec("ble_gap_terminate %u 0x%02x", (unsigned)conn, (unsigned)reason);
    fk.terminates++;
    fk.last_term_reason = reason;
    return 0;
}

int ble_gap_wl_set(const ble_addr_t *addrs, uint8_t count)
{
    (void)addrs;
    fake_rec("ble_gap_wl_set %u", (unsigned)count);
    fk.wl_sets++;
    fk.wl_count = count;
    return 0;
}

int ble_gap_update_params(uint16_t conn, const struct ble_gap_upd_params *p)
{
    fake_rec("ble_gap_update_params %u %u", (unsigned)conn, (unsigned)p->itvl_min);
    return 0;
}

int ble_gap_conn_find(uint16_t conn, struct ble_gap_conn_desc *out)
{
    if (!fk.conn_found) {
        return 1;
    }
    *out = fk.conn_desc;
    out->conn_handle = conn;
    return 0;
}

int ble_sm_inject_io(uint16_t conn, struct ble_sm_io *io)
{
    fake_rec("ble_sm_inject_io %u %u", (unsigned)conn, (unsigned)io->action);
    return 0;
}

int ble_hs_util_ensure_addr(int prefer_random)
{
    (void)prefer_random;
    return 0;
}

int ble_hs_id_infer_auto(int privacy, uint8_t *out_addr_type)
{
    (void)privacy;
    *out_addr_type = 0;
    return 0;
}

int ble_store_util_bonded_peers(ble_addr_t *out, int *out_num, int max)
{
    if (fk.bonded_rc != 0) {
        return fk.bonded_rc;
    }
    int n = fk.n_bonds < max ? fk.n_bonds : max;
    for (int i = 0; i < n; i++) {
        out[i] = fk.bonds[i];
    }
    *out_num = fk.n_bonds;
    return 0;
}

int ble_store_clear(void)
{
    fake_rec("ble_store_clear");
    if (fk.store_clear_rc != 0) {
        if (fk.store_clear_partial && fk.n_bonds > 0) {
            fk.bonds[0] = fk.bonds[fk.n_bonds - 1];
            fk.n_bonds--;
        }
        return fk.store_clear_rc;
    }
    fk.n_bonds = 0;
    fk.orphan_peers = 0;
    return 0;
}

int ble_store_util_count(int type, int *out_count)
{
    if (fk.count_rc != 0) {
        return fk.count_rc;
    }
    *out_count = type == BLE_STORE_OBJ_TYPE_PEER_SEC ? fk.n_bonds + fk.orphan_peers : fk.n_bonds;
    return 0;
}

int ble_store_util_delete_peer(const ble_addr_t *peer)
{
    fake_rec("ble_store_util_delete_peer");
    fk.last_deleted = *peer;
    if (fk.delete_fail_set && ble_addr_cmp(&fk.delete_fail_peer, peer) == 0) {
        return 9;
    }
    bool armed = fk.delete_partial_on && ble_addr_cmp(&fk.delete_partial_peer, peer) == 0;
    bool partial = armed && fk.delete_partial_calls > 0;
    if (partial) {
        fk.delete_partial_calls--;
    }
    for (int i = 0; i < fk.n_bonds; i++) {
        if (ble_addr_cmp(&fk.bonds[i], peer) == 0) {
            fk.bonds[i] = fk.bonds[fk.n_bonds - 1];
            fk.n_bonds--;
            return partial ? 9 : 0;
        }
    }
    return partial ? 9 : armed ? 0 : 1;
}

void ble_store_config_init(void)
{
    fake_rec("ble_store_config_init");
}

esp_err_t nimble_port_init(void)
{
    fake_rec("nimble_port_init");
    return ESP_OK;
}

void nimble_port_run(void)
{
}

void nimble_port_freertos_init(TaskFunction_t host_task)
{
    fake_rec("nimble_port_freertos_init");
    fk.host_task = host_task;
}

void nimble_port_freertos_deinit(void)
{
}

void ble_svc_gap_init(void)
{
}

void ble_svc_gatt_init(void)
{
}

void ble_svc_gatt_changed(uint16_t start_handle, uint16_t end_handle)
{
    fake_rec("ble_svc_gatt_changed %u %u", (unsigned)start_handle, (unsigned)end_handle);
}

int ble_svc_gap_device_name_set(const char *name)
{
    fake_rec("ble_svc_gap_device_name_set %s", name);
    return 0;
}

int ble_att_set_preferred_mtu(uint16_t mtu)
{
    (void)mtu;
    return 0;
}
