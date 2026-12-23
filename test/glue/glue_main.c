/* SPDX-License-Identifier: Apache-2.0
 * MED-A: behavioural tests of main/main.c (with the real hal_esp32s3.c and ble_gatt.c of the other glue tests), compiled
 * on the host against test/fake_idf. The production file is included here (not copied) so the tests see its statics. */
#include "../../main/main.c"

#include "glue.h"

#ifdef CONFIG_CARNAV_WEB_UI
/* ------------------------------------------------------------------ fake of main/ota_web.c (the web build only)
 * The real file needs the Wi-Fi / HTTP stack; its decisions are the pure functions of components/cn_web (test/web/test_web.c). Here main.c's
 * wiring is checked: what it hands to the web glue and what it takes back (capability, busy flag, Status flags, boot gestures). */
static struct {
    int starts;
    bool gesture, boot_awake, repair;
    int owner_n;
    uint8_t owner_mode;
    bool busy, owner_off, ap_up;
    int posts;
    void (*poll_hook)(uint8_t);
    int (*job_hook)(uint8_t, uint8_t);
    void (*release_hook)(void);
} fw;

void ota_web_set_poll_hook(void (*fn)(uint8_t mode)) { fw.poll_hook = fn; }
void ota_web_set_job_hook(int (*fn)(uint8_t kind, uint8_t ecu)) { fw.job_hook = fn; }
void ota_web_set_release_hook(void (*fn)(void)) { fw.release_hook = fn; }
esp_err_t ota_web_start(const cn_web_dlog_src_t *dlog, bool gesture, const uint8_t bt_mac[6], bool boot_awake, bool repair_gesture)
{
    (void)dlog; (void)bt_mac;
    fw.starts++;
    fw.gesture = gesture;
    fw.boot_awake = boot_awake;
    fw.repair = repair_gesture;
    return ESP_OK;
}
void ota_web_post(const cn_web_in_t *in) { (void)in; fw.posts++; }
void ota_web_on_wifi_on(const cn_ota_env_t *e, uint16_t mtu, uint32_t now_ms, bool ota_window_open, ota_web_notify_fn notify)
{
    (void)e; (void)mtu; (void)now_ms; (void)ota_window_open; (void)notify;
}
void ota_web_on_notify(const uint8_t *b, size_t n) { (void)b; (void)n; }
void ota_web_set_owner_mode(uint8_t mode) { fw.owner_n++; fw.owner_mode = mode; }
bool ota_web_busy(void) { return fw.busy; }
bool ota_web_owner_off(void) { return fw.owner_off; }
bool ota_web_ap_up(void) { return fw.ap_up; }
#endif

/* ------------------------------------------------------------------ helpers */

static void chip_reset(void)
{
    glue_hal_reset();
    glue_ble_reset();
    glue_ota_reset();
    g_selftest_active = false;                 /* main.c OTA statics (RAM: cleared by a chip reset) */
    g_init_ok = false;
    g_ble_ok = false;
    g_owner_loops = 0;
    g_car_seen = false;
    g_ota_reset_req = false;
}

static void world(esp_reset_reason_t rr, esp_sleep_wakeup_cause_t wake, int v12_mv)
{
    fake_reset_world();
    chip_reset();
    fk.reset_reason = rr;
    fk.wake_cause = wake;
    fk.adc_pin_mv = v12_mv * 1000 / 7250;
}

static void run_app_main(void)
{
    app_main();
}

static int g_budget;
static void run_owner(void)
{
    fk.loop_budget = g_budget;
    fk.task_fn(fk.task_arg);
}

static int owner_iterations(int n)
{
    g_budget = n;
    return glue_call(run_owner);
}

static uint32_t g_inject;
static void inject_frames(void)
{
    glue_hal_rx(g_inject);                     /* real mode: frames through the real RX callback */
}

static void phone_bonds(uint16_t conn)
{
    glue_ble_connect(conn);
    glue_ble_enc(conn, &GLUE_PEER_A, true, true, 16, false);
    glue_ble_subscribe_all(conn);
}

static const uint8_t PROFILE_DASH[2] = { 0x01, 0x01 };

/* ------------------------------------------------------------------ tests */

static void main_boot_wiring_por_and_repair_gesture(void)
{
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT(glue_ble_cfg()->power_on_reset);
    CN_ASSERT(!glue_ble_cfg()->repair_gesture);
    uint32_t pc = 99;
    CN_ASSERT(fake_nvs_get("carnav", "pc", &pc) && pc == 1u);
    CN_ASSERT_EQ(fake_count("xTaskCreate cn_owner"), 1);
    /* a software reset is not a power-on: no window, the counter is left alone */
    world(ESP_RST_SW, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT(!glue_ble_cfg()->power_on_reset);
    CN_ASSERT(fake_nvs_get("carnav", "pc", &pc) && pc == 1u);
    /* the third power-on reset in a row completes the re-pair gesture and consumes the counter */
    fake_nvs_set("carnav", "pc", 2u);
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT(glue_ble_cfg()->power_on_reset);
    CN_ASSERT(glue_ble_cfg()->repair_gesture);
    CN_ASSERT(fake_nvs_get("carnav", "pc", &pc) && pc == 0u);
    /* 60 s of uptime end the gesture window */
    fake_nvs_set("carnav", "pc", 1u);
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT(fake_nvs_get("carnav", "pc", &pc) && pc == 2u);
    fk.now_us = 61000000;
    CN_ASSERT_EQ(owner_iterations(15), 2);
    CN_ASSERT(fake_nvs_get("carnav", "pc", &pc) && pc == 0u);
}

static void main_owner_loop_feeds_wdt_status_and_debug_log(void)
{
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    fake_clear_calls();
    CN_ASSERT_EQ(owner_iterations(30), 2);
    CN_ASSERT_EQ(fake_count("esp_task_wdt_add"), 1);
    CN_ASSERT(fake_count("esp_task_wdt_reset") >= 29);
    uint8_t st[CN_STATUS_LEN];
    glue_ble_status(st);
    CN_ASSERT(st[0] != 0u || st[1] != 0u || st[4] != 0u || st[5] != 0u);   /* the owner task filled the Status bytes */
    CN_ASSERT(fake_log_count("dlog boot") >= 1);          /* the debug log reaches the console */
    CN_ASSERT_EQ(fk.log_in_crit, 0);
    CN_ASSERT_EQ(fk.crit_depth, 0);
    CN_ASSERT_EQ(fk.tx_calls, 0);
}

/* 10p: OFF is always accepted over the real BLE glue (no 1 s spacing), a batch request is still limited, and nothing is ever transmitted */
static void main_off_is_always_accepted_and_sends_nothing(void)
{
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 14200);       /* 10r: an awake car (a request at 12.5 V is refused by the lock gate, see main_lock_gate_*) */
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    phone_bonds(1);
    CN_ASSERT_EQ(owner_iterations(3), 2);
#ifdef CONFIG_CARNAV_MOCK_CAN
    CN_ASSERT_EQ(owner_iterations(150), 2);                          /* 10r: the mock scenario starts asleep at 12.45 V: the lock gate refuses requests until the DC/DC is on */
#endif
    const uint8_t off[2] = { 0x01, 0x00 };
    fk.now_us += 3000000;
    CN_ASSERT_EQ(glue_ble_write_ctl(1, PROFILE_DASH, 2), 0);
    CN_ASSERT_EQ(glue_ble_write_ctl(1, off, 2), 0);                  /* straight after the request: accepted */
    CN_ASSERT_EQ(glue_ble_write_ctl(1, PROFILE_DASH, 2), CN_ATT_ERR_RATE);   /* a request is still limited to one per second */
    CN_ASSERT_EQ(glue_ble_write_ctl(1, off, 2), 0);
    CN_ASSERT_EQ(glue_ble_write_ctl(1, off, 2), 0);
    CN_ASSERT_EQ(owner_iterations(5), 2);
    CN_ASSERT_EQ(g_fsm.profile, CN_PROFILE_OFF);
    CN_ASSERT_EQ(fk.tx_calls, 0);                                    /* nothing without a request, and the OFF is no request */
}

static void main_ble_auth_failure_reaches_status_last_error(void)
{
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT_EQ(owner_iterations(3), 2);
    ble_hs_cfg.sync_cb();
    glue_ble_connect(2);
    glue_ble_enc(2, &GLUE_PEER_A, true, true, 7, false);  /* key too short: refused, on_auth_failure */
    CN_ASSERT_EQ(owner_iterations(2), 2);
    CN_ASSERT_EQ(g_fsm.last_error, CN_ERR_BLE_AUTH);
    CN_ASSERT_EQ(owner_iterations(6), 2);
    uint8_t st[CN_STATUS_LEN];
    glue_ble_status(st);
    CN_ASSERT_EQ(st[10] | (st[11] << 8), CN_ERR_BLE_AUTH);
}

#ifdef CONFIG_CARNAV_WEB_PERMANENT
/* 2026-12-09d R1: Device Info carries the web capability and protocol minor 1; the boot gestures reach the web glue */
static void main_web_boot_gestures_and_device_info(void)
{
    fake_nvs_wipe();
    memset(&fw, 0, sizeof fw);
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);                      /* first power-on: counter 1, no gesture */
    CN_ASSERT_EQ(fw.starts, 1);
    CN_ASSERT(!fw.gesture && !fw.repair && fw.boot_awake);
    CN_ASSERT(fw.poll_hook != NULL && fw.release_hook != NULL && fw.job_hook != NULL);
    uint8_t di[CN_DEVINFO_LEN];
    glue_ble_devinfo(di);
    CN_ASSERT_EQ(di[0], 1);
    CN_ASSERT_EQ(di[1], 1);                                         /* protocol minor 1 */
    CN_ASSERT_EQ(di[2], 1);                                         /* min_app_proto_minor 1: an app of minor 0 refuses this adapter */
    CN_ASSERT((cn_get_u32(&di[16]) & CN_CAP_WEB_SWITCH) != 0u);
    CN_ASSERT((cn_get_u32(&di[16]) & CN_CAP_BOND_RELEASE) != 0u);
    memset(&fw, 0, sizeof fw);
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);      /* second power-on in a row: the web gesture (counter 2) */
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT(fw.gesture && !fw.repair);
    memset(&fw, 0, sizeof fw);
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);      /* third: the re-pair gesture (bond wipe + the stored web switch erased) */
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT(!fw.gesture && fw.repair);
    CN_ASSERT(glue_ble_cfg()->repair_gesture);
    memset(&fw, 0, sizeof fw);
    world(ESP_RST_SW, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);           /* a software reset is no gesture */
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT(!fw.gesture && !fw.repair);
}

/* Control 0x24 through the real BLE glue, the real parser and the real owner task: request reaches the web glue, busy / rate / argument
 * errors, Status flags 0x40 / 0x80 from the web glue, and NOTHING reaches the bus (INV-11) */
static void main_web_switch_control_and_status_flags(void)
{
    fake_nvs_wipe();
    memset(&fw, 0, sizeof fw);
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    phone_bonds(1);
    CN_ASSERT_EQ(owner_iterations(3), 2);
    const uint8_t off[2] = { CN_CTL_OP_SET_WEB, 0 }, on[2] = { CN_CTL_OP_SET_WEB, 1 }, once[2] = { CN_CTL_OP_SET_WEB, 2 };
    const uint8_t bad[2] = { CN_CTL_OP_SET_WEB, 3 }, one[1] = { CN_CTL_OP_SET_WEB };
    fk.now_us += 3000000;
    CN_ASSERT_EQ(glue_ble_write_ctl(1, off, 2), 0);
    CN_ASSERT_EQ(owner_iterations(2), 2);
    CN_ASSERT_EQ(fw.owner_n, 1);
    CN_ASSERT_EQ(fw.owner_mode, 0);
    CN_ASSERT_EQ(glue_ble_write_ctl(1, on, 2), CN_ATT_ERR_RATE);   /* 1 per 2 s */
    CN_ASSERT_EQ(owner_iterations(1), 2);
    CN_ASSERT_EQ(fw.owner_n, 1);
    fk.now_us += 3000000;
    CN_ASSERT_EQ(glue_ble_write_ctl(1, bad, 2), CN_ATT_ERR_BAD_ARG);
    CN_ASSERT_EQ(glue_ble_write_ctl(1, one, 1), CN_ATT_ERR_UNKNOWN);
    CN_ASSERT_EQ(glue_ble_write_ctl(1, once, 2), 0);
    CN_ASSERT_EQ(owner_iterations(2), 2);
    CN_ASSERT_EQ(fw.owner_n, 2);
    CN_ASSERT_EQ(fw.owner_mode, 2);
    /* an upload / OTA session runs: OFF is refused with 0x84 and never reaches the web glue; ON still goes through */
    fw.busy = true;
    fk.now_us += 3000000;
    CN_ASSERT_EQ(glue_ble_write_ctl(1, off, 2), CN_ATT_ERR_STATE);
    CN_ASSERT_EQ(owner_iterations(2), 2);
    CN_ASSERT_EQ(fw.owner_n, 2);
    fk.now_us += 3000000;
    CN_ASSERT_EQ(glue_ble_write_ctl(1, on, 2), 0);
    CN_ASSERT_EQ(owner_iterations(2), 2);
    CN_ASSERT_EQ(fw.owner_n, 3);
    fw.busy = false;
    /* Status flags: bit 0x40 = stored setting off, 0x80 = AP up; the other flag bits are the core's and stay */
    uint8_t st[CN_STATUS_LEN];
    fw.owner_off = false;
    fw.ap_up = true;
    CN_ASSERT_EQ(owner_iterations(12), 2);
    glue_ble_status(st);
    CN_ASSERT_EQ(st[3] & 0xC0, 0x80);
    fw.owner_off = true;
    fw.ap_up = false;
    CN_ASSERT_EQ(owner_iterations(12), 2);
    glue_ble_status(st);
    CN_ASSERT_EQ(st[3] & 0xC0, 0x40);
    fw.ap_up = true;                                                /* off + "once" running */
    CN_ASSERT_EQ(owner_iterations(12), 2);
    glue_ble_status(st);
    CN_ASSERT_EQ(st[3] & 0xC0, 0xC0);
    fw.owner_off = false;
    fw.ap_up = false;                                               /* on + AP down (parked past the hold) */
    CN_ASSERT_EQ(owner_iterations(12), 2);
    glue_ble_status(st);
    CN_ASSERT_EQ(st[3] & 0xC0, 0x00);
    /* INV-11: the switch created no bus frame */
    CN_ASSERT_EQ(fk.tx_calls, 0);
    CN_ASSERT(glue_gpio_offender(BOARD_CAN_TX_GPIO, BOARD_CAN_STBY_GPIO) == NULL);
    CN_ASSERT_EQ(fk.log_in_crit, 0);
}

/* the poll hook the web glue holds only posts into the core mailbox (cancelling a page batch when the web is switched off) */
static void main_web_poll_hook_reaches_the_core_mailbox_only(void)
{
    fake_nvs_wipe();
    memset(&fw, 0, sizeof fw);
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 14200);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT(fw.poll_hook != NULL);
    fw.poll_hook(CN_WEB_POLL_DASH);                                             /* the page's Start (HTTP task) */
    CN_ASSERT_EQ(owner_iterations(5), 2);
    fw.poll_hook(CN_WEB_POLL_STOP);                                            /* what ota_web.c calls when the owner switches the web off */
    CN_ASSERT_EQ(owner_iterations(5), 2);
    CN_ASSERT_EQ(fk.tx_calls, 0);
}

/* 2026-12-10h: the job hook of the web glue (cell check, fault codes) answers "no poller" in a build without real polling and sends nothing; the poll
 * hook takes the three modes (stop, dashboard, charging) and treats every other number as a stop. Neither can transmit. */
static void main_web_job_hook_and_poll_modes_reach_only_flags_and_the_mailbox(void)
{
    fake_nvs_wipe();
    memset(&fw, 0, sizeof fw);
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 14200);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT(fw.job_hook != NULL && fw.poll_hook != NULL);
    CN_ASSERT_EQ(fw.job_hook(CN_WEB_JOB_CELLS, 0), CN_WEB_JOB_NO_POLLER);
    CN_ASSERT_EQ(fw.job_hook(CN_WEB_JOB_DTC, 1), CN_WEB_JOB_NO_POLLER);
    CN_ASSERT_EQ(fw.job_hook(77, 9), CN_WEB_JOB_NO_POLLER);
    fw.poll_hook(CN_WEB_POLL_CHG);
    CN_ASSERT_EQ(owner_iterations(3), 2);
    CN_ASSERT(g_fsm.web_poll);
    CN_ASSERT_EQ(g_fsm.profile, (uint8_t)CN_PROFILE_CHARGING);
    fw.poll_hook(CN_WEB_POLL_DASH);
    CN_ASSERT_EQ(owner_iterations(3), 2);
    CN_ASSERT_EQ(g_fsm.profile, (uint8_t)CN_PROFILE_DASHBOARD);
    fw.poll_hook(200);                                                          /* not a mode: a stop */
    CN_ASSERT_EQ(owner_iterations(3), 2);
    CN_ASSERT(!g_fsm.web_poll);
    CN_ASSERT_EQ(g_fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT_EQ(fk.tx_calls, 0);
}

#ifdef CONFIG_CARNAV_SILENT_BUS_V12
/* 2026-12-09e, review 09d B1: in the car image (silent bus) a permit alone is "the car is awake", so an anonymous web Start (POST /api/poll
 * on the open AP) raises car_state asleep -> awake. That edge must NEVER open the BLE replace window: any stranger on the Wi-Fi could take the
 * bond otherwise. Real car wakes of this build arrive as boots (tested in the BLE glue). */
static void main_silent_bus_web_poll_never_opens_the_replace_window(void)
{
    fake_nvs_wipe();
    memset(&fw, 0, sizeof fw);
    world(ESP_RST_SW, ESP_SLEEP_WAKEUP_UNDEFINED, 14200);   /* the adapter is running with its bond (no wake window of the boot: S1) */
    fk.bonds[0] = GLUE_PEER_A;                             /* an adapter that has its bond */
    fk.n_bonds = 1;
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    fake_advance_ms(200000);                               /* whatever window the boot opened is over */
    ble_gatt_state_t gs;
    ble_gatt_get_state(&gs);
    CN_ASSERT(gs.bonded && !gs.replace_open);
    CN_ASSERT(fw.poll_hook != NULL);
    fw.poll_hook(CN_WEB_POLL_DASH);                                    /* POST /api/poll from the open AP (HTTP task), no token, no bond */
    CN_ASSERT_EQ(owner_iterations(20), 2);
    cn_status_t st;
    cn_fsm_status(&g_fsm, &st);
    CN_ASSERT(st.car_state >= 2u && st.car_state <= 5u);       /* the permit made the core "awake" (the rise the old code used as a car wake) */
    ble_gatt_get_state(&gs);
    CN_ASSERT(!gs.replace_open);
    CN_ASSERT_EQ(fake_log_count("(car wake)"), 0);
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_CONN);   /* the accept list stays on: a stranger cannot even connect */
    CN_ASSERT_EQ(fk.tx_calls, 0);
}
#endif
#endif

#ifdef CONFIG_CARNAV_MOCK_CAN
/* The shipped mock image: a phone bonds in the window, asks for data, the mock car is polled and vehicle data is
 * notified. Through all of it no GPIO is touched, no TWAI node exists and the TWAI transmit API is never called. */
static void main_mock_end_to_end_drives_no_pin_and_never_touches_twai(void)
{
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    phone_bonds(1);
    CN_ASSERT_EQ(owner_iterations(150), 2);               /* 10r: the scenario starts asleep at 12.45 V; the lock gate refuses a request until the DC/DC is on (14.2 V from 10 s, held 2 s) */
    CN_ASSERT_EQ(glue_ble_write_ctl(1, PROFILE_DASH, 2), 0);
    CN_ASSERT_EQ(owner_iterations(1500), 2);              /* 150 s of the default scenario */
    CN_ASSERT(fk.notifies > 0);
    int vd = 0;
    char key[40];
    snprintf(key, sizeof key, "ble_gatts_notify_custom 1 %u", (unsigned)glue_ble_vdata_handle());
    vd = fake_count(key);
    CN_ASSERT(vd > 0);                                     /* vehicle data reached the phone */
    CN_ASSERT(g_mock.tx_count > 0);                        /* the MOCK bus was polled ... */
    CN_ASSERT_EQ(fake_count("gpio_"), 0);                  /* ... and no pin was ever driven (LOW-1) */
    CN_ASSERT_EQ(fk.nodes_created, 0);
    CN_ASSERT_EQ(fk.tx_calls, 0);
    CN_ASSERT_EQ(fk.log_in_crit, 0);
}

/* 10n: STOP_JOB (0x05) over the real Control write path: accepted with nothing running (idempotent, twice), wrong length refused, no CAN transmit */
static void main_stop_job_opcode_is_accepted_and_sends_nothing(void)
{
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 12500);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    phone_bonds(1);
    const uint8_t stop[1] = { 0x05 };
    const uint8_t bad[2] = { 0x05, 0x00 };
    CN_ASSERT_EQ(glue_ble_write_ctl(1, stop, 1), 0);
    CN_ASSERT_EQ(owner_iterations(5), 2);
    CN_ASSERT_EQ(glue_ble_write_ctl(1, stop, 1), 0);
    CN_ASSERT_EQ(glue_ble_write_ctl(1, bad, 2), CN_ATT_ERR_UNKNOWN);
    CN_ASSERT_EQ(owner_iterations(5), 2);
    CN_ASSERT_EQ(fk.tx_calls, 0);
    /* 10o: a fault-code request on an adapter that is asleep / has no fault-code capability is refused and nothing is ever transmitted without a request */
    const uint8_t dtc[2] = { 0x04, 0x02 };
    CN_ASSERT(glue_ble_write_ctl(1, dtc, 2) != 0);
    CN_ASSERT_EQ(owner_iterations(10), 2);
    CN_ASSERT_EQ(fk.tx_calls, 0);
}
#else
static void do_app_main_expect_sleep(void)
{
    app_main();
}

/* HIGH-1: a timer wake with a low battery goes back to sleep from the fast path: nothing else of the firmware runs */
static void main_real_timer_wake_low_voltage_never_boots(void)
{
    world(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 12000);
    CN_ASSERT_EQ(glue_call(do_app_main_expect_sleep), 3);
    CN_ASSERT_EQ(fake_count("nvs_flash_init"), 0);
    CN_ASSERT_EQ(fake_count("nimble_port_init"), 0);
    CN_ASSERT_EQ(fake_count("xTaskCreate"), 0);
    CN_ASSERT_EQ(fk.nodes_created, 0);
    CN_ASSERT_EQ(fake_count("esp_log_level_set"), 0);     /* not even the log level was raised */
}

/* HIGH-1: the fast path is the first thing app_main does (before hal_early_silent, NVS, BLE) */
static void main_real_fast_path_runs_first_then_full_boot(void)
{
    world(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 13600);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    int fp = fake_find(0, "adc_oneshot_new_unit");          /* the fast path's ADC setup */
    int nvs = fake_find(0, "nvs_flash_init");
    int ble = fake_find(0, "nimble_port_init");
    int lvl = fake_find(0, "esp_log_level_set");
    CN_ASSERT(fp >= 0 && nvs > fp && ble > nvs && lvl > fp);
    CN_ASSERT(g_fsm.boot.hv_wake_confirmed);              /* handed to the core (MED-4) */
}

/* Real mode with the transmit commented out: a power-on boot listens (listen-only node, TX not routed), a bonded phone
 * asks for data, the car is awake (traffic, 14.2 V): the profile is refused, NORMAL mode never happens, the transmit
 * API is never called and only the TX pin (and the standby pin, if the board has one) is ever driven. */
static void main_real_awake_car_with_phone_never_transmits(void)
{
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 14200);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    phone_bonds(1);
    CN_ASSERT_EQ(glue_ble_write_ctl(1, PROFILE_DASH, 2), 0);
    g_inject = 60;                                         /* 600 frames/s, well above the awake rate */
    fk.tick_hook = inject_frames;
    CN_ASSERT_EQ(owner_iterations(1200), 2);
    fk.tick_hook = NULL;
    CN_ASSERT_EQ(g_fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT_EQ(g_fsm.profile, CN_PROFILE_OFF);
    CN_ASSERT(fake_log_count("profile 1 refused") >= 1);
    CN_ASSERT(fk.nodes_created >= 1);
    CN_ASSERT_EQ(fake_count("twai_new_node_onchip tx=-1"), fk.nodes_created);   /* every node listen-only, no TX route */
    CN_ASSERT_EQ(fake_count("twai_new_node_onchip tx=-1 rx=5 lom=1"), fk.nodes_created);
    CN_ASSERT_EQ(fk.tx_calls, 0);
    CN_ASSERT(glue_gpio_offender(BOARD_CAN_TX_GPIO, BOARD_CAN_STBY_GPIO) == NULL);
    CN_ASSERT_EQ(fk.log_in_crit, 0);
}

/* 2026-12-09e, review 09d S1: with a bond, the replace window opens only for a power-on reset (600 s), a CAN wake or a voltage-confirmed
 * timer wake (180 s). A software reset, panic, watchdog, brownout, an OTA reboot (software reset) or any other reset reason must NOT open it:
 * none of them is a physical event in the car. When unsure the window stays closed. */
static void s1_boot_with_bond(esp_reset_reason_t rr, esp_sleep_wakeup_cause_t wake, int v12_mv, ble_gatt_state_t *gs)
{
    fake_nvs_wipe();
    world(rr, wake, v12_mv);
    fk.bonds[0] = GLUE_PEER_A;
    fk.n_bonds = 1;
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    ble_gatt_get_state(gs);
    CN_ASSERT(gs->bonded);
}

static void main_replace_window_opens_only_for_a_real_wake_or_power_on(void)
{
    static const esp_reset_reason_t none[] = { ESP_RST_SW, ESP_RST_PANIC, ESP_RST_INT_WDT, ESP_RST_TASK_WDT, ESP_RST_WDT,
                                               ESP_RST_BROWNOUT, ESP_RST_EXT, ESP_RST_UNKNOWN, ESP_RST_DEEPSLEEP };
    ble_gatt_state_t gs;
    for (size_t i = 0; i < sizeof none / sizeof none[0]; i++) {
        s1_boot_with_bond(none[i], ESP_SLEEP_WAKEUP_UNDEFINED, 14200, &gs);
        CN_ASSERT(!gs.replace_open);                         /* reset reason i: no replace window */
        CN_ASSERT_EQ(fake_log_count("replace window open"), 0);
    }
    s1_boot_with_bond(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 14200, &gs);   /* a replug: 600 s */
    CN_ASSERT(gs.replace_open && gs.replace_left_s >= 595 && gs.replace_left_s <= 600);
    s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_EXT1, 14200, &gs);     /* a CAN wake: 180 s */
    CN_ASSERT(gs.replace_open && gs.replace_left_s >= 175 && gs.replace_left_s <= 180);
    world(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 12000);                    /* 2026-12-09f: V12 was seen LOW (the fast path sleeps again, the RTC latch is set) ... */
    CN_ASSERT_EQ(glue_call(do_app_main_expect_sleep), 3);
    s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 14200, &gs);     /* ... so a timer wake at the DC/DC level is a rise: 180 s */
    CN_ASSERT(gs.replace_open && gs.replace_left_s >= 175 && gs.replace_left_s <= 180);
    glue_hal_rtc_garbage();                                  /* the watchdog / brownout boots above left RTC history that would fault the next test: power-on state */
}


/* 2026-12-09f (review 09e B1'): the replace window after a TIMER wake needs a physical RISE of V12: seen low since the last window, now >= 14.0 V.
 * The locked ID.3 rests at 13.2 V (cn_config.h), which confirms the voltage and boots the adapter but is no wake. POST /api/close (anonymous) ends
 * in deep sleep and timer wakes: with the car locked they are rest-voltage wakes and must open nothing, however often they come. */
static void low_wake_sleeps(void)
{
    world(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 12000);
    CN_ASSERT_EQ(glue_call(do_app_main_expect_sleep), 3);
}

static void main_timer_wakes_at_the_rest_voltage_open_nothing_and_a_real_rise_does(void)
{
    ble_gatt_state_t gs;
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 13200);   /* a replug: RTC memory is valid from here on, the latch is clear */
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    /* the anonymous chain: web client -> POST /api/close -> AP off -> deep sleep -> timer wakes. The car is locked: 13.2 V every time */
    for (int i = 0; i < 6; i++) {
        s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 13200, &gs);
        CN_ASSERT(g_fsm.boot.hv_wake_confirmed);                  /* the voltage IS confirmed (13.0 V threshold) ... */
        CN_ASSERT(!gs.replace_open);                              /* ... and still no window */
        CN_ASSERT_EQ(fake_log_count("replace window open"), 0);
    }
    /* the first wake that finds V12 at the DC/DC level after those low (rest) readings is the physical one: 180 s */
    s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 15000, &gs);
    CN_ASSERT(gs.replace_open && gs.replace_left_s >= 175 && gs.replace_left_s <= 180);
    CN_ASSERT_EQ(fake_log_count("replace window open for"), 1);
    /* a charger that holds 15 V: the next wakes find no new rise */
    s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 15000, &gs);
    CN_ASSERT(!gs.replace_open);
    /* the car is switched off, V12 falls to a rest level that confirms nothing (12 V: asleep again) ... */
    low_wake_sleeps();
    s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 13900, &gs);      /* between the levels: not a rise either */
    CN_ASSERT(!gs.replace_open);
    s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 14200, &gs);      /* ... and then it rises again */
    CN_ASSERT(gs.replace_open);
    /* 14 V and more without ANY low reading since the sleep (fresh RTC state after a power-on boot): nothing */
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 15000);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 15000, &gs);
    CN_ASSERT(!gs.replace_open);
    /* brownout / watchdog / software reset right after a low reading still open nothing, whatever V12 is now */
    low_wake_sleeps();
    s1_boot_with_bond(ESP_RST_BROWNOUT, ESP_SLEEP_WAKEUP_UNDEFINED, 15000, &gs);
    CN_ASSERT(!gs.replace_open);
    s1_boot_with_bond(ESP_RST_TASK_WDT, ESP_SLEEP_WAKEUP_UNDEFINED, 15000, &gs);
    CN_ASSERT(!gs.replace_open);
    s1_boot_with_bond(ESP_RST_SW, ESP_SLEEP_WAKEUP_UNDEFINED, 15000, &gs);
    CN_ASSERT(!gs.replace_open);
    glue_hal_rtc_garbage();
}

/* 2026-12-09f: the same rule as a RUN-TIME edge while the adapter is held awake (AP up): V12 from low to >= 14.0 V and staying 5 s opens the window,
 * in every real build including the silent-bus car image (V12 is physical: no web client can produce it); the rest voltage never does; the owner
 * being connected securely keeps it closed */
static void main_runtime_v12_rise_opens_the_replace_window_in_every_build(void)
{
    ble_gatt_state_t gs;
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 13200);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);                   /* RTC valid, latch clear */
    world(ESP_RST_SW, ESP_SLEEP_WAKEUP_UNDEFINED, 13200);       /* running adapter with its bond, locked car */
    fk.bonds[0] = GLUE_PEER_A;
    fk.n_bonds = 1;
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    CN_ASSERT_EQ(owner_iterations(600), 2);                     /* 60 s at the rest voltage */
    ble_gatt_get_state(&gs);
    CN_ASSERT(gs.bonded && !gs.replace_open);
    CN_ASSERT_EQ(fake_log_count("(car wake)"), 0);
    CN_ASSERT(hal_vlow_latch_get());                            /* the low reading is kept in RTC memory for the next sleep */
    fk.adc_pin_mv = 15000 * 1000 / 7250;                        /* the car is switched on: the DC/DC raises V12 to about 15 V */
    CN_ASSERT_EQ(owner_iterations(30), 2);                      /* 3 s: not yet */
    ble_gatt_get_state(&gs);
    CN_ASSERT(!gs.replace_open);
    CN_ASSERT_EQ(owner_iterations(100), 2);                     /* sustained */
    ble_gatt_get_state(&gs);
    CN_ASSERT(gs.replace_open && gs.replace_left_s > 0);
    CN_ASSERT_EQ(fake_log_count("(car wake)"), 1);
    CN_ASSERT(!hal_vlow_latch_get());                           /* consumed: also for the next deep sleep */
    CN_ASSERT_EQ(fk.tx_calls, 0);
    /* over, and no second window while V12 just stays up */
    fake_advance_ms(200000);
    CN_ASSERT_EQ(owner_iterations(200), 2);
    ble_gatt_get_state(&gs);
    CN_ASSERT(!gs.replace_open);
    CN_ASSERT_EQ(fake_log_count("(car wake)"), 1);
    /* a short spike (below the 5 s hold) opens nothing */
    fk.adc_pin_mv = 13200 * 1000 / 7250;
    CN_ASSERT_EQ(owner_iterations(100), 2);
    fk.adc_pin_mv = 15000 * 1000 / 7250;
    CN_ASSERT_EQ(owner_iterations(30), 2);
    fk.adc_pin_mv = 13200 * 1000 / 7250;
    CN_ASSERT_EQ(owner_iterations(100), 2);
    ble_gatt_get_state(&gs);
    CN_ASSERT(!gs.replace_open);
    CN_ASSERT_EQ(fake_log_count("(car wake)"), 1);
    /* the owner is connected securely: the rise opens nothing (the window is for a NEW central, the owner is here) */
    phone_bonds(1);
    CN_ASSERT(ble_gatt_link_secure());
    fk.adc_pin_mv = 15000 * 1000 / 7250;
    CN_ASSERT_EQ(owner_iterations(120), 2);
    ble_gatt_get_state(&gs);
    CN_ASSERT(!gs.replace_open);
    CN_ASSERT_EQ(fake_log_count("(car wake)"), 1);
    glue_hal_rtc_garbage();
}
/* 2026-12-09d R2 through the real owner task: the replace window follows the car wake (state rise asleep / unknown -> awake), a NEW central
 * replaces the bond inside it, and neither the wake, the replacement nor the new owner's requests put a frame on the bus (INV-11) */
static void main_replace_window_follows_the_car_wake_and_a_replacement_sends_no_frame(void)
{
    fake_nvs_wipe();
    world(ESP_RST_SW, ESP_SLEEP_WAKEUP_UNDEFINED, 14200);
    fk.bonds[0] = GLUE_PEER_A;                             /* an adapter that has its bond */
    fk.n_bonds = 1;
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    fake_advance_ms(200000);                               /* whatever window the boot opened (180 s) is over */
    ble_gatt_state_t gs;
    ble_gatt_get_state(&gs);
    CN_ASSERT(gs.bonded && !gs.replace_open);
    CN_ASSERT_EQ(fake_log_count("(car wake)"), 0);
    g_inject = 60;                                         /* the car wakes: traffic well above the awake rate */
    fk.tick_hook = inject_frames;
    CN_ASSERT_EQ(owner_iterations(1200), 2);
    fk.tick_hook = NULL;
    CN_ASSERT_EQ(g_fsm.state, CN_ST_CAR_AWAKE_PASSIVE);
    CN_ASSERT(fake_log_count("(car wake)") >= 1);          /* the owner task opened the replace window at the rise */
    ble_gatt_get_state(&gs);
    CN_ASSERT(gs.replace_open && gs.replace_left_s > 0 && gs.replaced == 0);
    glue_ble_connect_as(2, &GLUE_PEER_B);                  /* a NEW central pairs: it replaces the bond */
    glue_ble_enc_ex(2, &GLUE_PEER_B, true, true, 16, false, true);
    glue_ble_subscribe_all(2);
    CN_ASSERT(ble_gatt_link_secure());
    ble_gatt_get_state(&gs);
    CN_ASSERT(gs.replaced == 1 && gs.gen == 1 && !gs.replace_open && gs.bonded);
    CN_ASSERT_EQ(fk.n_bonds, 1);
    CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_B) == 0);
    CN_ASSERT_EQ(glue_ble_write_ctl(2, PROFILE_DASH, 2), 0);
    fk.tick_hook = inject_frames;
    CN_ASSERT_EQ(owner_iterations(600), 2);
    fk.tick_hook = NULL;
    CN_ASSERT_EQ(fk.tx_calls, 0);                          /* no bus frame, whatever the bond did */
    CN_ASSERT_EQ(fake_count("twai_new_node_onchip tx=-1 rx=5 lom=1"), fk.nodes_created);
    CN_ASSERT(glue_gpio_offender(BOARD_CAN_TX_GPIO, BOARD_CAN_STBY_GPIO) == NULL);
    CN_ASSERT_EQ(fk.log_in_crit, 0);
}

/* 2026-12-02 (WP3 follow-up): before WP3, hal_esp32s3.c always had tx_disabled() == true, so a profile posted straight
 * to the core (bypassing main.c's own "no real poller compiled in" refusal, simulating a future real-polling build)
 * stayed passive and reported CN_ERR_TX_DISABLED. WP3 made tx_disabled() == false the normal, shipped state
 * (CORE_TX_PLAN.md section 8), so that is no longer what happens: the core now accepts the profile and goes active.
 * CN_ERR_TX_DISABLED itself is still real production code (components/safety_core), covered independently with a
 * mock HAL that can set tx_disabled either way: test/test_txdis.c. This test now covers the opposite, and equally
 * real, case: once TX is built in, nothing refuses NORMAL mode on its account, but with no real DID table wired in
 * this build (no CONFIG_CARNAV_REAL_POLLING: g_tbl is the TBM placeholder, "never pollable"), nothing is actually
 * sent either -- tx_calls stays 0 even though the controller is in NORMAL mode. */
static void main_real_active_with_tx_built_sends_nothing_without_a_real_table(void)
{
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 14200);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    phone_bonds(1);
    g_inject = 60;
    fk.tick_hook = inject_frames;
    CN_ASSERT_EQ(owner_iterations(5), 2);
    cn_fsm_post_profile(&g_fsm, CN_PROFILE_DASHBOARD);
    CN_ASSERT_EQ(owner_iterations(1500), 2);
    fk.tick_hook = NULL;
    CN_ASSERT_EQ(g_fsm.state, CN_ST_ACTIVE_POLLING);
    CN_ASSERT_EQ(g_fsm.last_error, CN_ERR_NONE);
    CN_ASSERT(!g_fsm.tx_disabled_reported);
    CN_ASSERT_EQ(g_fsm.tx_disabled_blocks, 0u);
    uint8_t st[CN_STATUS_LEN];
    glue_ble_status(st);
    CN_ASSERT_EQ(st[0], CN_ST_ACTIVE_POLLING);
    CN_ASSERT_EQ(st[10] | (st[11] << 8), CN_ERR_NONE);
    CN_ASSERT(st[1] != 5u && st[1] != 4u);                 /* can_link: not bus-off, not error-passive */
    CN_ASSERT_EQ((st[3] & CN_FLAG_FAULT), 0);
    CN_ASSERT_EQ(glue_hal_mode(), CN_CAN_NORMAL);          /* TX built in: NORMAL mode is no longer refused */
    CN_ASSERT_EQ(fk.tx_calls, 0);                          /* but an empty (TBM) table has nothing to send */
}
#endif

/* ------------------------------------------------------------------ accessors for glue_ota.c */

void glue_main_world(int reset_reason, int v12_mv)
{
    world((esp_reset_reason_t)reset_reason, ESP_SLEEP_WAKEUP_UNDEFINED, v12_mv);
}

int glue_main_app(void)
{
    return glue_call(run_app_main);
}

int glue_main_owner(int iterations)
{
    return owner_iterations(iterations);
}

void glue_main_phone_bonds(uint16_t conn)
{
    ble_hs_cfg.sync_cb();
    phone_bonds(conn);
}

uint8_t glue_main_profile(void)
{
    return g_fsm.profile;
}

bool glue_main_reset_requested(void)
{
    return g_ota_reset_req;
}

bool glue_main_hold_awake(void)
{
    return g_fsm.hold_awake;
}

uint8_t glue_main_state(void)
{
    return (uint8_t)g_fsm.state;
}

#ifndef CONFIG_CARNAV_MOCK_CAN
/* 10r: the car_locked_or_sleeping gate in the production glue: at 13.2 V (the locked plateau) a BLE request for a batch is refused with 0x84 and Status byte 14
 * says why; at 14.2 V (after the 2 s hold) the same write is accepted. OFF always passes. Nothing is ever sent. */
static void main_lock_gate_refuses_ble_requests_and_status_byte_14_follows(void)
{
    static const uint8_t OFF[2] = { 0x01, 0x00 };
    uint8_t st[CN_STATUS_LEN];
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 13200);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    phone_bonds(1);
    CN_ASSERT_EQ(owner_iterations(12), 2);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&g_fsm), CN_LG_LOW);
    glue_ble_status(st);
    CN_ASSERT_EQ(st[14], CN_LG_LOW);                                        /* the app sees why */
    CN_ASSERT_EQ(glue_ble_write_ctl(1, PROFILE_DASH, 2), CN_ATT_ERR_STATE);   /* 0x84 */
    CN_ASSERT_EQ(glue_main_profile(), 0);
    CN_ASSERT_EQ(glue_ble_write_ctl(1, OFF, 2), 0);                         /* OFF is always accepted */
    fk.adc_pin_mv = 14200 * 1000 / 7250;                                   /* the 12 V comes back */
    CN_ASSERT_EQ(owner_iterations(10), 2);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&g_fsm), CN_LG_FALL);                    /* 1 s at 14.2 V: the latch holds */
    CN_ASSERT_EQ(glue_ble_write_ctl(1, PROFILE_DASH, 2), CN_ATT_ERR_STATE);
    CN_ASSERT_EQ(owner_iterations(30), 2);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&g_fsm), CN_LG_OPEN);
    glue_ble_status(st);
    CN_ASSERT_EQ(st[14], 0);
    CN_ASSERT_EQ(glue_ble_write_ctl(1, PROFILE_DASH, 2), 0);               /* the gate is open: the request is taken by the control parser */
    CN_ASSERT_EQ(fk.tx_calls, 0);
    CN_ASSERT(glue_gpio_offender(BOARD_CAN_TX_GPIO, BOARD_CAN_STBY_GPIO) == NULL);
}
#endif

#ifdef CONFIG_CARNAV_WEB_PERMANENT
#ifndef CONFIG_CARNAV_MOCK_CAN
/* 10r: the web page's Start / Start Charge reach the core through the mailbox; with the gate closed they are refused there (plain Start included), nothing
 * is queued, nothing opens late when the 12 V returns, nothing is sent. With the gate open the same hook call is taken (discriminator). */
static void main_lock_gate_refuses_the_web_poll_hook_and_sends_nothing(void)
{
    fake_nvs_wipe();
    memset(&fw, 0, sizeof fw);
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 13200);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    CN_ASSERT(fw.poll_hook != NULL);
    CN_ASSERT_EQ(owner_iterations(12), 2);
    CN_ASSERT_EQ(cn_fsm_lock_gate(&g_fsm), CN_LG_LOW);
    fw.poll_hook(CN_WEB_POLL_DASH);                                         /* plain Start */
    CN_ASSERT_EQ(owner_iterations(5), 2);
    CN_ASSERT(!g_fsm.web_poll);
    CN_ASSERT_EQ(g_fsm.profile, (uint8_t)CN_PROFILE_OFF);
    fw.poll_hook(CN_WEB_POLL_CHG);                                          /* Start Charge */
    CN_ASSERT_EQ(owner_iterations(5), 2);
    CN_ASSERT(!g_fsm.web_poll);
    CN_ASSERT_EQ(g_fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT(g_fsm.lock_refusals >= 2u);
    CN_ASSERT_EQ(g_fsm.tx_disabled_blocks, 0u);                             /* never got as far as "would poll but this build cannot send" */
    fw.poll_hook(CN_WEB_POLL_STOP);                                         /* Stop passes */
    CN_ASSERT_EQ(owner_iterations(5), 2);
    fk.adc_pin_mv = 14200 * 1000 / 7250;                                   /* the 12 V comes back: nothing asked before may open now */
    CN_ASSERT_EQ(owner_iterations(60), 2);
    CN_ASSERT(!g_fsm.web_poll);
    CN_ASSERT_EQ(g_fsm.profile, (uint8_t)CN_PROFILE_OFF);
    CN_ASSERT_EQ(g_fsm.tx_disabled_blocks, 0u);
    CN_ASSERT_EQ(fk.tx_calls, 0);
    fw.poll_hook(CN_WEB_POLL_DASH);                                         /* gate open: the same call is taken */
    CN_ASSERT_EQ(owner_iterations(3), 2);
    CN_ASSERT(g_fsm.web_poll);
    CN_ASSERT_EQ(g_fsm.profile, (uint8_t)CN_PROFILE_DASHBOARD);
    CN_ASSERT_EQ(fk.tx_calls, 0);
}
#endif
#endif

static void run_sleep(void)
{
    g_hal.enter_deep_sleep(g_hal.ctx, true);
}

int glue_main_sleep(void)
{
    return glue_call(run_sleep);
}


#if CONFIG_CARNAV_BLE_REPLACE_WAKE_S != 0
/* 2026-12-09g (review 09f S-b): the low side of the run-time rule is debounced. V12 steadily high (15 V) with ONE low-biased second does not arm the
 * latch (09f: one sample did, and a window opened 5 s later); the locked car's 13.2 V rest level (many samples) still arms it. */
static void main_runtime_single_low_glitch_while_high_does_not_open_a_window(void)
{
    ble_gatt_state_t gs;
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 15000);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);                   /* RTC valid, latch clear */
    world(ESP_RST_SW, ESP_SLEEP_WAKEUP_UNDEFINED, 15000);
    fk.bonds[0] = GLUE_PEER_A;
    fk.n_bonds = 1;
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    CN_ASSERT_EQ(owner_iterations(200), 2);                     /* 20 s at 15 V: nothing was low */
    CN_ASSERT(!hal_vlow_latch_get());
    fk.adc_pin_mv = 13200 * 1000 / 7250;                        /* a glitch of about one sample ... */
    CN_ASSERT_EQ(owner_iterations(10), 2);
    fk.adc_pin_mv = 15000 * 1000 / 7250;
    CN_ASSERT_EQ(owner_iterations(300), 2);                     /* ... and 30 s high again */
    ble_gatt_get_state(&gs);
    CN_ASSERT(gs.bonded && !gs.replace_open);
    CN_ASSERT(!hal_vlow_latch_get());
    CN_ASSERT_EQ(fake_log_count("(car wake)"), 0);
    glue_hal_rtc_garbage();
}
#endif

#if CONFIG_CARNAV_BLE_REPLACE_WAKE_S == 0
/* 2026-12-09g (owner decision, review 09f B1''): the car-wake replace window is OFF in the car image (CARNAV_BLE_REPLACE_WAKE_S = 0) until the
 * ID.3's V12 reaction to a web Start is measured. With 0 NOTHING may open from a wake or a rise and the rise code must do no work at all: a
 * 14+ V timer wake, a 15 V rise, a 13.2 V rest wake and the run-time edge open no window, arm no latch, log nothing, restart no advertising. The
 * power-on window (600 s) is unchanged. */
static void main_wake_window_off_opens_nothing_and_the_rise_code_is_a_no_op(void)
{
    ble_gatt_state_t gs;
    fake_nvs_wipe();
    world(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 13200);
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    s1_boot_with_bond(ESP_RST_POWERON, ESP_SLEEP_WAKEUP_UNDEFINED, 14200, &gs);    /* a replug: the power-on window is unchanged */
    CN_ASSERT(gs.replace_open && gs.replace_left_s >= 595 && gs.replace_left_s <= 600);
    s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_EXT1, 14200, &gs);       /* a CAN wake: nothing now */
    CN_ASSERT(!gs.replace_open);
    world(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 12000);                      /* V12 low seen ... */
    CN_ASSERT_EQ(glue_call(do_app_main_expect_sleep), 3);
    CN_ASSERT(!hal_vlow_latch_get());                                              /* ... and no latch armed */
    s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 14200, &gs);      /* a 14+ V timer wake: no window */
    CN_ASSERT(!gs.replace_open && !hal_wake_rise_confirmed());
    s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 15000, &gs);      /* a 15 V rise: no window */
    CN_ASSERT(!gs.replace_open && !hal_wake_rise_confirmed());
    for (int i = 0; i < 4; i++) {
        s1_boot_with_bond(ESP_RST_DEEPSLEEP, ESP_SLEEP_WAKEUP_TIMER, 13200, &gs);  /* the locked car's rest wake: no window */
        CN_ASSERT(!gs.replace_open);
    }
    CN_ASSERT(!hal_vlow_latch_get());
    CN_ASSERT_EQ(fake_log_count("replace window open"), 0);
    /* run time: the adapter held awake, V12 rises from the rest level to 15 V and stays: nothing, no latch, no log, no advertising restart */
    world(ESP_RST_SW, ESP_SLEEP_WAKEUP_UNDEFINED, 13200);
    fk.bonds[0] = GLUE_PEER_A;
    fk.n_bonds = 1;
    CN_ASSERT_EQ(glue_call(run_app_main), 0);
    ble_hs_cfg.sync_cb();
    CN_ASSERT_EQ(owner_iterations(600), 2);
    CN_ASSERT(!hal_vlow_latch_get());                                              /* the rest level arms nothing */
    int adv0 = fk.adv_starts;
    fk.adc_pin_mv = 15000 * 1000 / 7250;
    CN_ASSERT_EQ(owner_iterations(300), 2);
    ble_gatt_get_state(&gs);
    CN_ASSERT(gs.bonded && !gs.replace_open);
    CN_ASSERT(!hal_vlow_latch_get());
    CN_ASSERT_EQ(fake_log_count("(car wake)"), 0);
    CN_ASSERT_EQ(fake_log_count("V12 rose"), 0);
    CN_ASSERT_EQ(fk.adv_starts, adv0);
    glue_hal_rtc_garbage();
}
#endif

const cn_test_case_t glue_suite_main[] = {
    { "main_boot_wiring_por_and_repair_gesture", main_boot_wiring_por_and_repair_gesture },
    { "main_owner_loop_feeds_wdt_status_and_debug_log", main_owner_loop_feeds_wdt_status_and_debug_log },
    { "main_ble_auth_failure_reaches_status_last_error", main_ble_auth_failure_reaches_status_last_error },
    { "main_off_is_always_accepted_and_sends_nothing", main_off_is_always_accepted_and_sends_nothing },
#ifndef CONFIG_CARNAV_MOCK_CAN
    { "main_lock_gate_refuses_ble_requests_and_status_byte_14_follows", main_lock_gate_refuses_ble_requests_and_status_byte_14_follows },
#ifdef CONFIG_CARNAV_WEB_PERMANENT
    { "main_lock_gate_refuses_the_web_poll_hook_and_sends_nothing", main_lock_gate_refuses_the_web_poll_hook_and_sends_nothing },
#endif
#endif
#ifdef CONFIG_CARNAV_WEB_PERMANENT
    { "main_web_boot_gestures_and_device_info", main_web_boot_gestures_and_device_info },
    { "main_web_switch_control_and_status_flags", main_web_switch_control_and_status_flags },
    { "main_web_poll_hook_reaches_the_core_mailbox_only", main_web_poll_hook_reaches_the_core_mailbox_only },
    { "main_web_job_hook_and_poll_modes_reach_only_flags_and_the_mailbox", main_web_job_hook_and_poll_modes_reach_only_flags_and_the_mailbox },
#ifdef CONFIG_CARNAV_SILENT_BUS_V12
    { "main_silent_bus_web_poll_never_opens_the_replace_window", main_silent_bus_web_poll_never_opens_the_replace_window },
#endif
#endif
#ifdef CONFIG_CARNAV_MOCK_CAN
    { "main_mock_end_to_end_drives_no_pin_and_never_touches_twai", main_mock_end_to_end_drives_no_pin_and_never_touches_twai },
    { "main_stop_job_opcode_is_accepted_and_sends_nothing", main_stop_job_opcode_is_accepted_and_sends_nothing },
#else
    { "main_real_timer_wake_low_voltage_never_boots", main_real_timer_wake_low_voltage_never_boots },
    { "main_real_fast_path_runs_first_then_full_boot", main_real_fast_path_runs_first_then_full_boot },
    { "main_real_awake_car_with_phone_never_transmits", main_real_awake_car_with_phone_never_transmits },
#ifndef CONFIG_CARNAV_SILENT_BUS_V12     /* the silent-bus car image has no run-time wake edge (B1): its wakes are boots */
    { "main_replace_window_follows_the_car_wake_and_a_replacement_sends_no_frame", main_replace_window_follows_the_car_wake_and_a_replacement_sends_no_frame },
#endif
#if CONFIG_CARNAV_BLE_REPLACE_WAKE_S != 0
    { "main_replace_window_opens_only_for_a_real_wake_or_power_on", main_replace_window_opens_only_for_a_real_wake_or_power_on },
#endif
#if CONFIG_CARNAV_BLE_REPLACE_WAKE_S != 0
    { "main_timer_wakes_at_the_rest_voltage_open_nothing_and_a_real_rise_does", main_timer_wakes_at_the_rest_voltage_open_nothing_and_a_real_rise_does },
#endif
#if CONFIG_CARNAV_BLE_REPLACE_WAKE_S != 0
    { "main_runtime_v12_rise_opens_the_replace_window_in_every_build", main_runtime_v12_rise_opens_the_replace_window_in_every_build },
#endif
#if CONFIG_CARNAV_BLE_REPLACE_WAKE_S != 0
    { "main_runtime_single_low_glitch_while_high_does_not_open_a_window", main_runtime_single_low_glitch_while_high_does_not_open_a_window },
#endif
#if CONFIG_CARNAV_BLE_REPLACE_WAKE_S == 0
    { "main_wake_window_off_opens_nothing_and_the_rise_code_is_a_no_op", main_wake_window_off_opens_nothing_and_the_rise_code_is_a_no_op },
#endif
#ifndef CONFIG_CARNAV_SILENT_BUS_V12     /* silent-bus image: batch mode, nothing goes ACTIVE_POLLING without a request */
    { "main_real_active_with_tx_built_sends_nothing_without_a_real_table", main_real_active_with_tx_built_sends_nothing_without_a_real_table },
#endif
#endif
};
const size_t glue_suite_main_n = sizeof glue_suite_main / sizeof glue_suite_main[0];
