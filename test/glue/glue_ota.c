/* SPDX-License-Identifier: Apache-2.0
 * Host glue tests of main/ota_glue.c with the real main.c, ble_gatt.c and hal_esp32s3.c (test/fake_idf records the
 * esp_ota_* calls). The production file is included here so the tests can drive the OTA task step by step.
 * The full-update test replaces the (empty) production key table with the PUBLIC TEST KEYS in RAM only. */
#include "../../main/ota_glue.c"

#include <stdio.h>

#include "cn_fw_version.h"
#include "glue.h"

#ifndef CN_OTA_VEC_DIR
#define CN_OTA_VEC_DIR "test/ota/vectors"
#endif

void glue_ota_reset(void)
{
    memset(&s_ota, 0, sizeof s_ota);
    s_q = NULL;
    memset(&s_env, 0, sizeof s_env);
    memset(s_info, 0, sizeof s_info);
    s_busy = false;
    s_pending = false;
    s_min = 0;
    s_running = 0;
    s_open_req = false;
    s_activated = false;
    s_selftest_done = false;
    s_started = false;
    s_reboot = NULL;
    s_beat_ms = 0;
    s_begin_q = 0;
    s_hold_since = 0;
    s_hold_ser = 0;
    s_sess_serial = 0;
    s_pub_active = false;
    s_pub_start = 0;
    s_wdt_fail = false;
    s_hold_on = false;
    s_hold_cut = false;
    s_wd_timer = NULL;
    s_wd_fired = false;
    s_confirming = false;
    s_part = NULL;
    s_h = 0;
    s_h_open = false;
    s_written = 0;
    s_mux.count = 0;
}

/* ------------------------------------------------------------------ helpers */

static uint8_t g_pkg[12000];
static size_t g_pkg_len;
static cn_ota_key_t g_k[2];

static size_t load_hex(const char *name, uint8_t *out, size_t max)
{
    char path[512];
    snprintf(path, sizeof path, "%s/%s", CN_OTA_VEC_DIR, name);
    FILE *f = fopen(path, "r");
    if (f == NULL) {
        return 0;
    }
    size_t n = 0;
    char line[256];
    while (fgets(line, sizeof line, f) != NULL) {
        if (line[0] == '#') {
            continue;
        }
        for (size_t i = 0; line[i] != '\0' && line[i + 1] != '\0' && line[i] != '\n' && line[i] != '\r'; i += 2) {
            unsigned v;
            if (sscanf(&line[i], "%2x", &v) != 1 || n >= max) {
                fclose(f);
                return 0;
            }
            out[n++] = (uint8_t)v;
        }
    }
    fclose(f);
    return n;
}

/* round-3 L5: a mock build only accepts mock images and a real build only real ones, so the glue tests (which run in the mock
 * and in the real configurations) take the vector that matches the build under test. Same content, same version 7. */
#ifdef CONFIG_CARNAV_MOCK_CAN
#define VEC_BIG "big_k2_v7.hex"
#else
#define VEC_BIG "real_k2_v7.hex"
#endif

static bool load_vec(const char *name)
{
    uint8_t kb[66];
    if (load_hex("testkeys.hex", kb, sizeof kb) != 66u) {
        return false;
    }
    g_k[0].key_id = kb[0];
    memcpy(g_k[0].pub, &kb[1], 32);
    g_k[1].key_id = kb[33];
    memcpy(g_k[1].pub, &kb[34], 32);
    g_pkg_len = load_hex(name, g_pkg, sizeof g_pkg);
    return g_pkg_len > 192u;
}

static void step0(void)
{
    ota_step(0);
}

static int step(void)
{
    return glue_call(step0);
}

static cn_ota_env_t env_good(void)
{
    cn_ota_env_t e;
    memset(&e, 0, sizeof e);
    e.link_connected = true;
    e.link_secure = true;
    e.core_asleep = true;
    e.bus_quiet_ms = 120000;
    e.v12_valid = true;
    e.v12_mv = 12400;
    return e;
}

static int send_begin(uint16_t conn)
{
    uint8_t m[CN_OTA_BEGIN_LEN];
    m[0] = CN_OTA_OP_BEGIN;
    memcpy(&m[1], g_pkg, CN_OTA_HDR_LEN);
    memcpy(&m[1 + CN_OTA_HDR_LEN], &g_pkg[g_pkg_len - CN_OTA_SIG_LEN], CN_OTA_SIG_LEN);
    return glue_ble_write_ota_ctl(conn, m, sizeof m);
}

static int send_op(uint16_t conn, uint8_t op)
{
    return glue_ble_write_ota_ctl(conn, &op, 1);
}

/* boot with the OTA gesture (second power-on reset in a row) and a bonded phone on conn 3 */
static void boot_with_window(void)
{
    fake_nvs_wipe();
    fake_nvs_set("carnav", "pc", 1u);
    glue_main_world(ESP_RST_POWERON, 12400);
    CN_ASSERT_EQ(glue_main_app(), 0);
    glue_main_phone_bonds(3);
}

/* ------------------------------------------------------------------ tests */

static void ota_window_opens_only_on_the_gesture(void)
{
    boot_with_window();
    CN_ASSERT(s_started);
    CN_ASSERT(s_ota.window_open);
    CN_ASSERT_EQ(s_ota.state, CN_OTA_ST_IDLE);
    /* first power-on: no window */
    fake_nvs_wipe();
    glue_main_world(ESP_RST_POWERON, 12400);
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(!s_ota.window_open);
    CN_ASSERT_EQ(s_ota.state, CN_OTA_ST_DISABLED);
    /* a software reset never opens it */
    fake_nvs_set("carnav", "pc", 1u);
    glue_main_world(ESP_RST_SW, 12400);
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(!s_ota.window_open);
    /* the third power-on is the re-pair gesture, not OTA */
    fake_nvs_set("carnav", "pc", 2u);
    glue_main_world(ESP_RST_POWERON, 12400);
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(!s_ota.window_open);
    CN_ASSERT_EQ(fk.ota_set_boot_calls, 0);
    CN_ASSERT_EQ(fk.ota_begin_calls, 0);
}

static void ota_ble_service_status_info_and_att_errors(void)
{
    boot_with_window();
    uint8_t st = CN_OTA_OP_STATUS;
    CN_ASSERT_EQ(glue_ble_write_ota_ctl(3, &st, 1), 0);
    int nb = fk.notifies;
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(fk.notifies, nb + 1);
    CN_ASSERT_EQ(fk.last_notify_attr, glue_ble_ota_ctl_handle());
    CN_ASSERT_EQ(fk.last_notify_len, CN_OTA_STATUS_LEN);
    uint8_t info[BLE_GATT_OTA_INFO_LEN];
    CN_ASSERT_EQ(glue_ble_read_ota_info(3, info), 0);
    CN_ASSERT_EQ(info[0], 1);
    CN_ASSERT_EQ(info[1] & CN_OTA_IF_WINDOW_OPEN, CN_OTA_IF_WINDOW_OPEN);
    CN_ASSERT_EQ(info[1] & CN_OTA_IF_KEYS, CN_OTA_IF_KEYS);   /* WP4: production table now has a real key (slot 0) */
    CN_ASSERT_EQ(info[8], 1);                                  /* board WICAN_S3_V300 */
    CN_ASSERT_EQ(info[12], CN_FW_VERSION_NUM);
    /* malformed: unknown opcode, wrong length */
    uint8_t bad[3] = { 0x09, 0, 0 };
    CN_ASSERT_EQ(glue_ble_write_ota_ctl(3, bad, 1), CN_OTA_ATT_MALFORMED);
    bad[0] = CN_OTA_OP_FINISH;
    CN_ASSERT_EQ(glue_ble_write_ota_ctl(3, bad, 3), CN_OTA_ATT_MALFORMED);
    /* the wrong connection handle is refused like every attribute */
    CN_ASSERT_EQ(glue_ble_write_ota_ctl(9, &st, 1), BLE_ATT_ERR_INSUFFICIENT_AUTHEN);
    CN_ASSERT_EQ(glue_ble_write_ota_data(9, bad, 3), BLE_ATT_ERR_INSUFFICIENT_AUTHEN);
    CN_ASSERT_EQ(glue_ble_read_ota_info(9, info), BLE_ATT_ERR_INSUFFICIENT_AUTHEN);
    /* a new connection that did not subscribe: 0x81 */
    glue_ble_disconnect(3);
    glue_ble_connect(4);
    glue_ble_enc(4, &GLUE_PEER_A, true, true, 16, false);
    CN_ASSERT_EQ(glue_ble_write_ota_ctl(4, &st, 1), CN_OTA_ATT_NOT_SUBSCRIBED);
    CN_ASSERT_EQ(fk.ota_set_boot_calls, 0);
}

/* 2026-12-02: the compiled-in production table (components/cn_ota/src/cn_ota_keys.c) is no longer empty -- WP4 put a
 * real key in slot 0 to close the "needs USB forever" gap. The NO_KEYS refusal itself is still real production logic
 * (components/cn_ota/src/cn_ota.c), covered independently with an injected empty table at the cn_ota unit level
 * (test/ota/test_ota.c: t_begin_no_keys). Here, test the same invariant through the full BLE/glue path by injecting an
 * empty table the same test-only way update_to_ready() injects the test keys, rather than relying on the production
 * file's content (which this test must not assume is empty). */
static void ota_production_keys_empty_refuses_begin(void)
{
    CN_ASSERT(load_vec(VEC_BIG));
    boot_with_window();
    static const cn_ota_key_t no_keys[CN_OTA_KEY_SLOTS];        /* zero-initialized: both slots empty */
    s_ota.cfg.keys = no_keys;                                   /* TEST-ONLY: empty table, RAM only */
    cn_ota_env_t e = env_good();
    ota_glue_set_env(&e);
    CN_ASSERT_EQ(send_begin(3), 0);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(s_ota.last_err, CN_OTA_ERR_NO_KEYS);
    CN_ASSERT_EQ(fk.ota_begin_calls, 0);
    CN_ASSERT_EQ(fk.ota_set_boot_calls, 0);
}

/* BEGIN, all chunks and FINISH through the BLE glue: state READY, one boot switch */
static void update_to_ready(void)
{
    CN_ASSERT(load_vec(VEC_BIG));
    boot_with_window();
    s_ota.cfg.keys = g_k;                                       /* TEST-ONLY: public test keys, RAM only */
    cn_ota_env_t e = env_good();
    ota_glue_set_env(&e);
    CN_ASSERT_EQ(send_begin(3), 0);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(s_ota.last_err, 0);
    CN_ASSERT_EQ(s_ota.state, CN_OTA_ST_RECEIVING);
    CN_ASSERT_EQ(fk.ota_begin_calls, 1);
    CN_ASSERT(ota_glue_busy());
    uint32_t ilen = (uint32_t)(g_pkg_len - CN_OTA_HDR_LEN - CN_OTA_SIG_LEN);
    const uint8_t *img = &g_pkg[CN_OTA_HDR_LEN];
    uint16_t seq = 0;
    for (uint32_t off = 0; off < ilen; seq++) {
        uint32_t n = ilen - off < CN_OTA_CHUNK_MAX ? ilen - off : CN_OTA_CHUNK_MAX;
        uint8_t b[CN_OTA_CHUNK_PREFIX + CN_OTA_CHUNK_MAX];
        b[0] = (uint8_t)seq;
        b[1] = (uint8_t)(seq >> 8);
        uint32_t c = cn_ota_crc32(&img[off], n);
        for (int i = 0; i < 4; i++) {
            b[2 + i] = (uint8_t)(off >> (8 * i));
            b[6 + i] = (uint8_t)(c >> (8 * i));
        }
        memcpy(&b[CN_OTA_CHUNK_PREFIX], &img[off], n);
        CN_ASSERT_EQ(glue_ble_write_ota_data(3, b, (uint16_t)(CN_OTA_CHUNK_PREFIX + n)), 0);
        CN_ASSERT_EQ(step(), 0);
        off += n;
    }
    CN_ASSERT_EQ(fk.ota_written, ilen);
    CN_ASSERT_EQ(fk.ota_set_boot_calls, 0);                     /* nothing activated before FINISH */
    CN_ASSERT_EQ(send_op(3, CN_OTA_OP_FINISH), 0);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(s_ota.state, CN_OTA_ST_READY);
    CN_ASSERT_EQ(fk.ota_end_calls, 1);
    CN_ASSERT_EQ(fk.ota_set_boot_calls, 1);
    CN_ASSERT_EQ(fk.ota_set_boot_target, 1);                    /* running factory -> ota_0, never the running slot */
    CN_ASSERT(!ota_glue_busy());
    CN_ASSERT(ota_glue_activated());
}

static void ota_full_update_through_ble_then_reboot(void)
{
    update_to_ready();
    CN_ASSERT_EQ(send_op(3, CN_OTA_OP_REBOOT), 0);
    CN_ASSERT_EQ(step(), 0);
    fake_advance_ms(CN_OTA_REBOOT_DELAY_MS + 10u);
    CN_ASSERT_EQ(step(), 0);                                    /* v3.1 (review L2): the OTA task only posts it ... */
    CN_ASSERT(glue_main_reset_requested());
    int holds = fake_count("gpio_hold_en");
    CN_ASSERT_EQ(glue_main_owner(1), 1);                        /* ... the owner task restarts through the HAL reset hook */
#ifndef CONFIG_CARNAV_MOCK_CAN
    CN_ASSERT(fake_count("gpio_hold_en") > holds);              /* TXD held recessive */
#else
    (void)holds;
#endif
    CN_ASSERT_EQ(fk.tx_calls, 0);
}

/* review M2 (2026-12-04 rules): REBOOT is refused (no restart) while the adapter itself transmits (polling / gate) or the
 * window is closed; an accepted REBOOT is cancelled if the adapter starts transmitting before it is executed. A running car
 * (14.2 V, traffic, core awake) is NOT a reason any more. */
static void ota_reboot_refused_while_unsafe(void)
{
    update_to_ready();
    cn_ota_env_t e = env_good();
    e.polling = true;
    ota_glue_set_env(&e);
    CN_ASSERT_EQ(send_op(3, CN_OTA_OP_REBOOT), 0);
    CN_ASSERT_EQ(step(), 0);                                    /* no restart */
    CN_ASSERT_EQ(s_ota.state, CN_OTA_ST_READY);
    CN_ASSERT(!s_ota.window_open);                              /* the tick closed it too */
    fake_advance_ms(CN_OTA_REBOOT_DELAY_MS + 10u);
    CN_ASSERT_EQ(step(), 0);
    e = env_good();
    ota_glue_set_env(&e);
    CN_ASSERT_EQ(send_op(3, CN_OTA_OP_REBOOT), 0);              /* quiet again, but the window stays closed */
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(s_ota.last_err, CN_OTA_ERR_WINDOW_CLOSED);
    fake_advance_ms(CN_OTA_REBOOT_DELAY_MS + 10u);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(fk.restarts, 0);
    /* accepted, then the adapter starts transmitting within the 500 ms: cancelled */
    update_to_ready();
    CN_ASSERT_EQ(send_op(3, CN_OTA_OP_REBOOT), 0);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT(s_ota.reboot_due);
    e = env_good();
    e.v12_mv = 14200;
    e.polling = true;
    ota_glue_set_env(&e);
    fake_advance_ms(CN_OTA_REBOOT_DELAY_MS + 10u);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(fk.restarts, 0);
    CN_ASSERT_EQ(s_ota.state, CN_OTA_ST_READY);
}

/* review M4: while an image is on trial or activated, the sleep entry becomes a TXD-recessive reset (the bootloader's
 * deep-sleep fast boot would skip the rollback / the new image) */
static void ota_sleep_entry_resets_while_pending_or_activated(void)
{
#ifndef CONFIG_CARNAV_MOCK_CAN
    /* activated in this boot */
    update_to_ready();
    CN_ASSERT(ota_glue_reset_instead_of_sleep());
    int holds = fake_count("gpio_hold_en");
    CN_ASSERT_EQ(glue_main_sleep(), 1);                         /* restart, not deep sleep */
    CN_ASSERT_EQ(fk.deep_sleeps, 0);
    CN_ASSERT(fake_count("gpio_hold_en") > holds);              /* through the HAL reset hook: TXD held recessive */
    CN_ASSERT_EQ(fk.tx_calls, 0);
    /* on trial */
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    fk.ota_running = 1;
    fk.ota_pending = true;
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(ota_glue_pending_verify());
    CN_ASSERT_EQ(glue_main_sleep(), 1);
    CN_ASSERT_EQ(fk.deep_sleeps, 0);
    /* neither: a normal deep sleep */
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(!ota_glue_reset_instead_of_sleep());
    CN_ASSERT_EQ(glue_main_sleep(), 3);
    CN_ASSERT_EQ(fk.deep_sleeps, 1);
#else
    /* the mock build never deep-sleeps (CONFIG_CARNAV_MOCK_SLEEP_REBOOT: restart), so the rule holds by construction */
    update_to_ready();
    CN_ASSERT(ota_glue_reset_instead_of_sleep());
    CN_ASSERT_EQ(glue_main_sleep(), 1);
    CN_ASSERT_EQ(fk.deep_sleeps, 0);
#endif
}

static void ota_car_traffic_does_not_close_the_window_from_the_owner_snapshot(void)
{
#ifdef CONFIG_CARNAV_MOCK_CAN
    /* mock scenario 2 (wake-up): quiet for 10 s, then 400 frames/s and 14.2 V: since 2026-12-04 that does NOT close it
     * (only the adapter itself transmitting does) */
    boot_with_window();
    CN_ASSERT(s_ota.window_open);
    CN_ASSERT_EQ(glue_main_owner(50), 2);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT(s_ota.window_open);                               /* quiet part of the scenario */
    CN_ASSERT_EQ(glue_main_owner(150), 2);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT(s_ota.window_open);                               /* 14.2 V + traffic: still open */
#else
    /* real mode, quiet bus: the window stays open, but BEGIN no longer waits for quiet or sleep (2026-12-04) */
    boot_with_window();
    CN_ASSERT_EQ(glue_main_owner(20), 2);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT(s_ota.window_open);
    CN_ASSERT_EQ(fk.tx_calls, 0);
#endif
    CN_ASSERT_EQ(fk.ota_set_boot_calls, 0);
}

static void ota_selftest_confirms_pending_image_and_raises_floor(void)
{
    fake_nvs_wipe();
    glue_main_world(ESP_RST_POWERON, 14200);                    /* power-on only so the phone can pair in this test (10r: an awake car: the lock gate would refuse the write at 12.4 V) */
    fk.ota_running = 1;
    fk.ota_pending = true;
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(ota_glue_pending_verify());
    CN_ASSERT(!s_ota.window_open);
    glue_main_phone_bonds(3);
#ifdef CONFIG_CARNAV_MOCK_CAN
    CN_ASSERT_EQ(glue_main_owner(150), 2);                      /* 10r: the mock scenario starts asleep at 12.45 V: the lock gate refuses requests until the DC/DC is on */
#endif
    static const uint8_t prof[2] = { 0x01, 0x01 };
    CN_ASSERT_EQ(glue_ble_write_ctl(3, prof, 2), 0);
    CN_ASSERT_EQ(glue_main_owner(2), 2);
    CN_ASSERT_EQ(glue_main_profile(), 0);                       /* refused while the image is on trial */
    CN_ASSERT_EQ(fk.ota_valid_calls, 0);
    CN_ASSERT_EQ(glue_main_owner(150), 2);                      /* 15 s: v2 confirmed here, v3 needs >= 60 s */
    CN_ASSERT_EQ(fk.ota_valid_calls, 0);
    CN_ASSERT(ota_glue_pending_verify());
    CN_ASSERT_EQ(glue_main_owner(500), 2);                      /* > 60 s uptime, > 500 loops, secure link seen */
    CN_ASSERT_EQ(fk.ota_valid_calls, 1);
    CN_ASSERT(!ota_glue_pending_verify());
    uint32_t mv = 0;
    CN_ASSERT(fake_nvs_get("cn_ota", "minv", &mv));
    CN_ASSERT_EQ(mv, CN_FW_VERSION_NUM);
    CN_ASSERT_EQ(fk.ota_invalid_calls, 0);
#ifdef CONFIG_CARNAV_MOCK_CAN
    CN_ASSERT_EQ(glue_ble_write_ctl(3, prof, 2), 0);
    CN_ASSERT_EQ(glue_main_owner(2), 2);
    CN_ASSERT_EQ(glue_main_profile(), 1);                       /* accepted after the confirmation */
#endif
}

static cn_ota_selftest_in_t g_in;
static void run_selftest(void)
{
    (void)ota_glue_selftest_step(&g_in);
}

static void ota_selftest_failure_rolls_back(void)
{
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    fk.ota_running = 1;
    fk.ota_pending = true;
    CN_ASSERT_EQ(glue_main_app(), 0);
    memset(&g_in, 0, sizeof g_in);
    g_in.uptime_ms = 20000;
    g_in.core_init_ok = true;
    g_in.owner_loops = 200;
    g_in.ble_synced = true;
    g_in.ble_secure_seen = true;
    g_in.can_tx_attempts = 1;                                   /* the new image tried to transmit */
    int holds = fake_count("gpio_hold_en");
    CN_ASSERT_EQ(glue_call(run_selftest), 0);                   /* marked invalid, restart posted (review L2) */
    CN_ASSERT(glue_main_reset_requested());
    CN_ASSERT_EQ(glue_main_owner(1), 1);                        /* the owner task restarts: rollback */
    CN_ASSERT_EQ(fk.ota_invalid_calls, 1);
    CN_ASSERT_EQ(fake_count("esp_ota_mark_app_invalid_rollback_and_reboot"), 0);   /* review L3: not the plain restart */
#ifndef CONFIG_CARNAV_MOCK_CAN
    CN_ASSERT(fake_count("gpio_hold_en") > holds);              /* the HAL reset hook ran: TXD held recessive */
#else
    (void)holds;
#endif
    CN_ASSERT_EQ(fk.ota_valid_calls, 0);
    uint32_t mv = 0;
    CN_ASSERT(!fake_nvs_get("cn_ota", "minv", &mv));            /* floor NOT raised */
}

/* review M3: an image whose BLE host never synced is not confirmed, and rolls back at the deadline */
static void ota_selftest_needs_ble_really_up(void)
{
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    fk.ota_running = 1;
    fk.ota_pending = true;
    CN_ASSERT_EQ(glue_main_app(), 0);                           /* ble_gatt_start returned OK ... */
    CN_ASSERT_EQ(glue_main_owner(900), 2);                      /* ... but on_sync never ran: 90 s, not confirmed */
    CN_ASSERT_EQ(fk.ota_valid_calls, 0);
    CN_ASSERT(ota_glue_pending_verify());
    CN_ASSERT_EQ(glue_main_owner(1000), 1);                     /* deadline 180 s: rollback restart */
    CN_ASSERT_EQ(fk.ota_invalid_calls, 1);
    CN_ASSERT_EQ(fk.ota_valid_calls, 0);
    /* synced and advertising, no phone: confirmed once advertising ran >= 30 s and uptime >= 60 s */
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    fk.ota_running = 1;
    fk.ota_pending = true;
    fk.n_bonds = 1;                                             /* the owner's bond: advertising with the accept list */
    CN_ASSERT_EQ(glue_main_app(), 0);
    ble_hs_cfg.sync_cb();
    ble_gatt_health_t h;
    ble_gatt_health(&h);
    CN_ASSERT(h.synced);
    CN_ASSERT(!h.secure_seen);
    CN_ASSERT_EQ(glue_main_owner(650), 2);
    CN_ASSERT_EQ(fk.ota_valid_calls, 1);
}

/* second review M2: while a session exists (also PAUSED after a link loss) the core is held awake: with no phone the core
 * would deep-sleep after 10 min of quiet uptime and kill the session (and the documented 60 s resume); now it does not, and
 * the hold ends with the session (at most CN_OTA_SESSION_MAX_MS) */
static void ota_session_holds_off_deep_sleep(void)
{
#ifndef CONFIG_CARNAV_MOCK_CAN
    CN_ASSERT(load_vec(VEC_BIG));
    boot_with_window();                                         /* quiet bus from boot, phone connected */
    CN_ASSERT_EQ(glue_main_owner(3000), 2);                     /* 5 min of quiet uptime (phone: 30 min limit) */
    s_ota.cfg.keys = g_k;
    cn_ota_env_t e = env_good();
    ota_glue_set_env(&e);
    CN_ASSERT_EQ(send_begin(3), 0);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT(ota_glue_busy());
    glue_ble_disconnect(3);                                     /* the phone goes away: the session is PAUSED */
    CN_ASSERT_EQ(glue_main_owner(3), 2);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(s_ota.state, CN_OTA_ST_PAUSED);
    CN_ASSERT(glue_main_hold_awake());
    for (int i = 0; i < 54; i++) {                              /* 9 more minutes: 14 min of quiet, no phone */
        CN_ASSERT_EQ(glue_main_owner(100), 2);                  /* no deep sleep (v3 slept at 10 min) */
        s_ota.last_activity_ms = now_ms();                      /* stand-in for a phone that resumes now and then */
        CN_ASSERT_EQ(step(), 0);
        CN_ASSERT(ota_glue_busy());
    }
    CN_ASSERT_EQ(fk.deep_sleeps, 0);
    CN_ASSERT_EQ(fk.tx_calls, 0);
    /* the 10 min session limit ends it; the hold is released and the core sleeps again */
    int r = 2;
    for (int i = 0; i < 30 && r == 2; i++) {
        r = glue_main_owner(100);
        if (r == 2) {
            CN_ASSERT_EQ(step(), 0);
        }
    }
    CN_ASSERT_EQ(r, 3);
    CN_ASSERT(!ota_glue_busy());
    CN_ASSERT_EQ(fk.ota_set_boot_calls, 0);
#endif
}

/* second review L3: at MTU 196 a full 8192-byte window is 45 chunks of 183 bytes: all of them fit in the queue */
static void ota_full_window_at_mtu_196_fits_the_queue(void)
{
    CN_ASSERT(load_vec(VEC_BIG));
    boot_with_window();
    s_ota.cfg.keys = g_k;
    cn_ota_env_t e = env_good();
    ota_glue_set_env(&e);
    uint8_t m[CN_OTA_BEGIN_LEN];
    m[0] = CN_OTA_OP_BEGIN;
    memcpy(&m[1], g_pkg, CN_OTA_HDR_LEN);
    memcpy(&m[1 + CN_OTA_HDR_LEN], &g_pkg[g_pkg_len - CN_OTA_SIG_LEN], CN_OTA_SIG_LEN);
    CN_ASSERT_EQ(ota_glue_ble_ctl(m, sizeof m, 196), 0);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(s_ota.chunk_max, 183);
    CN_ASSERT(OTA_Q_DEPTH >= 48u);
    uint32_t ilen = (uint32_t)(g_pkg_len - CN_OTA_HDR_LEN - CN_OTA_SIG_LEN);   /* 5064: < one window */
    const uint8_t *img = &g_pkg[CN_OTA_HDR_LEN];
    uint16_t seq = 0;
    uint32_t off = 0;
    unsigned n = 0;
    while (off < ilen) {                                        /* the whole image (28 chunks) without a single step ... */
        uint32_t len = ilen - off < 183u ? ilen - off : 183u;
        uint8_t b[CN_OTA_CHUNK_PREFIX + 183];
        b[0] = (uint8_t)seq;
        b[1] = (uint8_t)(seq >> 8);
        uint32_t c = cn_ota_crc32(&img[off], len);
        for (int i = 0; i < 4; i++) {
            b[2 + i] = (uint8_t)(off >> (8 * i));
            b[6 + i] = (uint8_t)(c >> (8 * i));
        }
        memcpy(&b[CN_OTA_CHUNK_PREFIX], &img[off], len);
        ota_glue_ble_data(b, CN_OTA_CHUNK_PREFIX + len);
        off += len;
        seq++;
        n++;
    }
    /* ... plus filler chunks (duplicates of the first one) up to a full 45-chunk window: still no drop */
    while (n < 45u) {
        uint8_t b[CN_OTA_CHUNK_PREFIX + 183];
        uint32_t c = cn_ota_crc32(img, 183);
        memset(b, 0, CN_OTA_CHUNK_PREFIX);
        for (int i = 0; i < 4; i++) {
            b[6 + i] = (uint8_t)(c >> (8 * i));
        }
        memcpy(&b[CN_OTA_CHUNK_PREFIX], img, 183);
        ota_glue_ble_data(b, sizeof b);
        n++;
    }
    for (unsigned i = 0; i < 50u; i++) {
        CN_ASSERT_EQ(step(), 0);
    }
    CN_ASSERT_EQ(s_ota.next_offset, ilen);                      /* nothing was dropped */
    CN_ASSERT_EQ(s_ota.n_gap, 0u);
    CN_ASSERT_EQ(s_ota.n_dup, 45u - 28u);
}

/* second review L4: advertising time is cumulative (a stranger connecting every 20 s cannot keep it below 30 s), and the
 * self-test needs the OTA service structurally present */
static void ota_selftest_adv_cumulative_and_service_check(void)
{
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    fk.ota_running = 1;
    fk.ota_pending = true;
    fk.n_bonds = 1;
    CN_ASSERT_EQ(glue_main_app(), 0);
    ble_hs_cfg.sync_cb();
    for (int i = 0; i < 4; i++) {                               /* 4 x (15 s advertising, then a non-bonded connect) */
        CN_ASSERT_EQ(glue_main_owner(150), 2);
        glue_ble_connect(9);
        glue_ble_disconnect(9);
    }
    ble_gatt_health_t h;
    ble_gatt_health(&h);
    CN_ASSERT(h.adv_ms >= 55000u);                              /* v3 reset it at every connect: max 15 s */
    CN_ASSERT(h.ota_service);
    CN_ASSERT(!h.secure_seen);
    CN_ASSERT_EQ(fk.ota_valid_calls, 1);                        /* confirmed (60 s, 30 s cumulative advertising) */
    /* without the OTA hooks the image is never confirmed and rolls back at the deadline */
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    fk.ota_running = 1;
    fk.ota_pending = true;
    fk.n_bonds = 1;
    CN_ASSERT_EQ(glue_main_app(), 0);
    ((ble_gatt_cfg_t *)glue_ble_cfg())->ota_info = NULL;        /* stand-in for a build whose OTA service is broken */
    ble_hs_cfg.sync_cb();
    CN_ASSERT_EQ(glue_main_owner(900), 2);
    CN_ASSERT_EQ(fk.ota_valid_calls, 0);
    CN_ASSERT_EQ(glue_main_owner(1000), 1);                     /* deadline: rollback */
    CN_ASSERT_EQ(fk.ota_invalid_calls, 1);
}

static void ota_poll_profile_refused_during_a_session(void)
{
    fake_nvs_wipe();
    fake_nvs_set("carnav", "pc", 1u);
    glue_main_world(ESP_RST_POWERON, 14200);                    /* 10r: an awake car (the lock gate would refuse the write at 12.4 V before the OTA rule is reached) */
    CN_ASSERT_EQ(glue_main_app(), 0);
    glue_main_phone_bonds(3);
#ifdef CONFIG_CARNAV_MOCK_CAN
    CN_ASSERT_EQ(glue_main_owner(150), 2);                      /* 10r: the mock scenario starts asleep: the lock gate refuses requests until the DC/DC is on */
#endif
    s_busy = true;                                              /* a session is running */
    static const uint8_t prof[2] = { 0x01, 0x01 };
    CN_ASSERT_EQ(glue_ble_write_ctl(3, prof, 2), 0);
    CN_ASSERT_EQ(glue_main_owner(2), 2);
    CN_ASSERT_EQ(glue_main_profile(), 0);
    CN_ASSERT_EQ(fk.ota_set_boot_calls, 0);
}

/* ------------------------------------------------------------------ round 3 */

static uint32_t g_adv_ms;
static void advance_time(void)
{
    fake_advance_ms(g_adv_ms);
}

static void boot_pending_image(void)
{
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    fk.ota_running = 1;
    fk.ota_pending = true;
}

static cn_ota_selftest_in_t pass_inputs(void)
{
    cn_ota_selftest_in_t in;
    memset(&in, 0, sizeof in);
    in.uptime_ms = 70000;
    in.core_init_ok = true;
    in.owner_loops = 700;
    in.ble_synced = true;
    in.ble_secure_seen = true;
    in.ota_service_ok = true;
    return in;
}

static cn_ota_selftest_in_t g_pass;
static void run_pass_step(void)
{
    (void)ota_glue_selftest_step(&g_pass);
}

/* M3: a PENDING_VERIFY image whose owner task hangs (never runs its 180 s self-test, never feeds anything) is rolled back by
 * the independent timer: invalid mark + posted restart at deadline + margin, plain restart 2 s later (the hung owner task does
 * not execute the post). A condemned image is not confirmed any more. */
static void ota_rollback_timer_rolls_back_when_the_owner_task_hangs(void)
{
    boot_pending_image();
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(s_pending);
    fake_timer_t *t = fake_timer("cn_ota_wd");
    CN_ASSERT(t != NULL && t->armed);
    if (t == NULL) {
        return;
    }
    CN_ASSERT(t->due_us >= (uint64_t)(CN_OTA_SELFTEST_DEADLINE_MS + OTA_WD_MARGIN_MS) * 1000u &&
              t->due_us < (uint64_t)(CN_OTA_SELFTEST_DEADLINE_MS + OTA_WD_MARGIN_MS) * 1000u + 1000u);
    /* nobody runs the owner task: time passes */
    fake_advance_ms(100000);
    CN_ASSERT_EQ(fk.ota_invalid_calls, 0);
    fake_advance_ms(84000);                                     /* 189 s: the owner's own deadline (180 s) has long passed */
    CN_ASSERT_EQ(fk.ota_invalid_calls, 0);
    CN_ASSERT_EQ(fk.restarts, 0);
    g_adv_ms = 1500;
    CN_ASSERT_EQ(glue_call(advance_time), 0);                   /* 190.5 s: stage 1 */
    CN_ASSERT_EQ(fk.ota_invalid_calls, 1);
    CN_ASSERT(glue_main_reset_requested());                     /* posted through the HAL hook path ... */
    CN_ASSERT_EQ(fk.restarts, 0);                               /* ... which a hung owner task never executes */
    g_pass = pass_inputs();                                     /* a late PASS must not confirm the condemned image */
    CN_ASSERT_EQ(glue_call(run_pass_step), 0);
    CN_ASSERT_EQ(fk.ota_valid_calls, 0);
    CN_ASSERT(s_pending);
    g_adv_ms = 2100;
    CN_ASSERT_EQ(glue_call(advance_time), 1);                   /* stage 2: plain esp_restart */
    CN_ASSERT_EQ(fk.restarts, 1);
    CN_ASSERT_EQ(fk.ota_invalid_calls, 1);
}

/* the timer stands down for a confirmed image (the self-test passed), and for an image with no previous image to roll back to */
static void ota_rollback_timer_stands_down_after_the_confirmation(void)
{
#ifndef CONFIG_CARNAV_MOCK_CAN
    fake_nvs_wipe();
    glue_main_world(ESP_RST_POWERON, 12400);
    fk.ota_running = 1;
    fk.ota_pending = true;
    CN_ASSERT_EQ(glue_main_app(), 0);
    glue_main_phone_bonds(3);
    CN_ASSERT_EQ(glue_main_owner(150), 2);
    CN_ASSERT_EQ(glue_main_owner(500), 2);
    CN_ASSERT_EQ(fk.ota_valid_calls, 1);
    CN_ASSERT(!s_pending);
    fake_timer_t *t = fake_timer("cn_ota_wd");
    CN_ASSERT(t != NULL && !t->armed);
    g_adv_ms = 400000;
    CN_ASSERT_EQ(glue_call(advance_time), 0);
    CN_ASSERT_EQ(fk.ota_invalid_calls, 0);
    CN_ASSERT_EQ(fk.restarts, 0);
#endif
    /* a confirmed (non-pending) image arms no timer at all */
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(fake_timer("cn_ota_wd") == NULL);
    /* nothing to roll back to: the timer does nothing harmful and a PASS may still confirm */
    boot_pending_image();
    fk.ota_mark_invalid_fails = true;
    CN_ASSERT_EQ(glue_main_app(), 0);
    g_adv_ms = 191000;
    CN_ASSERT_EQ(glue_call(advance_time), 0);
    CN_ASSERT_EQ(fk.restarts, 0);
    CN_ASSERT(!glue_main_reset_requested());
    CN_ASSERT(s_pending);
    g_pass = pass_inputs();
    CN_ASSERT_EQ(glue_call(run_pass_step), 0);
    CN_ASSERT_EQ(fk.ota_valid_calls, 1);
    CN_ASSERT(!s_pending);
}

/* I3: an image without a parseable fw-info record is still rolled back by a failed self-test (the trial state is recorded first) */
static void ota_pending_image_without_fwinfo_still_rolls_back(void)
{
    boot_pending_image();
    CN_ASSERT_EQ(ota_glue_start(NULL, false, NULL), ESP_FAIL);
    CN_ASSERT(s_pending);
    CN_ASSERT(fake_timer("cn_ota_wd") != NULL && fake_timer("cn_ota_wd")->armed);
    memset(&g_in, 0, sizeof g_in);
    g_in.uptime_ms = CN_OTA_SELFTEST_DEADLINE_MS;
    CN_ASSERT_EQ(glue_call(run_selftest), 1);                   /* no hook: plain restart after marking the image invalid */
    CN_ASSERT_EQ(fk.ota_invalid_calls, 1);
    CN_ASSERT_EQ(fk.ota_valid_calls, 0);
}

/* M3 / L4 / L8: the bounded hold */
static void ota_hold_awake_is_bounded(void)
{
    /* trial hold: a PENDING_VERIFY image holds the core awake until its deadline + margin, then no more */
    boot_pending_image();
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(ota_glue_hold_awake());
    g_adv_ms = 100000;
    CN_ASSERT_EQ(glue_call(advance_time), 0);
    CN_ASSERT(ota_glue_hold_awake());
    s_pending = false;                                          /* confirmed */
    CN_ASSERT(!ota_glue_hold_awake());
    s_pending = true;
    g_adv_ms = 90000;
    CN_ASSERT_EQ(glue_call(advance_time), 0);                   /* the rollback timer's stage 1 fired on the way */
    CN_ASSERT(!ota_glue_hold_awake());                          /* past 190 s the trial no longer holds */
    /* session hold: needs a live OTA task (heartbeat) and ends at the session limit + 30 s */
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(!ota_glue_hold_awake());
    s_busy = true;
    s_beat_ms = now_ms();
    CN_ASSERT(ota_glue_hold_awake());                           /* the hold starts here */
    for (int i = 0; i < 640; i++) {
        fake_advance_ms(1000);
        s_beat_ms = now_ms();                                   /* a healthy OTA task */
        bool h = ota_glue_hold_awake();
        CN_ASSERT_EQ(h, (i + 1) * 1000u < CN_OTA_SESSION_MAX_MS + 30000u);
    }
    s_busy = false;                                             /* the session ends: the cut is lifted for the next one */
    CN_ASSERT(!ota_glue_hold_awake());
    s_busy = true;
    s_beat_ms = now_ms();
    CN_ASSERT(ota_glue_hold_awake());
    fake_advance_ms(14000);
    CN_ASSERT(ota_glue_hold_awake());                           /* heartbeat 14 s old: alive */
    fake_advance_ms(1000);
    CN_ASSERT(!ota_glue_hold_awake());                          /* 15 s without a heartbeat: the OTA task hangs, no hold */
    s_busy = false;
    CN_ASSERT(!ota_glue_hold_awake());                          /* (the owner loop evaluates it every tick: the cut is lifted) */
    /* a queued BEGIN counts, with the same heartbeat bound */
    s_beat_ms = now_ms();
    s_begin_q = 1;
    CN_ASSERT(ota_glue_hold_awake());
    fake_advance_ms(15000);
    CN_ASSERT(!ota_glue_hold_awake());
    s_begin_q = 0;
    CN_ASSERT(!ota_glue_hold_awake());
}

/* round 4 N1: the OTA task publishes a heartbeat that is NEWER than the owner task's clock reading (it ran on the other core
 * between the owner's two reads): now - beat must not wrap and cut the hold for the rest of the session. (Reviewer's repro.) */
static void r4_ota_heartbeat_newer_than_the_owner_clock_does_not_cut_the_hold(void)
{
    fake_nvs_wipe();
    glue_main_world(ESP_RST_SW, 12400);
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(!ota_glue_hold_awake());
    s_busy = true;
    s_beat_ms = now_ms() + 1;                                   /* one millisecond in the owner's future */
    CN_ASSERT(ota_glue_hold_awake());
    fake_advance_ms(100);
    s_beat_ms = now_ms() + 3;
    CN_ASSERT(ota_glue_hold_awake());                           /* and it stays held: the cut would be permanent */
    fake_advance_ms(100);
    s_beat_ms = now_ms();                                       /* a fresh heartbeat 100 ms later */
    CN_ASSERT(ota_glue_hold_awake());
    fake_advance_ms(14000);
    CN_ASSERT(ota_glue_hold_awake());                           /* the real staleness bound still works (14 s old: alive) ... */
    fake_advance_ms(1000);
    CN_ASSERT(!ota_glue_hold_awake());                          /* ... 15 s: the OTA task hangs */
    s_busy = false;
    CN_ASSERT(!ota_glue_hold_awake());
}

/* round 4 N2: ABORT then BEGIN inside one owner tick (the owner never sees the idle gap): the new session must get its own hold
 * time, not the old session's start. Session A runs 5 min, session B starts; the old start would cut B 329 s into B. */
static void r4_ota_back_to_back_session_restarts_the_hold(void)
{
    CN_ASSERT(load_vec(VEC_BIG));
    boot_with_window();
    s_ota.cfg.keys = g_k;
    cn_ota_env_t e = env_good();
    ota_glue_set_env(&e);
    CN_ASSERT_EQ(send_begin(3), 0);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(s_ota.state, CN_OTA_ST_RECEIVING);
    CN_ASSERT(ota_glue_hold_awake());
    for (int i = 0; i < 300; i++) {                             /* session A: 5 minutes, the owner evaluates the hold every second */
        fake_advance_ms(1000);
        s_ota.last_activity_ms = now_ms();
        CN_ASSERT_EQ(step(), 0);
        CN_ASSERT(ota_glue_hold_awake());
    }
    CN_ASSERT_EQ(send_op(3, CN_OTA_OP_ABORT), 0);               /* ABORT and the new BEGIN: no owner evaluation in between */
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT(!s_pub_active);
    CN_ASSERT_EQ(send_begin(3), 0);
    CN_ASSERT_EQ(step(), 0);
    CN_ASSERT_EQ(s_ota.state, CN_OTA_ST_RECEIVING);
    CN_ASSERT(ota_glue_busy());
    for (int i = 0; i < 400; i++) {                             /* session B: held for 400 s (the old start would cut it at 330 s) */
        CN_ASSERT(ota_glue_hold_awake());
        fake_advance_ms(1000);
        s_ota.last_activity_ms = now_ms();
        CN_ASSERT_EQ(step(), 0);
    }
    CN_ASSERT(ota_glue_busy());
    CN_ASSERT(ota_glue_hold_awake());
}

/* round 4 N3: a task that could not be subscribed to the task watchdog is reported, and the self-test of a PENDING_VERIFY image
 * then fails (rollback) instead of confirming an image whose hung-task reset does not work */
static void r4_ota_task_watchdog_arm_failure_fails_the_self_test(void)
{
    boot_pending_image();
    CN_ASSERT_EQ(glue_main_app(), 0);
    CN_ASSERT(!s_wdt_fail);
    ota_glue_wdt_report("test", ESP_OK);
    CN_ASSERT(!s_wdt_fail);                                     /* success is silent */
    fk.wdt_add_err = ESP_ERR_INVALID_STATE;                     /* the TWDT is not initialised */
    CN_ASSERT_EQ(glue_main_owner(3), 2);                        /* the owner task subscribes: fails, remembered */
    CN_ASSERT(s_wdt_fail);
    g_pass = pass_inputs();                                     /* every other input says PASS */
    CN_ASSERT_EQ(glue_call(run_pass_step), 0);
    CN_ASSERT_EQ(fk.ota_valid_calls, 0);                        /* not confirmed ... */
    CN_ASSERT_EQ(fk.ota_invalid_calls, 1);                      /* ... rolled back */
    CN_ASSERT(glue_main_reset_requested());
    /* the OTA task's own subscription goes through the same path */
    s_wdt_fail = false;
    ota_glue_wdt_report("OTA task", fk.wdt_add_err);
    CN_ASSERT(s_wdt_fail);
}

#ifndef CONFIG_CARNAV_MOCK_CAN
static void beat_hook(void)
{
    s_beat_ms = now_ms();                                       /* a live OTA task that has not processed anything yet */
}

/* L4: a REQUEST_ADAPTER_SLEEP in the first minute of a new image no longer rolls the good update back: the sleep is deferred
 * until the self-test is resolved, then it happens (the request stays latched in the core) */
static void ota_early_sleep_request_is_deferred_while_the_image_is_on_trial(void)
{
    fake_nvs_wipe();
    glue_main_world(ESP_RST_POWERON, 12400);
    fk.ota_running = 1;
    fk.ota_pending = true;
    CN_ASSERT_EQ(glue_main_app(), 0);
    glue_main_phone_bonds(3);
    CN_ASSERT_EQ(glue_main_owner(50), 2);
    CN_ASSERT_EQ(glue_main_state(), 1);                         /* CN_ST_LISTEN_ONLY_ASLEEP */
    static const uint8_t slp[1] = { CN_CTL_OP_REQUEST_ADAPTER_SLEEP };
    CN_ASSERT_EQ(glue_ble_write_ctl(3, slp, 1), 0);
    CN_ASSERT_EQ(glue_main_owner(20), 2);                       /* v3.1: reset instead of sleep = rollback of a good image */
    CN_ASSERT(glue_main_hold_awake());
    CN_ASSERT_EQ(fk.restarts, 0);
    CN_ASSERT_EQ(fk.deep_sleeps, 0);
    CN_ASSERT_EQ(fk.ota_invalid_calls, 0);
    CN_ASSERT(ota_glue_pending_verify());
    int r = 2;
    for (int i = 0; i < 20 && r == 2; i++) {                    /* the self-test passes at >= 60 s; then the sleep happens */
        r = glue_main_owner(50);
    }
    CN_ASSERT_EQ(r, 3);
    CN_ASSERT_EQ(fk.deep_sleeps, 1);
    CN_ASSERT_EQ(fk.ota_valid_calls, 1);                        /* confirmed first ... */
    CN_ASSERT_EQ(fk.ota_invalid_calls, 0);                      /* ... never rolled back */
    CN_ASSERT(!ota_glue_pending_verify());
    CN_ASSERT_EQ(fk.restarts, 0);
    CN_ASSERT_EQ(fk.tx_calls, 0);
}

/* L8: a BEGIN that is queued but not yet processed holds the core awake already, so a quiet-sleep decision in the same 100 ms
 * cannot kill the session; without the BEGIN the same instant sleeps. The hold is bounded: an OTA task that stops answering
 * (heartbeat) releases it (M3). */
static void ota_queued_begin_defers_the_quiet_sleep_and_a_hung_ota_task_cannot_hold_it(void)
{
    int n_ctl = 0;                                               /* iterations before the sleeping one (control run) */
    for (int with_begin = 0; with_begin < 2; with_begin++) {
        CN_ASSERT(load_vec(VEC_BIG));
        boot_with_window();
        s_ota.cfg.keys = g_k;
        cn_ota_env_t e = env_good();
        ota_glue_set_env(&e);
        fk.tick_hook = beat_hook;
        CN_ASSERT_EQ(glue_main_owner(17990), 2);                 /* 29 min 59 s of quiet uptime; the limit is 30 min with a phone */
        if (!with_begin) {
            /* control: without a BEGIN the core sleeps at this instant; count the iterations up to the sleeping one */
            while (n_ctl < 200 && glue_main_owner(1) == 2) {
                n_ctl++;
            }
            CN_ASSERT(n_ctl < 200);
            CN_ASSERT_EQ(fk.deep_sleeps, 1);
            fk.tick_hook = NULL;
            continue;
        }
        /* the same run, but a BEGIN is queued right BEFORE the iteration in which the core decides to sleep: the hold must
         * already see it (it is set immediately before cn_fsm_tick, so there is no gap) */
        CN_ASSERT(n_ctl > 0);
        CN_ASSERT_EQ(glue_main_owner(n_ctl), 2);
        CN_ASSERT_EQ(send_begin(3), 0);                          /* queued, the OTA task has not looked at it */
        CN_ASSERT_EQ(s_begin_q, 1);
        CN_ASSERT(!ota_glue_busy());
        CN_ASSERT_EQ(glue_main_owner(1), 2);                     /* held: no sleep in the very iteration that would have slept */
        CN_ASSERT_EQ(fk.deep_sleeps, 0);
        CN_ASSERT(glue_main_hold_awake());
        CN_ASSERT_EQ(glue_main_owner(30), 2);
        fk.tick_hook = NULL;
        ota_glue_set_env(&e);
        cn_ota_open_window(&s_ota, now_ms(), CN_OTA_WINDOW_MS);  /* (the 15 min window of the boot has expired by now) */
        CN_ASSERT_EQ(step(), 0);                                 /* the OTA task processes it: a session */
        CN_ASSERT_EQ(s_begin_q, 0);
        CN_ASSERT(ota_glue_busy());
        CN_ASSERT_EQ(s_ota.state, CN_OTA_ST_RECEIVING);
        /* the OTA task now hangs (no more steps): after the heartbeat limit the core is no longer held and sleeps */
        CN_ASSERT_EQ(glue_main_owner(100), 2);                   /* 10 s: still held */
        CN_ASSERT(glue_main_hold_awake());
        int rr = 2;
        for (int i = 0; i < 20 && rr == 2; i++) {
            rr = glue_main_owner(10);
        }
        CN_ASSERT_EQ(rr, 3);                                     /* released and slept */
        CN_ASSERT_EQ(fk.deep_sleeps, 1);
        CN_ASSERT_EQ(fk.tx_calls, 0);
    }
}
#endif

const cn_test_case_t glue_suite_ota[] = {
    { "ota_window_opens_only_on_the_gesture", ota_window_opens_only_on_the_gesture },
    { "ota_ble_service_status_info_and_att_errors", ota_ble_service_status_info_and_att_errors },
    { "ota_production_keys_empty_refuses_begin", ota_production_keys_empty_refuses_begin },
    { "ota_full_update_through_ble_then_reboot", ota_full_update_through_ble_then_reboot },
    { "ota_reboot_refused_while_unsafe", ota_reboot_refused_while_unsafe },
    { "ota_sleep_entry_resets_while_pending_or_activated", ota_sleep_entry_resets_while_pending_or_activated },
    { "ota_selftest_needs_ble_really_up", ota_selftest_needs_ble_really_up },
    { "ota_session_holds_off_deep_sleep", ota_session_holds_off_deep_sleep },
    { "ota_full_window_at_mtu_196_fits_the_queue", ota_full_window_at_mtu_196_fits_the_queue },
    { "ota_selftest_adv_cumulative_and_service_check", ota_selftest_adv_cumulative_and_service_check },
    { "ota_car_traffic_does_not_close_the_window", ota_car_traffic_does_not_close_the_window_from_the_owner_snapshot },
    { "ota_selftest_confirms_pending_image", ota_selftest_confirms_pending_image_and_raises_floor },
    { "ota_selftest_failure_rolls_back", ota_selftest_failure_rolls_back },
    { "ota_poll_profile_refused_during_a_session", ota_poll_profile_refused_during_a_session },
    { "ota_rollback_timer_rolls_back_when_the_owner_task_hangs", ota_rollback_timer_rolls_back_when_the_owner_task_hangs },
    { "ota_rollback_timer_stands_down_after_the_confirmation", ota_rollback_timer_stands_down_after_the_confirmation },
    { "ota_pending_image_without_fwinfo_still_rolls_back", ota_pending_image_without_fwinfo_still_rolls_back },
    { "ota_hold_awake_is_bounded", ota_hold_awake_is_bounded },
    { "r4_ota_heartbeat_newer_than_the_owner_clock_does_not_cut_the_hold", r4_ota_heartbeat_newer_than_the_owner_clock_does_not_cut_the_hold },
    { "r4_ota_back_to_back_session_restarts_the_hold", r4_ota_back_to_back_session_restarts_the_hold },
    { "r4_ota_task_watchdog_arm_failure_fails_the_self_test", r4_ota_task_watchdog_arm_failure_fails_the_self_test },
#ifndef CONFIG_CARNAV_MOCK_CAN
    { "ota_early_sleep_request_is_deferred_while_the_image_is_on_trial", ota_early_sleep_request_is_deferred_while_the_image_is_on_trial },
    { "ota_queued_begin_defers_the_quiet_sleep_and_a_hung_ota_task_cannot_hold_it", ota_queued_begin_defers_the_quiet_sleep_and_a_hung_ota_task_cannot_hold_it },
#endif
};
const size_t glue_suite_ota_n = sizeof glue_suite_ota / sizeof glue_suite_ota[0];
