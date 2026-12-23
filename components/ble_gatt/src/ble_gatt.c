/* SPDX-License-Identifier: Apache-2.0
 * NimBLE GATT server. Layout, UUIDs, properties and security per spec sections 1 and 3.
 * Not exercised on hardware in this iteration (compiles only). */
#include "ble_gatt.h"

#include <stdio.h>
#include <string.h>

#include "cn_pairing.h"
#include "esp_log.h"
#include "esp_random.h"
#include "esp_timer.h"
#include "freertos/FreeRTOS.h"
#include "host/ble_hs.h"
#include "host/util/util.h"
#include "nimble/nimble_port.h"
#include "nimble/nimble_port_freertos.h"
#include "services/gap/ble_svc_gap.h"
#include "services/gatt/ble_svc_gatt.h"
#include "nvs.h"
#include "nvs_flash.h"
#include "store/config/ble_store_config.h"

void ble_store_config_init(void);

static const char *TAG = "cn_ble";

/* 7d3a000N-5c2e-4b91-a6f4-2e8d19c0b7e3, little-endian byte order */
#define CN_UUID(n) BLE_UUID128_INIT(0xe3, 0xb7, 0xc0, 0x19, 0x8d, 0x2e, 0xf4, 0xa6, 0x91, 0x4b, 0x2e, 0x5c, (n), 0x00, 0x3a, 0x7d)
static const ble_uuid128_t u_svc = CN_UUID(0x01);
static const ble_uuid128_t u_dev = CN_UUID(0x02);
static const ble_uuid128_t u_sta = CN_UUID(0x03);
static const ble_uuid128_t u_vd = CN_UUID(0x04);
static const ble_uuid128_t u_ctl = CN_UUID(0x05);
static const ble_uuid128_t u_cell = CN_UUID(0x06);
static const ble_uuid128_t u_dtc = CN_UUID(0x07);        /* on-demand DTC read result (DTC_CORE_SCOPE.md 7) */
/* OTA service (OTA_PROTOCOL.md section 3): a separate primary service, not part of the CarNav data protocol */
static const ble_uuid128_t u_ota_svc = CN_UUID(0x10);
static const ble_uuid128_t u_ota_ctl = CN_UUID(0x11);
static const ble_uuid128_t u_ota_data = CN_UUID(0x12);
static const ble_uuid128_t u_ota_info = CN_UUID(0x13);

/* Just Works can never be "authenticated" (no MITM protection), so AUTHEN would make every attribute unreachable:
 * in that mode the attributes require ENCRYPTION and the application additionally requires that the link is the
 * single bonded identity (s_secure, set only by the ENC_CHANGE policy below). PASSKEY mode keeps AUTHEN as well. */
#ifdef CONFIG_CARNAV_PAIRING_PASSKEY
#define CN_AUTH_R BLE_GATT_CHR_F_READ_AUTHEN
#define CN_AUTH_W BLE_GATT_CHR_F_WRITE_AUTHEN
#define CN_AUTH_N BLE_GATT_CHR_F_NOTIFY_INDICATE_AUTHEN
#else
#define CN_AUTH_R 0
#define CN_AUTH_W 0
#define CN_AUTH_N 0
#endif
#define SEC_R (BLE_GATT_CHR_F_READ | BLE_GATT_CHR_F_READ_ENC | CN_AUTH_R)
#define SEC_W (BLE_GATT_CHR_F_WRITE | BLE_GATT_CHR_F_WRITE_ENC | CN_AUTH_W)
#define SEC_N (BLE_GATT_CHR_F_NOTIFY | BLE_GATT_CHR_F_NOTIFY_INDICATE_ENC | CN_AUTH_N)
#define SEC_WNR (BLE_GATT_CHR_F_WRITE_NO_RSP | SEC_W)

static ble_gatt_cfg_t s_cfg;
static uint8_t s_devinfo[CN_DEVINFO_LEN];
static uint8_t s_status[CN_STATUS_LEN];
static uint8_t s_status_sent[CN_STATUS_LEN];
static bool s_status_pending;
static uint32_t s_status_last_ms;
static uint16_t h_status, h_vdata, h_cell, h_dtc, h_ota_ctl;
static char s_name[16];
static uint8_t s_own_addr_type;

static uint16_t s_conn = BLE_HS_CONN_HANDLE_NONE;
static bool s_sub_status, s_sub_vdata, s_sub_cell, s_sub_dtc, s_sub_ota;
static uint16_t s_mtu = 23;
static bool s_secure;
static cn_ctl_limiter_t s_lim;
static esp_timer_handle_t s_guard_timer;
/* Advertising speed: fast (100..150 ms) while the pairing window is open and for ADV_FAST_MS after boot and after every
 * disconnect, then the slow 1 s interval (power). The slow interval alone made every connect take 3.5 to 10 s. */
#define ADV_FAST_MS 30000u
#define GUARD_US_NEW      1000000u    /* a central that is not bonded: encrypted within 1 s or dropped */
#define GUARD_US_BONDED   5000000u    /* the bonded central sets MTU / discovers first (a phone with a cold cache needs seconds) */
static esp_timer_handle_t s_adv_timer;
static esp_timer_handle_t s_release_timer;
static uint32_t s_adv_fast_until_ms;
static bool s_adv_fast_init;
static esp_timer_handle_t s_window_timer;
static cn_pair_t s_pair;                       /* pairing policy (cn_pairing.h), guarded by s_pmux */
static portMUX_TYPE s_pmux = portMUX_INITIALIZER_UNLOCKED;
/* round-3 LOW-6: s_conn / s_secure are written AND reported under s_lmux, and the 1 s re-post of the owner task reads and
 * posts under the same lock, so a stale "connected" can never be posted after the host task posted the disconnect. */
static portMUX_TYPE s_lmux = portMUX_INITIALIZER_UNLOCKED;
static bool s_bond_at_connect;                 /* a bond existed when this central connected */
static bool s_conn_in_window;                  /* this central connected while the pairing window was open */
static bool s_conn_in_replace;                 /* this central connected while the replace window was open (2026-12-09d) */
/* 2026-12-09d: identity address of THE bond (the owner). Set at sync when exactly one bond exists, at the first bond and at a replacement;
 * cleared by every wipe. Under s_pmux. The replacement logic never acts without a known owner. */
static ble_addr_t s_owner;
static bool s_owner_valid;
static uint16_t s_replaced;                    /* bond replacements since boot */
static uint32_t s_conn_ms;                     /* when this central connected (round-3 LOW-7 hold limit) */
/* B-8: the slow interval (500..1000 ms) is only requested SLOW_HOLD_MS after the link became secure (the app sets the MTU, discovers
 * and subscribes first: at 500..1000 ms per ATT round trip that took tens of seconds). A request is only counted as applied when
 * the controller says so (CONN_UPDATE status 0); a refused or lost one is asked again after FAST_RETRY_MS. */
#define SLOW_HOLD_MS 30000u
#define FAST_RETRY_MS 3000u
static int8_t s_fast_pending = -1;             /* parameter set asked for and not confirmed yet: -1 none, 0 slow, 1 fast */
static int8_t s_fast_asked = -1;               /* the set asked for last on this link (also after a failure): the retry delay applies to it */
static uint32_t s_fast_next_try_ms;
static uint32_t s_secure_since_ms;
static int8_t s_fast_applied = -1;             /* last connection-parameter set requested: -1 unknown, 0 slow, 1 fast */
/* health for the post-update self-test (ble_gatt_health), under s_lmux */
static bool s_synced;                          /* on_sync ran and got an own address */
static bool s_adv_on;                          /* advertising was started and has not stopped since */
static uint32_t s_adv_since;                   /* when it started */
static uint32_t s_adv_total;                   /* advertising time of the finished runs (cumulative since boot) */
static bool s_secure_seen;                     /* a secure bonded link was established since boot */
/* 2026-12-09: bond generation (NVS cn_ble/bgen, +1 on every new bond and every wipe), refused-pairing counter, result of the last release */
static uint8_t s_gen;
static uint16_t s_refused;
static uint16_t s_ctl_n84, s_ctl_n83;            /* 10v: Control writes refused by the parser (under s_lmux) */
static char s_ctl_last[64];
static uint16_t s_dg_connects, s_dg_conn_failed, s_dg_disc, s_dg_short, s_dg_disc_reason, s_dg_fail_status;   /* 2026-12-10i: link diagnostics (ble_gatt_state_t) */
static uint32_t s_dg_last_link_ms;
static uint16_t s_dg_itvl, s_dg_lat, s_dg_to;
static volatile uint8_t s_release;             /* 0 none, 1 pending, 2 done, 3 failed */

/* notification budgets: Vehicle Data <= 10/s and <= 2 KB/s */
static uint32_t s_vd_ring[10];
static uint8_t s_vd_n, s_vd_idx;
static uint32_t s_vd_bytes_t0, s_vd_bytes;

static uint32_t now_ms(void)
{
    return s_cfg.clock_ms != NULL ? s_cfg.clock_ms() : (uint32_t)(esp_timer_get_time() / 1000);
}

static void adv_restart(void);

bool ble_gatt_pairing_window_open(void)
{
    portENTER_CRITICAL(&s_pmux);
    bool o = cn_pair_window_open(&s_pair, now_ms());
    portEXIT_CRITICAL(&s_pmux);
    return o;
}

static bool pairing_may_start(void)
{
    portENTER_CRITICAL(&s_pmux);
    bool o = cn_pair_may_pair(&s_pair, now_ms());
    portEXIT_CRITICAL(&s_pmux);
    return o;
}

static bool owner_get(ble_addr_t *out)
{
    portENTER_CRITICAL(&s_pmux);
    bool v = s_owner_valid;
    if (v) {
        *out = s_owner;
    }
    portEXIT_CRITICAL(&s_pmux);
    return v;
}

static bool owner_known(void)
{
    portENTER_CRITICAL(&s_pmux);
    bool v = s_owner_valid;
    portEXIT_CRITICAL(&s_pmux);
    return v;
}

static void owner_set(const ble_addr_t *a)
{
    portENTER_CRITICAL(&s_pmux);
    s_owner = *a;
    s_owner_valid = true;
    portEXIT_CRITICAL(&s_pmux);
}

static void owner_clear(void)
{
    portENTER_CRITICAL(&s_pmux);
    s_owner_valid = false;
    portEXIT_CRITICAL(&s_pmux);
}

/* true: an owner is known and this is its identity */
static bool owner_is(const ble_addr_t *a)
{
    ble_addr_t o;
    return owner_get(&o) && ble_addr_cmp(&o, a) == 0;
}

/* an unresolved resolvable private address (the identity is not known yet): never decide anything on it */
static bool addr_is_unresolved_rpa(const ble_addr_t *a)
{
    return a->type == 1 && (a->val[5] & 0xC0u) == 0x40u;
}

static bool replace_may_start(void)
{
    portENTER_CRITICAL(&s_pmux);
    bool o = s_owner_valid && cn_pair_replace_open(&s_pair, now_ms());
    portEXIT_CRITICAL(&s_pmux);
    return o;
}

static bool replace_active(void)
{
    portENTER_CRITICAL(&s_pmux);
    bool o = s_owner_valid && cn_pair_replace_active(&s_pair, now_ms());
    portEXIT_CRITICAL(&s_pmux);
    return o;
}

static void window_timer_cb(void *arg)
{
    (void)arg;
    if (!ble_gatt_pairing_window_open() && !replace_active()) {
        ESP_LOGI(TAG, "pairing / replace window closed (time over)");
        adv_restart();                           /* MED-7: re-apply the accept list / stop advertising */
    }
}

/* 2026-12-09d: the car woke. Not while the owner is securely connected (it is present, nobody has to be replaced). */
void ble_gatt_open_replace_window(uint32_t duration_ms)
{
    if (duration_ms == 0u) {
        return;
    }
    if (ble_gatt_link_secure()) {
        return;
    }
    uint32_t t = now_ms();
    portENTER_CRITICAL(&s_pmux);
    bool ok = s_owner_valid && cn_pair_open_replace(&s_pair, t, duration_ms);   /* also resets the failure counter */
    uint32_t left = cn_pair_replace_left_ms(&s_pair, t);
    portEXIT_CRITICAL(&s_pmux);
    if (!ok) {
        return;
    }
    ESP_LOGI(TAG, "replace window open for %u ms (car wake)", (unsigned)left);
    (void)esp_timer_stop(s_window_timer);
    (void)esp_timer_start_once(s_window_timer, (uint64_t)left * 1000u + 100000u);
    adv_restart();
}

/* Window opened by the policy (power-on without bond, re-pair gesture) or by the optional button */
void ble_gatt_open_pairing_window(uint32_t duration_ms)
{
    portENTER_CRITICAL(&s_pmux);
    bool ok = cn_pair_open_window(&s_pair, now_ms(), duration_ms);   /* also resets the failure counter */
    portEXIT_CRITICAL(&s_pmux);
    if (!ok) {
        ESP_LOGW(TAG, "pairing window not opened (a bond exists or zero length)");
        return;
    }
    ESP_LOGI(TAG, "pairing window open for %u ms", (unsigned)duration_ms);
    (void)esp_timer_stop(s_window_timer);
    (void)esp_timer_start_once(s_window_timer, (uint64_t)duration_ms * 1000u + 100000u);
    adv_restart();                               /* MED-7: a new phone must be able to connect now */
}

bool ble_gatt_link_secure(void)
{
    return s_conn != BLE_HS_CONN_HANDLE_NONE && s_secure;
}

size_t ble_gatt_max_payload(void)
{
    if (!ble_gatt_link_secure()) {
        return 0;
    }
    size_t m = s_mtu > 3u ? (size_t)s_mtu - 3u : 0u;
    return m > 244u ? 244u : m;
}

/* ------------------------------------------------------------ advertising */

static int gap_event(struct ble_gap_event *ev, void *arg);

/* advertising state for ble_gatt_health: on = started (or already running), off = stopped / connected / not started */
static void adv_set(bool on)
{
    uint32_t now = now_ms();
    portENTER_CRITICAL(&s_lmux);
    if (on && !s_adv_on) {
        s_adv_on = true;
        s_adv_since = now;
    } else if (!on && s_adv_on) {
        s_adv_on = false;
        s_adv_total += (uint32_t)(now - s_adv_since);
    }
    portEXIT_CRITICAL(&s_lmux);
}

void ble_gatt_health(ble_gatt_health_t *h)
{
    if (h == NULL) {
        return;
    }
    uint32_t now = now_ms();
    portENTER_CRITICAL(&s_lmux);
    h->synced = s_synced;
    h->adv_ms = s_adv_total + (s_adv_on ? (uint32_t)(now - s_adv_since) : 0u);
    h->secure_seen = s_secure_seen;
    h->ota_service = h_ota_ctl != 0u && s_cfg.ota_ctl != NULL && s_cfg.ota_data != NULL && s_cfg.ota_info != NULL;
    portEXIT_CRITICAL(&s_lmux);
}

/* number of stored peer bonds; peers[0] = the bond when exactly one exists */
static int bond_count(ble_addr_t *peers /* room for 2 */)
{
    int n = 0;
    ble_addr_t tmp[2];
    if (ble_store_util_bonded_peers(peers != NULL ? peers : tmp, &n, 2) != 0) {
        return 0;
    }
    return n;
}

/* the same, but says whether the store could be read (a failed read is NOT "no bond") */
static bool bond_count_ok(int *n)
{
    ble_addr_t tmp[2];
    *n = 0;
    return ble_store_util_bonded_peers(tmp, n, 2) == 0;
}

/* number of stored PEER-key records, -1 when unreadable. NimBLE's overflow check counts these and the "our" records separately; bond_count()
 * only sees the "our" ones. */
static int peer_record_count(void)
{
    int n = 0;
    if (ble_store_util_count(BLE_STORE_OBJ_TYPE_PEER_SEC, &n) != 0) {
        return -1;
    }
    return n;
}

/* 2026-12-09f (review 09e S2'): ble_store_util_delete_peer removes the OUR_SEC, PEER_SEC, CCCD and RPA records one after the other and returns at the
 * first error. A non-zero result can therefore still have removed the identity (the OUR_SEC record, the one bond_count() sees, goes first). This
 * deletes the peer and answers whether the identity is GONE from the bond list afterwards (rc == 0, or rc != 0 but the recount no longer lists it).
 * An unreadable store is "not gone" (nothing changes then). The caller decides what to do with a half-removed identity (a leftover PEER record
 * without its OUR record is an orphan: the next boot's orphan rule wipes it). */
static bool delete_peer_gone(const ble_addr_t *peer, int *rc_out)
{
    int rc = ble_store_util_delete_peer(peer);
    if (rc_out != NULL) {
        *rc_out = rc;
    }
    if (rc == 0) {
        return true;
    }
    ble_addr_t p[2];
    int n = 0;
    if (ble_store_util_bonded_peers(p, &n, 2) != 0) {
        return false;
    }
    for (int i = 0; i < n && i < 2; i++) {
        if (ble_addr_cmp(&p[i], peer) == 0) {
            return false;
        }
    }
    return true;
}

/* 2026-12-09g (S-a): is this identity in the bond list? An unreadable store counts as bonded (fail closed). */
static bool peer_is_bonded(const ble_addr_t *peer)
{
    ble_addr_t p[2];
    int n = 0;
    if (ble_store_util_bonded_peers(p, &n, 2) != 0) {
        return true;
    }
    for (int i = 0; i < n && i < 2; i++) {
        if (ble_addr_cmp(&p[i], peer) == 0) {
            return true;
        }
    }
    return false;
}

/* bond generation: loaded at sync, +1 and stored on every new bond and every wipe */
static void gen_load(void)
{
    nvs_handle_t h;
    uint8_t g = 0;
    if (nvs_open("cn_ble", NVS_READONLY, &h) == ESP_OK) {
        if (nvs_get_u8(h, "bgen", &g) != ESP_OK) {
            g = 0;
        }
        nvs_close(h);
    }
    s_gen = g;
}

static void gen_bump(void)
{
    s_gen = (uint8_t)(s_gen + 1u);
    nvs_handle_t h;
    if (nvs_open("cn_ble", NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_set_u8(h, "bgen", s_gen) == ESP_OK) {
            (void)nvs_commit(h);
        }
        nvs_close(h);
    }
    ESP_LOGI(TAG, "bond generation now %u", (unsigned)s_gen);
}

/* 2026-12-09f: does the store hold anything a wipe would remove (a bond or a peer-key record)? An unreadable store counts as "yes". */
static bool store_holds_records(void)
{
    int n = 0;
    return !bond_count_ok(&n) || n > 0 || peer_record_count() != 0;
}

/* 2026-12-09f (S7'): the owner is known but its bond is no longer in the store (a partial wipe took it) */
static bool owner_missing_from_store(void)
{
    ble_addr_t ow, lp[2];
    if (!owner_get(&ow)) {
        return false;
    }
    int n = bond_count(lp);
    for (int i = 0; i < n && i < 2; i++) {
        if (ble_addr_cmp(&lp[i], &ow) == 0) {
            return false;
        }
    }
    return true;
}

/* MED-B: wipe EVERY stored object (our and peer security records, CCCDs, identity/IRK, RPA records) with
 * ble_store_clear(), which uses a zeroed key and so also matches the first entry of each type. The old code called
 * ble_store_util_delete_all(PEER_SEC, NULL): a NULL key is dereferenced by ble_store_config_find_sec (panic), and
 * even with a valid key only the PEER half would go, leaving the OUR_SEC half that bond_count() counts and that makes
 * the next bond hit "store full". Also clears the controller accept list and every piece of application state that
 * belongs to the old identity. Returns true only if the store reported success AND no bond is counted afterwards. */
static bool bonds_clear_all(void)
{
    /* 2026-12-09f (review 09e S4 note): the generation moves only when the wipe really removes something. An anonymous web release of an
     * EMPTY store (no bond, no orphan record) would otherwise add +1 and one NVS write per request. An unreadable store counts as "something". */
    bool had = store_holds_records();
    int rc = ble_store_clear();
    (void)ble_gap_wl_set(NULL, 0);               /* empty the controller accept list (fails harmlessly while advertising) */
    portENTER_CRITICAL(&s_lmux);
    s_secure = false;
    portEXIT_CRITICAL(&s_lmux);
    s_bond_at_connect = false;
    s_conn_in_window = false;
    s_conn_in_replace = false;
    s_fast_applied = -1;
    s_sub_status = s_sub_vdata = s_sub_cell = s_sub_dtc = s_sub_ota = false;
    int left = bond_count(NULL);
    if (left == 0) {
        owner_clear();                           /* 2026-12-09e (S7): the wipe removed the owner too (the state machine learns it from cn_pair_on_bond_deleted). A FAILED wipe leaves the
                                                  * owner known: with the owner forgotten a second stored bond would never be deleted selectively and the next advertise() would wipe everything */
    } else {
        /* 2026-12-09f (S7'): a PARTIAL wipe that removed the owner but left another record: the owner is no longer stored, so it is forgotten
         * (a stale owner would make the remaining peer be dropped at connect until a reboot). Still stored: it stays known. */
        if (owner_missing_from_store()) {
            owner_clear();
        }
    }
    if (rc != 0 || left != 0) {
        ESP_LOGE(TAG, "bond store wipe failed: rc=%d, %d bond(s) left", rc, left);
        return false;
    }
    if (had) {
        gen_bump();                              /* the app sees that the old pairing (if it kept one) is out of date */
    } else {
        ESP_LOGI(TAG, "bond store was already empty: generation unchanged");
    }
    return true;
}

static bool adv_fast_active(uint32_t *left_ms)
{
    uint32_t t = now_ms();
    if (!s_adv_fast_init) {
        s_adv_fast_init = true;
        s_adv_fast_until_ms = t + ADV_FAST_MS;
    }
    int32_t d = (int32_t)(s_adv_fast_until_ms - t);
    if (left_ms != NULL) {
        *left_ms = d > 0 ? (uint32_t)d : 0u;
    }
    return d > 0;
}

static void adv_fast_end_cb(void *arg)
{
    (void)arg;
    if (s_conn == BLE_HS_CONN_HANDLE_NONE && !adv_fast_active(NULL)) {
        adv_restart();                                  /* slow interval from now on */
    }
}

static void advertise(void)
{
    ble_addr_t peers[2];
    int nb = bond_count(peers);
    if (cn_pair_sync_needs_clear(nb, false)) {   /* never more than one bond (MED-6) */
        /* 2026-12-09d: with MAX_BONDS 2 a second record can exist (a replacement in flight, or a refused attempt that left its keys): with a
         * known owner that is still stored, only the OTHER bonds go and the owner stays; without a known owner everything is wiped as before */
        ble_addr_t ow;
        bool known = owner_get(&ow);
        bool in = false;
        for (int i = 0; known && i < nb && i < 2; i++) {
            if (ble_addr_cmp(&peers[i], &ow) == 0) {
                in = true;
            }
        }
        bool kept = false;
        if (cn_pair_multi_keep_owner(known, in)) {
            for (int i = 0; i < nb && i < 2; i++) {
                if (ble_addr_cmp(&peers[i], &ow) != 0) {
                    (void)ble_store_util_delete_peer(&peers[i]);
                }
            }
            nb = bond_count(peers);
            kept = nb == 1 && ble_addr_cmp(&peers[0], &ow) == 0;
            if (kept) {
                ESP_LOGW(TAG, "more than one bond found: the other bond(s) deleted, the owner bond stays");
            }
        }
        if (!kept) {
            bool ok = bonds_clear_all();
            nb = bond_count(peers);
            if (ok) {
                portENTER_CRITICAL(&s_pmux);
                cn_pair_on_bond_deleted(&s_pair);
                portEXIT_CRITICAL(&s_pmux);
                ESP_LOGW(TAG, "more than one bond found: all deleted");
            }
        }
    }
    bool window = ble_gatt_pairing_window_open();
    bool rep_active = replace_active();
    bool rep_may = replace_may_start();
    if (nb == 0 && !window) {
        ESP_LOGI(TAG, "no bond and pairing window closed: not advertising");
        adv_set(false);
        return;                                  /* nobody can connect, nobody can pair */
    }
    struct ble_hs_adv_fields f;
    memset(&f, 0, sizeof f);
    f.flags = BLE_HS_ADV_F_DISC_GEN | BLE_HS_ADV_F_BREDR_UNSUP;
    f.uuids128 = (ble_uuid128_t *)&u_svc;
    f.num_uuids128 = 1;
    f.uuids128_is_complete = 1;
    if (ble_gap_adv_set_fields(&f) != 0) {
        ESP_LOGE(TAG, "adv fields");
        adv_set(false);
        return;
    }
    struct ble_hs_adv_fields rsp;
    memset(&rsp, 0, sizeof rsp);
    rsp.name = (const uint8_t *)s_name;
    rsp.name_len = (uint8_t)strlen(s_name);
    rsp.name_is_complete = 1;
    /* Manufacturer data (company id 0xFFFF = none assigned), so the app can tell the user what to do. Layout (cn_pairing.h):
     *   FF FF <flags> <gen>     (format 2, no state byte; the AD structure is 05 FF FF FF <flags> <gen>)
     * flags: bit0 bonded, bit1 pairing window open, bit2 blocked, bit3 replace window open, high nibble = format 2; gen = bond generation. */
    static uint8_t mfg[CN_ADV_MFG_LEN];
    portENTER_CRITICAL(&s_pmux);
    uint8_t fails_now = s_pair.fails;
    portEXIT_CRITICAL(&s_pmux);
    cn_adv_mfg(mfg, nb > 0, window, nb > 0 && rep_active, fails_now, s_gen);
    rsp.mfg_data = mfg;
    rsp.mfg_data_len = sizeof mfg;
    (void)ble_gap_adv_rsp_set_fields(&rsp);

    struct ble_gap_adv_params p;
    memset(&p, 0, sizeof p);
    p.conn_mode = BLE_GAP_CONN_MODE_UND;
    p.disc_mode = BLE_GAP_DISC_MODE_GEN;
    uint32_t fast_left = 0;
    bool fast = window || rep_may || adv_fast_active(&fast_left);
    p.itvl_min = fast ? BLE_GAP_ADV_ITVL_MS(100) : BLE_GAP_ADV_ITVL_MS(900);
    p.itvl_max = fast ? BLE_GAP_ADV_ITVL_MS(150) : BLE_GAP_ADV_ITVL_MS(1000);
    (void)esp_timer_stop(s_adv_timer);
    if (fast && !window && !rep_may && fast_left > 0) {
        (void)esp_timer_start_once(s_adv_timer, (uint64_t)fast_left * 1000u);
    }
    p.filter_policy = BLE_HCI_ADV_FILT_NONE;
#ifdef CONFIG_CARNAV_BLE_USE_ACCEPT_LIST
    /* with a bond, only the bonded central may even connect (accept list holding its identity address) */
    if (nb == 1 && !rep_may) {                   /* (inside the replace window the new central must be able to connect: unfiltered) */
        if (ble_gap_wl_set(peers, 1) == 0) {
            p.filter_policy = BLE_HCI_ADV_FILT_CONN;
        } else {
            ESP_LOGE(TAG, "accept list set failed: advertising unfiltered, bond check still applies");
        }
    }
#endif
    ESP_LOGI(TAG, "advertising: %d bond(s), pairing window %s, replace window %s, %s, %s interval", nb, window ? "open" : "closed",
             rep_may ? "open" : rep_active ? "blocked" : "closed",
             p.filter_policy == BLE_HCI_ADV_FILT_CONN ? "accept list (only the bonded device may connect)" : "open to every central",
             fast ? "fast" : "slow");
    int rc = ble_gap_adv_start(s_own_addr_type, NULL, BLE_HS_FOREVER, &p, gap_event, NULL);
    if (rc != 0 && rc != BLE_HS_EALREADY) {
        ESP_LOGE(TAG, "adv start rc=%d", rc);
    }
    adv_set(rc == 0 || rc == BLE_HS_EALREADY);
}

/* MED-7: stop and restart advertising so a changed bond or window takes effect at once (no effect while connected:
 * advertising is stopped then and the disconnect handler calls advertise()) */
static void adv_restart(void)
{
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    (void)ble_gap_adv_stop();
    adv_set(false);
    advertise();
}

/* ------------------------------------------------------------ security helpers */

static bool delete_bond_impl(void)
{
    (void)ble_gap_adv_stop();                    /* the accept list can only be changed while not advertising */
    adv_set(false);
    bool ok = bonds_clear_all();
    if (ok) {
        portENTER_CRITICAL(&s_pmux);
        cn_pair_on_bond_deleted(&s_pair);
        portEXIT_CRITICAL(&s_pmux);
    }
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        (void)ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    cn_ctl_limiter_init(&s_lim);
    if (ok) {
        ESP_LOGW(TAG, "bond deleted");
    } else {
        ESP_LOGE(TAG, "bond deletion FAILED, the bond stays");
    }
    adv_restart();
    return ok;
}

void ble_gatt_delete_bond(void)
{
    (void)delete_bond_impl();
}

static void release_cb(void *arg)
{
    (void)arg;
    bool ok = delete_bond_impl();                            /* wipes the bond, ends the link, clears the accept list */
    if (ok) {
        ble_gatt_open_pairing_window((uint32_t)CONFIG_CARNAV_BLE_PAIRING_WINDOW_S * 1000u);   /* also resets the failure counter */
        ESP_LOGW(TAG, "bond released by its owner: pairing open for %d s", (int)CONFIG_CARNAV_BLE_PAIRING_WINDOW_S);
    } else {
        ESP_LOGE(TAG, "bond release FAILED: the bond stays");
    }
    s_release = ok ? 2u : 3u;                                /* reported only now, after the wipe ran */
}

void ble_gatt_release_bond(void)
{
    s_release = 1u;                                          /* pending until release_cb has run */
    (void)esp_timer_stop(s_release_timer);
    (void)esp_timer_start_once(s_release_timer, 300000);     /* the ATT / HTTP answer leaves before the link goes */
}

void ble_gatt_disconnect(void)
{
    if (s_conn != BLE_HS_CONN_HANDLE_NONE) {
        (void)ble_gap_terminate(s_conn, BLE_ERR_REM_USER_CONN_TERM);
    }
}

/* any central that is not bonded+encrypted+authenticated is dropped within 1 s outside a pairing window, and inside the
 * window after CN_PAIR_UNENC_HOLD_MS (round-3 LOW-7: an unauthenticated central cannot hold the only connection slot for
 * the whole window) */
static void guard_cb(void *arg)
{
    (void)arg;
    if (s_conn == BLE_HS_CONN_HANDLE_NONE) {
        return;
    }
    if (s_secure) {
        return;                                              /* the single bonded identity, policy checked */
    }
    if (((s_conn_in_window && pairing_may_start()) || (s_conn_in_replace && replace_may_start())) && cn_pair_unenc_hold_ok(s_conn_ms, now_ms())) {
        esp_timer_start_once(s_guard_timer, GUARD_US_NEW);        /* re-check while pairing may still happen */
        return;
    }
    ESP_LOGW(TAG, "unauthenticated central (outside the pairing window or held too long): disconnect");
    (void)ble_gap_terminate(s_conn, BLE_ERR_AUTH_FAIL);
}

/* LOW-6: read and post under s_lmux. on_link must be short and non-blocking (main posts to the core's lock-free mailbox). */
static void report_link_locked(void)
{
    if (s_cfg.on_link != NULL) {
        bool c = s_conn != BLE_HS_CONN_HANDLE_NONE;
        s_cfg.on_link(c, c && s_secure);
    }
}

static void report_link(void)
{
    portENTER_CRITICAL(&s_lmux);
    report_link_locked();
    portEXIT_CRITICAL(&s_lmux);
}

/* LOW-6: every change of the link state is written and reported in ONE critical section */
static void link_set(uint16_t conn, bool secure, bool report)
{
    portENTER_CRITICAL(&s_lmux);
    s_conn = conn;
    s_secure = secure;
    if (secure) {
        s_secure_seen = true;
    }
    if (report) {
        report_link_locked();
    }
    portEXIT_CRITICAL(&s_lmux);
}

void ble_gatt_repost_link(void)
{
    report_link();
}

/* MED-8: a connection-parameter update only when the wanted set CHANGES (and again after a reconnect), never per tick */
void ble_gatt_set_fast_connection(bool fast)
{
    if (s_conn == BLE_HS_CONN_HANDLE_NONE || !s_secure) {
        return;
    }
    int8_t want = fast ? 1 : 0;
    if (s_fast_applied == want) {
        return;
    }
    uint32_t t = now_ms();
    if (!fast && (uint32_t)(t - s_secure_since_ms) < SLOW_HOLD_MS) {
        return;                                         /* the app is still setting the link up: keep the connection fast */
    }
    if (s_fast_asked == want && (int32_t)(s_fast_next_try_ms - t) > 0) {
        return;                                         /* asked a moment ago: wait for the answer or the retry delay */
    }
    struct ble_gap_upd_params u;
    memset(&u, 0, sizeof u);
    u.itvl_min = fast ? BLE_GAP_CONN_ITVL_MS(30) : BLE_GAP_CONN_ITVL_MS(500);
    u.itvl_max = fast ? BLE_GAP_CONN_ITVL_MS(50) : BLE_GAP_CONN_ITVL_MS(1000);
    u.latency = 0;
    u.supervision_timeout = 600;                        /* 6 s */
    s_fast_next_try_ms = t + FAST_RETRY_MS;
    s_fast_asked = want;
    s_fast_pending = want;                              /* applied only when BLE_GAP_EVENT_CONN_UPDATE says status 0 */
    if (ble_gap_update_params(s_conn, &u) != 0) {
        ESP_LOGW(TAG, "connection parameter update refused, retry in %u ms", (unsigned)FAST_RETRY_MS);
    }
}

/* ------------------------------------------------------------ GAP events */

#ifdef CONFIG_CARNAV_PAIRING_PASSKEY
/* PASSKEY mode: a per-board random 6-digit passkey, created at the first need and kept in NVS (use NVS encryption
 * for production). It is printed on the serial log ONLY while the pairing window is open and no bond exists. */
static uint32_t passkey_get(void)
{
#ifdef CONFIG_CARNAV_BLE_BENCH_STATIC_PASSKEY
    uint32_t pk = (uint32_t)CONFIG_CARNAV_BLE_BENCH_PASSKEY;       /* BENCH ONLY, off by default */
#else
    uint32_t pk = 0xFFFFFFFFu;
    nvs_handle_t h;
    if (nvs_open("cn_ble", NVS_READWRITE, &h) == ESP_OK) {
        if (nvs_get_u32(h, "pk", &pk) != ESP_OK || pk > 999999u) {
            pk = cn_passkey_from_random(esp_random());
            (void)nvs_set_u32(h, "pk", pk);
            (void)nvs_commit(h);
        }
        nvs_close(h);
    } else {
        pk = cn_passkey_from_random(esp_random());                 /* NVS unavailable: random per power-on */
    }
#endif
    if (pairing_may_start()) {
        ESP_LOGW(TAG, "PAIRING PASSKEY (window open, no bond): %06u", (unsigned)pk);
    }
    return pk;
}
#endif

/* GATT layout version. Raise it whenever a characteristic is added, removed or moved: the first secure link after the change
 * sends a Service Changed indication, so a phone that cached the old table (bonded before a reflash) discovers it again.
 * 2 = the DTC characteristic (2026-12-02) shifted the OTA handles. Kept in NVS (namespace cn_ble, key dbv). */
#define GATT_DB_VERSION 2u

static void service_changed_check(void)
{
    nvs_handle_t h;
    if (nvs_open("cn_ble", NVS_READWRITE, &h) != ESP_OK) {
        return;
    }
    uint32_t have = 0;
    if (nvs_get_u32(h, "dbv", &have) != ESP_OK || have != GATT_DB_VERSION) {
        ble_svc_gatt_changed(1, 0xFFFF);
        ESP_LOGI(TAG, "GATT layout version %u (was %u): Service Changed sent", (unsigned)GATT_DB_VERSION, (unsigned)have);
        if (nvs_set_u32(h, "dbv", GATT_DB_VERSION) == ESP_OK) {
            (void)nvs_commit(h);
        }
    }
    nvs_close(h);
}

/* 2026-12-09d: the replacement. Called when a NEW central finished pairing with the required properties inside the replace window. Only now
 * is the old bond deleted (a failed attempt never destroys a working bond). Then the store is checked, and the new central becomes the owner.
 * False = nothing changed for the owner when the delete itself failed (the caller drops and deletes the new peer); an inconsistent store
 * after the delete is wiped (fail closed: nobody is paired, the next power-on reset opens the window). */
static bool replace_commit(const ble_addr_t *peer)
{
    ble_addr_t old;
    if (!owner_get(&old)) {
        return false;
    }
    /* 2026-12-09e (S2): the old bond goes only when BOTH records are stored (the owner's and the new peer's). In ESP-IDF 5.5.5 the new record is
     * written before ENC_CHANGE, so a missing one means the write failed: deleting the old bond then would leave no bond at all (policy "bonded",
     * adapter silent). Fail instead: the caller deletes the new peer's records, drops the link, the owner stays. */
    ble_addr_t p1[2];
    int n1 = bond_count(p1);
    bool has_old = false, has_new = false;
    for (int i = 0; i < n1 && i < 2; i++) {
        has_old = has_old || ble_addr_cmp(&p1[i], &old) == 0;
        has_new = has_new || ble_addr_cmp(&p1[i], peer) == 0;
    }
    if (n1 != 2 || !has_old || !has_new) {
        ESP_LOGE(TAG, "replace: the new bond is not stored (%d bond(s), owner %d, new %d): the old bond stays, the new central is dropped",
                 n1, (int)has_old, (int)has_new);
        return false;
    }
    ESP_LOGI(TAG, "replace: the new central paired, deleting the old bond now");
    int rc = 0;
    bool gone = delete_peer_gone(&old, &rc);
    ESP_LOGI(TAG, "replace: old bond delete result rc=%d", rc);
    if (!gone) {
        ESP_LOGE(TAG, "replace: deleting the old bond failed (rc=%d): the old bond stays, the new central is dropped", rc);
        return false;
    }
    if (rc != 0) {
        /* 2026-12-09f (S2'): the delete reported an error AFTER it had removed the owner's bond record. Dropping the new central now would leave
         * no bond at all (state "bonded", not advertising, no window until a reboot): continue as a success, the new bond is checked below. */
        ESP_LOGW(TAG, "replace: the delete failed half way (rc=%d) but the old bond is gone: continuing with the new bond", rc);
        (void)ble_store_util_delete_peer(&old);              /* one more try for the leftover records of the old identity (best effort) */
    }
    ble_addr_t p2[2];
    int n2 = bond_count(p2);
    /* exactly the new peer must be left (it was seen stored above); anything else is an inconsistent store */
    if (!(n2 == 1 && ble_addr_cmp(&p2[0], peer) == 0)) {
        ESP_LOGE(TAG, "replace: unexpected store after the delete (%d bonds): wiping everything", n2);
        (void)bonds_clear_all();
        portENTER_CRITICAL(&s_pmux);
        cn_pair_on_bond_deleted(&s_pair);
        portEXIT_CRITICAL(&s_pmux);
        return false;
    }
    owner_set(peer);
    portENTER_CRITICAL(&s_pmux);
    cn_pair_on_replaced(&s_pair);
    portEXIT_CRITICAL(&s_pmux);
    if (s_replaced < 0xFFFFu) {
        s_replaced++;
    }
    gen_bump();                                  /* a new bond: the replaced device sees the generation change */
    ESP_LOGI(TAG, "replace: new bond stored, %d bond(s) in the store (0 = record not written yet)", n2);
    ESP_LOGW(TAG, "bond replaced: the new central is the owner now, replace window closed (reason: replaced)");
    return true;
}

/* The policy decision for a finished encryption: the link becomes "secure" only if it is the SINGLE bonded identity.
 *  - encrypted, bonded, key size 16 (and authenticated in PASSKEY mode)
 *  - a bond existed before this connection: the peer MUST be that bond (the owner); or, inside the replace window, a NEW central that just
 *    paired replaces it (replace_commit: old bond deleted only now)
 *  - no bond before: the central must have connected while the window was open; it becomes THE bond (first wins) */
static void on_enc_change(uint16_t handle, int status)
{
    struct ble_gap_conn_desc d;
    bool found = ble_gap_conn_find(handle, &d) == 0;
    bool sec = status == 0 && found && d.sec_state.encrypted && d.sec_state.bonded && d.sec_state.key_size == 16;
#ifdef CONFIG_CARNAV_PAIRING_PASSKEY
    sec = sec && d.sec_state.authenticated;
#endif
    bool ok = false;
    if (sec) {
        ble_addr_t peers[2];
        int nb = bond_count(peers);
        if (s_bond_at_connect) {
            ble_addr_t ow;
            if (!owner_get(&ow)) {
                /* no owner recorded (the store could not be read at sync): the old rule, and the owner is learned from it */
                ok = nb == 1 && ble_addr_cmp(&peers[0], &d.peer_id_addr) == 0;
                if (ok) {
                    owner_set(&d.peer_id_addr);
                }
            } else if (ble_addr_cmp(&ow, &d.peer_id_addr) == 0) {
                if (nb > 1) {                             /* a leftover record of a refused attempt: only the owner stays */
                    for (int i = 0; i < nb && i < 2; i++) {
                        if (ble_addr_cmp(&peers[i], &ow) != 0) {
                            (void)ble_store_util_delete_peer(&peers[i]);
                        }
                    }
                    nb = bond_count(peers);
                }
                ok = nb == 1 && ble_addr_cmp(&peers[0], &d.peer_id_addr) == 0;
            } else if (s_conn_in_replace && replace_may_start()) {
                ok = replace_commit(&d.peer_id_addr);     /* a NEW central: replaces the owner (the owner's records go only now) */
            }
            if (ok && owner_is(&d.peer_id_addr)) {
                bool was_open;
                portENTER_CRITICAL(&s_pmux);
                was_open = cn_pair_replace_active(&s_pair, now_ms());
                cn_pair_on_owner_secure(&s_pair);         /* the owner is here: the replace window is over */
                portEXIT_CRITICAL(&s_pmux);
                if (was_open) {
                    ESP_LOGI(TAG, "replace window closed (reason: owner connected securely)");
                }
            }
        } else {
            /* NimBLE may report ENC_CHANGE before the new bond is written to the store, so the count may still be 0:
             * accept 0 (not stored yet) or 1 (it must then be this peer), never more than one bond. */
            ok = nb <= 1 && s_conn_in_window && pairing_may_start() &&
                 (nb == 0 || ble_addr_cmp(&peers[0], &d.peer_id_addr) == 0);
            if (ok) {
                portENTER_CRITICAL(&s_pmux);
                cn_pair_on_bonded(&s_pair);              /* first bond wins: the window closes at once */
                portEXIT_CRITICAL(&s_pmux);
                owner_set(&d.peer_id_addr);
                ESP_LOGI(TAG, "bonded: pairing window closed");
                gen_bump();                              /* a new bond: the app can tell it from an older pairing */
            }
        }
    }
    if (ok) {
        s_fast_applied = -1;
        s_fast_pending = -1;
        s_fast_asked = -1;
        s_fast_next_try_ms = 0;
        s_secure_since_ms = now_ms();
        link_set(handle, true, true);                    /* the ONLY place a link becomes secure */
        service_changed_check();
        return;
    }
    link_set(s_conn, false, false);
    ESP_LOGW(TAG, "encryption failed or not the bonded identity (status %d)", status);
    if (status == BLE_HS_ENOENT || status == BLE_HS_ENOTCONN || status == BLE_HS_ETIMEOUT) {
        /* Not a failed pairing: a central that reconnects with a key we no longer have (ENOENT: it still thinks it is bonded), one that
         * hung up while the encryption was pending (ENOTCONN; the phone does this with a stale bond) or one that did not answer the SMP
         * exchange in 30 s (ETIMEOUT; the user did not confirm the pairing request in time). None of them may use up the CN_PAIR_MAX_FAILS
         * attempts of the window: the old phone would otherwise close pairing for the box before the box even tried */
        ESP_LOGW(TAG, "link ended without a pairing (status %d): not counted as a failed pairing", status);
    } else {
        unsigned nf;
        portENTER_CRITICAL(&s_pmux);
        cn_pair_on_failure(&s_pair);
        nf = s_pair.fails;
        portEXIT_CRITICAL(&s_pmux);
        ESP_LOGW(TAG, "pairing failure %u of %u counted", nf, (unsigned)CN_PAIR_MAX_FAILS);
        if (nf >= CN_PAIR_MAX_FAILS) {
            ESP_LOGW(TAG, "window blocked (reason: %u failures): the bond stays, unplug / replug or a new trigger resets the counter", nf);
        }
    }
    if (s_cfg.on_auth_failure != NULL) {
        s_cfg.on_auth_failure();
    }
    /* A bond that did not meet the policy must not survive. 2026-12-09d: with two slots a refused central can have stored its keys next to
     * the owner's, so this applies to every peer that is not the owner (an unknown owner: nothing is deleted, fail closed for the bond). */
    if (found && (!s_bond_at_connect || (owner_known() && !owner_is(&d.peer_id_addr)))) {
        int drc = 0;
        if (!delete_peer_gone(&d.peer_id_addr, &drc)) {
            /* 2026-12-09f (S2'): recounted: the stranger's record is still listed. The owner's is untouched (only a non-owner is deleted here);
             * advertise() removes every record that is not the owner's at the next disconnect. */
            ESP_LOGE(TAG, "the refused central's record could not be deleted (rc=%d): the owner stays, the leftover goes at the next advertise", drc);
        }
    }
    (void)ble_gap_terminate(handle, BLE_ERR_AUTH_FAIL);
}

static int gap_event(struct ble_gap_event *ev, void *arg)
{
    (void)arg;
    switch (ev->type) {
    case BLE_GAP_EVENT_CONNECT:
        if (ev->connect.status == 0) {
            adv_set(false);                          /* the controller stops advertising on a connection */
            s_mtu = 23;
            s_fast_applied = -1;
            s_fast_pending = -1;
            s_fast_asked = -1;
            s_fast_next_try_ms = 0;
            s_sub_status = s_sub_vdata = s_sub_cell = s_sub_dtc = s_sub_ota = false;
            s_bond_at_connect = bond_count(NULL) > 0;
            s_conn_in_window = pairing_may_start();
            s_conn_in_replace = replace_may_start();
            s_conn_ms = now_ms();
            s_dg_connects = (uint16_t)(s_dg_connects + (s_dg_connects != 0xFFFFu ? 1u : 0u));
            cn_ctl_limiter_init(&s_lim);
            esp_timer_start_once(s_guard_timer, s_bond_at_connect ? GUARD_US_BONDED : GUARD_US_NEW);
            {
                struct ble_gap_conn_desc cd;
                if (ble_gap_conn_find(ev->connect.conn_handle, &cd) == 0) {
                    s_dg_itvl = cd.conn_itvl;
                    s_dg_lat = cd.conn_latency;
                    s_dg_to = cd.supervision_timeout;
                    ESP_LOGI(TAG, "connect params: interval %u x 1.25 ms, latency %u, timeout %u x 10 ms, advertising for %u ms before", (unsigned)cd.conn_itvl,
                             (unsigned)cd.conn_latency, (unsigned)cd.supervision_timeout, (unsigned)(now_ms() - s_adv_since));
                    ESP_LOGI(TAG, "connect: peer %02x:%02x:%02x:%02x:%02x:%02x, bond at connect %d, window %d, replace window %d",
                             cd.peer_ota_addr.val[5], cd.peer_ota_addr.val[4], cd.peer_ota_addr.val[3], cd.peer_ota_addr.val[2],
                             cd.peer_ota_addr.val[1], cd.peer_ota_addr.val[0], (int)s_bond_at_connect, (int)s_conn_in_window,
                             (int)s_conn_in_replace);
                    /* 2026-12-09d: the unfiltered fallback (no accept list): with a bond and no window of any kind, a central whose identity is not
                     * the owner is dropped at once. With two bond slots NimBLE no longer asks the application before it accepts a pairing request,
                     * so this and the check at the end of encryption replace the old store-full refusal. An unresolved private address decides nothing. */
                    if (s_bond_at_connect && !s_conn_in_window && !s_conn_in_replace && !addr_is_unresolved_rpa(&cd.peer_id_addr) &&
                        !owner_is(&cd.peer_id_addr) && owner_known()) {
                        ESP_LOGW(TAG, "central is not the owner and no replace window is open: dropped");
                        (void)ble_gap_terminate(ev->connect.conn_handle, BLE_ERR_AUTH_FAIL);
                    }
                }
            }
            link_set(ev->connect.conn_handle, false, true);
        } else {
            s_dg_conn_failed = (uint16_t)(s_dg_conn_failed + (s_dg_conn_failed != 0xFFFFu ? 1u : 0u));
            s_dg_fail_status = (uint16_t)ev->connect.status;
            ESP_LOGW(TAG, "connect failed: status %d", ev->connect.status);
            advertise();
        }
        break;
    case BLE_GAP_EVENT_DISCONNECT:
        {
            uint32_t dur = (uint32_t)(now_ms() - s_conn_ms);
            s_dg_disc = (uint16_t)(s_dg_disc + (s_dg_disc != 0xFFFFu ? 1u : 0u));
            s_dg_disc_reason = (uint16_t)ev->disconnect.reason;
            s_dg_last_link_ms = dur;
            if (dur < 1000u) {
                s_dg_short = (uint16_t)(s_dg_short + (s_dg_short != 0xFFFFu ? 1u : 0u));
            }
            ESP_LOGI(TAG, "disconnect: reason %d (0x%x), secure %d, link lasted %u ms", ev->disconnect.reason, (unsigned)(ev->disconnect.reason & 0xFF), (int)s_secure, (unsigned)dur);
        }
        s_adv_fast_init = true;
        s_adv_fast_until_ms = now_ms() + ADV_FAST_MS;      /* the phone / box reconnects within seconds: be easy to find */
        s_fast_applied = -1;
        s_fast_pending = -1;
        s_fast_asked = -1;
        s_sub_status = s_sub_vdata = s_sub_cell = s_sub_dtc = s_sub_ota = false;
        link_set(BLE_HS_CONN_HANDLE_NONE, false, true);
        advertise();
        break;
    case BLE_GAP_EVENT_ENC_CHANGE:
        on_enc_change(ev->enc_change.conn_handle, ev->enc_change.status);
        break;
    case BLE_GAP_EVENT_CONN_UPDATE:
        if (ev->conn_update.conn_handle == s_conn && s_fast_pending >= 0) {
            if (ev->conn_update.status == 0) {
                s_fast_applied = s_fast_pending;         /* the controller confirmed the new parameters */
            } else {
                ESP_LOGW(TAG, "connection parameter update failed: status %d", ev->conn_update.status);
            }
            s_fast_pending = -1;
        }
        break;
#ifdef CONFIG_CARNAV_PAIRING_PASSKEY
    case BLE_GAP_EVENT_PASSKEY_ACTION: {
        struct ble_sm_io io;
        memset(&io, 0, sizeof io);
        if (ev->passkey.params.action == BLE_SM_IOACT_DISP && (pairing_may_start() || replace_may_start())) {
            io.action = BLE_SM_IOACT_DISP;
            io.passkey = passkey_get();
            (void)ble_sm_inject_io(ev->passkey.conn_handle, &io);
        } else {
            ESP_LOGW(TAG, "pairing refused (window closed, bonded, or unsupported method %d)", ev->passkey.params.action);
            if (s_cfg.on_auth_failure != NULL) {
                s_cfg.on_auth_failure();
            }
            (void)ble_gap_terminate(ev->passkey.conn_handle, BLE_ERR_AUTH_FAIL);
        }
        break;
    }
#endif
    case BLE_GAP_EVENT_REPEAT_PAIRING: {
        /* A central that already has a stored record asks to pair again (a phone that forgot its keys while we still hold them).
         * Outside the replace window: refused, as before. 2026-12-09d inside the replace window: that peer's records are deleted (NimBLE can
         * only retry after the old record is gone; for the owner this is the same device) and the pairing is retried. If it WAS the owner, the
         * bond is gone, so the rest of the replace window becomes an ordinary pairing window and the first bond wins again. */
        struct ble_gap_conn_desc rd;
        if (ble_gap_conn_find(ev->repeat_pairing.conn_handle, &rd) != 0) {
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        /* 2026-12-09g (S-a): besides the replace window, an OPEN PAIRING window accepts it for a peer that has a leftover record but is not a bond
         * any more (both deletes of an earlier repeat pairing failed: the bond record went, the peer-key record stayed, and NimBLE raises this event
         * again for that identity): the owner's own phone must be able to pair again without a reboot. A listed bond is never touched here. */
        bool in_replace = s_conn_in_replace && replace_may_start();
        if (!in_replace && !(s_conn_in_window && pairing_may_start() && !peer_is_bonded(&rd.peer_id_addr))) {
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        bool was_owner = owner_is(&rd.peer_id_addr);
        int drc = 0;
        if (!delete_peer_gone(&rd.peer_id_addr, &drc)) {
            /* 2026-12-09e (S3): a failed delete means the record is still there: RETRY would make NimBLE loop (it retries while the record
             * exists) and for the owner nothing may change. Refuse the pairing instead; no state is touched. */
            ESP_LOGE(TAG, "repeat pairing: deleting the stored record failed (rc=%d): pairing refused, nothing changed", drc);
            return BLE_GAP_REPEAT_PAIRING_IGNORE;
        }
        /* 2026-12-09f (S2'): the delete may have failed half way, after the bond record (the one that counts) went: the identity is gone, so the state
         * follows (no "bonded" state without a bond and without a window until a reboot). One more try removes the leftover records; if it fails too, RETRY
         * must NOT be answered (NimBLE retries while its peer-key record exists: an endless loop): the pairing request is ignored, the central tries again. */
        bool clean = drc == 0 || ble_store_util_delete_peer(&rd.peer_id_addr) == 0;
        if (was_owner) {
            owner_clear();
            bool conv;
            portENTER_CRITICAL(&s_pmux);
            conv = cn_pair_replace_to_window(&s_pair, now_ms());
            portEXIT_CRITICAL(&s_pmux);
            if (conv) {
                s_bond_at_connect = false;                /* this link continues as a first pairing in the (remaining) window */
                s_conn_in_window = true;
                s_conn_in_replace = false;
                /* 2026-12-09e (S4): no gen_bump() here. The bond that completes this retried pairing bumps once, so the pairing is exactly +1 from
                 * the generation advertised just before it (the app stores advertised gen + 1) */
                ESP_LOGW(TAG, "the owner identity pairs again inside the replace window: its bond deleted, ordinary pairing window for the rest");
            }
        }
        return clean ? BLE_GAP_REPEAT_PAIRING_RETRY : BLE_GAP_REPEAT_PAIRING_IGNORE;
    }
    case BLE_GAP_EVENT_MTU:
        s_mtu = ev->mtu.value;
        break;
    case BLE_GAP_EVENT_SUBSCRIBE:
        if (!s_secure) {
            break;                                   /* nothing is subscribed before the link is the bonded identity */
        }
        if (ev->subscribe.attr_handle == h_status) {
            s_sub_status = ev->subscribe.cur_notify != 0;
        } else if (ev->subscribe.attr_handle == h_vdata) {
            s_sub_vdata = ev->subscribe.cur_notify != 0;
        } else if (ev->subscribe.attr_handle == h_cell) {
            s_sub_cell = ev->subscribe.cur_notify != 0;
        } else if (ev->subscribe.attr_handle == h_dtc) {
            s_sub_dtc = ev->subscribe.cur_notify != 0;
        } else if (ev->subscribe.attr_handle == h_ota_ctl) {
            s_sub_ota = ev->subscribe.cur_notify != 0;
        }
        break;
    case BLE_GAP_EVENT_ADV_COMPLETE:
        adv_set(false);
        advertise();
        break;
    default:
        break;
    }
    return 0;
}

/* ------------------------------------------------------------ GATT */

static int acc_read_buf(struct ble_gatt_access_ctxt *ctxt, const uint8_t *buf, size_t len)
{
    if (ctxt->op != BLE_GATT_ACCESS_OP_READ_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    return os_mbuf_append(ctxt->om, buf, (uint16_t)len) == 0 ? 0 : BLE_ATT_ERR_INSUFFICIENT_RES;
}

/* No attribute is reachable before the link is the single bonded identity (policy in on_enc_change) */
static bool link_ok(uint16_t conn)
{
    return s_secure && conn == s_conn;
}

static int acc_dev(uint16_t c, uint16_t a, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)a; (void)arg;
    if (!link_ok(c)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }
    return acc_read_buf(ctxt, s_devinfo, sizeof s_devinfo);
}

static int acc_sta(uint16_t c, uint16_t a, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)a; (void)arg;
    if (!link_ok(c)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }
    return acc_read_buf(ctxt, s_status, sizeof s_status);
}

/* Control: the ONLY writable attribute. Bytes go to cn_ctl_parse and nowhere else. */
static int acc_ctl(uint16_t conn, uint16_t a, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)a; (void)arg;
    if (!link_ok(conn)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;          /* NO Control writes before the bonded identity is secure */
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buf[16];
    uint16_t len = OS_MBUF_PKTLEN(ctxt->om);
    uint16_t take = len > sizeof buf ? (uint16_t)sizeof buf : len;
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, take, NULL) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    cn_ctl_ctx_t cc;
    memset(&cc, 0, sizeof cc);
    if (s_cfg.get_ctl_ctx != NULL) {
        s_cfg.get_ctl_ctx(&cc);
    }
    cc.capabilities &= CN_CAP_ALL_DEFINED;
    /* a length above the buffer is passed as "too long" (>8) so it is rejected with 0x80, never truncated into a valid write */
    cn_ctl_result_t r = cn_ctl_parse(&s_lim, &cc, buf, len > 8u ? 9u : len, now_ms());
    if (r.disconnect) {
        (void)ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
    }
    if (r.att_err != CN_ATT_OK) {
        if (r.att_err == CN_ATT_ERR_STATE || r.att_err == CN_ATT_ERR_RATE) {   /* 10v: refusal record (counters + the last 0x84 in words), nothing decides on it */
            char rec[sizeof s_ctl_last];
            (void)snprintf(rec, sizeof rec, "op 0x%02X st %u stop %u age %u ms job %u lock %u", (unsigned)(len > 0u ? buf[0] : 0u), (unsigned)cc.adapter_state,
                           (unsigned)cc.last_stop, (unsigned)cc.since_stop_ms, cc.dtc_job_active ? 1u : 0u, cc.car_locked ? 1u : 0u);
            portENTER_CRITICAL(&s_lmux);
            if (r.att_err == CN_ATT_ERR_STATE) {
                if (s_ctl_n84 < 0xFFFFu) {
                    s_ctl_n84++;
                }
                memcpy(s_ctl_last, rec, sizeof s_ctl_last);
            } else if (s_ctl_n83 < 0xFFFFu) {
                s_ctl_n83++;
            }
            portEXIT_CRITICAL(&s_lmux);
        }
        return r.att_err;                               /* 0x80..0x84 application errors */
    }
    if (r.req.op == CN_CTL_OP_REQUEST_DISCONNECT) {
        (void)ble_gap_terminate(conn, BLE_ERR_REM_USER_CONN_TERM);
        return 0;
    }
    if (r.req.op == CN_CTL_OP_RELEASE_BOND) {
        ble_gatt_release_bond();                         /* link_ok above: only the secure bonded identity gets here */
        return 0;
    }
    if (s_cfg.on_request != NULL) {
        s_cfg.on_request(&r.req);
    }
    return 0;
}

/* ------------------------------------------------------------ OTA service (OTA_PROTOCOL.md CONTRACT v3)
 * Raw bytes are handed to the OTA glue (cfg hooks); this file does not parse them. Same rule as every attribute: nothing
 * before the link is the single bonded identity (link_ok). */

static int ota_flat(struct ble_gatt_access_ctxt *ctxt, uint8_t *buf, uint16_t *len)
{
    uint16_t n = OS_MBUF_PKTLEN(ctxt->om);
    if (n == 0u || n > BLE_GATT_OTA_MAX_WRITE) {
        return BLE_ATT_ERR_INVALID_ATTR_VALUE_LEN;
    }
    if (ble_hs_mbuf_to_flat(ctxt->om, buf, n, NULL) != 0) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    *len = n;
    return 0;
}

static int acc_ota_ctl(uint16_t conn, uint16_t a, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)a; (void)arg;
    if (!link_ok(conn)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    if (!s_sub_ota) {
        return 0x81;                                     /* CN_OTA_ATT_NOT_SUBSCRIBED: answers would be lost */
    }
    uint8_t buf[BLE_GATT_OTA_MAX_WRITE];
    uint16_t n = 0;
    int rc = ota_flat(ctxt, buf, &n);
    if (rc != 0) {
        return 0x80;                                     /* CN_OTA_ATT_MALFORMED */
    }
    return s_cfg.ota_ctl != NULL ? (int)s_cfg.ota_ctl(buf, n, s_mtu) : 0x80;
}

static int acc_ota_data(uint16_t conn, uint16_t a, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)a; (void)arg;
    if (!link_ok(conn)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }
    if (ctxt->op != BLE_GATT_ACCESS_OP_WRITE_CHR) {
        return BLE_ATT_ERR_UNLIKELY;
    }
    uint8_t buf[BLE_GATT_OTA_MAX_WRITE];
    uint16_t n = 0;
    int rc = ota_flat(ctxt, buf, &n);
    if (rc != 0) {
        return rc;
    }
    if (s_cfg.ota_data != NULL) {
        s_cfg.ota_data(buf, n);
    }
    return 0;
}

static int acc_ota_info(uint16_t conn, uint16_t a, struct ble_gatt_access_ctxt *ctxt, void *arg)
{
    (void)a; (void)arg;
    if (!link_ok(conn)) {
        return BLE_ATT_ERR_INSUFFICIENT_AUTHEN;
    }
    uint8_t info[BLE_GATT_OTA_INFO_LEN];
    memset(info, 0, sizeof info);
    if (s_cfg.ota_info != NULL) {
        s_cfg.ota_info(info);
    }
    return acc_read_buf(ctxt, info, sizeof info);
}

static const struct ble_gatt_svc_def s_svcs[] = {
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &u_svc.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = &u_dev.u, .access_cb = acc_dev, .flags = SEC_R },
            { .uuid = &u_sta.u, .access_cb = acc_sta, .val_handle = &h_status, .flags = SEC_R | SEC_N },
            { .uuid = &u_vd.u, .access_cb = acc_sta, .val_handle = &h_vdata, .flags = SEC_N },
            { .uuid = &u_ctl.u, .access_cb = acc_ctl, .flags = SEC_W },
            { .uuid = &u_cell.u, .access_cb = acc_sta, .val_handle = &h_cell, .flags = SEC_N },
            { .uuid = &u_dtc.u, .access_cb = acc_sta, .val_handle = &h_dtc, .flags = SEC_N },
            { 0 },
        },
    },
    {
        .type = BLE_GATT_SVC_TYPE_PRIMARY,
        .uuid = &u_ota_svc.u,
        .characteristics = (struct ble_gatt_chr_def[]) {
            { .uuid = &u_ota_ctl.u, .access_cb = acc_ota_ctl, .val_handle = &h_ota_ctl, .flags = SEC_W | SEC_N },
            { .uuid = &u_ota_data.u, .access_cb = acc_ota_data, .flags = SEC_WNR },
            { .uuid = &u_ota_info.u, .access_cb = acc_ota_info, .flags = SEC_R },
            { 0 },
        },
    },
    { 0 },
};

/* ------------------------------------------------------------ notifications */

static int notify(uint16_t handle, const uint8_t *data, size_t len)
{
    if (!ble_gatt_link_secure() || len == 0u || len > ble_gatt_max_payload()) {
        return -1;
    }
    struct os_mbuf *om = ble_hs_mbuf_from_flat(data, (uint16_t)len);
    if (om == NULL) {
        return -2;
    }
    return ble_gatts_notify_custom(s_conn, handle, om) == 0 ? 0 : -3;     /* om is consumed in both cases */
}

void ble_gatt_set_status(const uint8_t status[CN_STATUS_LEN])
{
    memcpy(s_status, status, CN_STATUS_LEN);
    /* "on change" ignores uptime (bytes 6..9) */
    uint8_t a[CN_STATUS_LEN], b[CN_STATUS_LEN];
    memcpy(a, s_status, sizeof a);
    memcpy(b, s_status_sent, sizeof b);
    memset(&a[6], 0, 4);
    memset(&b[6], 0, 4);
    if (memcmp(a, b, sizeof a) != 0) {
        s_status_pending = true;
    }
    uint32_t t = now_ms();
    if (s_status_pending && s_sub_status && (uint32_t)(t - s_status_last_ms) >= 500u) {      /* <= 2/s */
        if (notify(h_status, s_status, sizeof s_status) == 0) {
            memcpy(s_status_sent, s_status, sizeof s_status_sent);
            s_status_pending = false;
            s_status_last_ms = t;
        }
    }
}

int ble_gatt_notify_vdata(const uint8_t *frame, size_t len)
{
    if (!s_sub_vdata) {
        return -4;
    }
    uint32_t t = now_ms();
    if (s_vd_n == 10u && (uint32_t)(t - s_vd_ring[s_vd_idx]) < 1000u) {
        return -5;                                       /* > 10 notifications/s */
    }
    if ((uint32_t)(t - s_vd_bytes_t0) >= 1000u) {
        s_vd_bytes_t0 = t;
        s_vd_bytes = 0;
    }
    if (s_vd_bytes + len > 2048u) {
        return -6;                                       /* > 2 KB/s */
    }
    int rc = notify(h_vdata, frame, len);
    if (rc == 0) {
        s_vd_ring[s_vd_idx] = t;
        s_vd_idx = (uint8_t)((s_vd_idx + 1u) % 10u);
        if (s_vd_n < 10u) {
            s_vd_n++;
        }
        s_vd_bytes += (uint32_t)len;
    }
    return rc;
}

int ble_gatt_notify_cell(const uint8_t *page, size_t len)
{
    return s_sub_cell ? notify(h_cell, page, len) : -4;
}

int ble_gatt_notify_dtc(const uint8_t *b, size_t len)
{
    return s_sub_dtc ? notify(h_dtc, b, len) : -4;
}

int ble_gatt_notify_ota(const uint8_t *b, size_t len)
{
    return s_sub_ota ? notify(h_ota_ctl, b, len) : -4;
}

/* ------------------------------------------------------------ state for the web page */

void ble_gatt_get_state(ble_gatt_state_t *s)
{
    if (s == NULL) {
        return;
    }
    memset(s, 0, sizeof *s);
    uint32_t now = now_ms();
    portENTER_CRITICAL(&s_pmux);
    s->bonded = s_pair.bonded;
    s->window_open = cn_pair_window_open(&s_pair, now);
    s->fails = s_pair.fails;
    s->replace_open = s_owner_valid && cn_pair_replace_active(&s_pair, now);
    if (s->replace_open) {
        uint32_t rleft = cn_pair_replace_left_ms(&s_pair, now) / 1000u;
        s->replace_left_s = (uint16_t)(rleft > 0xFFFFu ? 0xFFFFu : rleft);
    }
    s->blocked = (s->window_open || s->replace_open) && s_pair.fails >= CN_PAIR_MAX_FAILS;
    if (s->window_open) {
        uint32_t left = (uint32_t)(s_pair.end_ms - now);
        s->window_left_s = (uint16_t)(left / 1000u > 0xFFFFu ? 0xFFFFu : left / 1000u);
    }
    portEXIT_CRITICAL(&s_pmux);
    portENTER_CRITICAL(&s_lmux);
    s->advertising = s_adv_on;
    s->connected = s_conn != BLE_HS_CONN_HANDLE_NONE;
    s->secure = s->connected && s_secure;
    s->ctl_n84 = s_ctl_n84;
    s->ctl_n83 = s_ctl_n83;
    memcpy(s->ctl_last, s_ctl_last, sizeof s->ctl_last);
    portEXIT_CRITICAL(&s_lmux);
    s->gen = s_gen;
    s->release = s_release;
    s->refused = s_refused;
    s->replaced = s_replaced;
    s->connects = s_dg_connects;
    s->conn_failed = s_dg_conn_failed;
    s->disconnects = s_dg_disc;
    s->short_links = s_dg_short;
    s->last_disc_reason = s_dg_disc_reason;
    s->last_conn_status = s_dg_fail_status;
    s->last_link_ms = s_dg_last_link_ms;
    s->conn_itvl = s_dg_itvl;
    s->conn_latency = s_dg_lat;
    s->conn_timeout = s_dg_to;
    s->adv_age_s = s->advertising ? (uint32_t)(now - s_adv_since) / 1000u : 0u;
}

/* ------------------------------------------------------------ start */

static void on_sync(void)
{
    (void)ble_hs_util_ensure_addr(0);
    if (ble_hs_id_infer_auto(0, &s_own_addr_type) != 0) {
        ESP_LOGE(TAG, "no address");
        return;
    }
    portENTER_CRITICAL(&s_lmux);
    s_synced = true;                                     /* the self-test needs this, not just a successful init */
    portEXIT_CRITICAL(&s_lmux);
    gen_load();
    int nb = 0;
    bool nb_ok = bond_count_ok(&nb);
    bool attempted = cn_pair_sync_needs_clear(nb, s_cfg.repair_gesture);   /* single bond rule (MED-6) / re-pair gesture (HIGH-3) */
    bool cleared_ok = true;
    if (!attempted && nb_ok && cn_pair_sync_orphan(nb, peer_record_count())) {
        /* 2026-12-09: no bond is counted but a peer-key record is left (a half-written pairing): NimBLE would refuse every pairing with SMP 0x08
         * while the policy believes "no bond, window open". Nothing to protect: wipe (a failure leaves things as they were, the window still opens). */
        if (bonds_clear_all()) {
            ESP_LOGW(TAG, "orphan peer record found without a bond: store cleared");
        } else {
            ESP_LOGE(TAG, "orphan peer record found, clearing FAILED");
        }
        nb = bond_count(NULL);
    }
    if (attempted) {
        cleared_ok = bonds_clear_all();
        nb = bond_count(NULL);                           /* MED-B: re-read, never assume the wipe worked */
        if (cleared_ok) {
            ESP_LOGW(TAG, "%s: all bonds deleted", s_cfg.repair_gesture ? "re-pair gesture" : "more than one bond");
        } else {
            ESP_LOGE(TAG, "%s: bond wipe FAILED, failing closed", s_cfg.repair_gesture ? "re-pair gesture" : "more than one bond");
        }
    }
    cn_sync_result_t sr = cn_pair_sync_result(attempted, cleared_ok, nb, s_cfg.repair_gesture);
    ble_addr_t sp[2];
    int sn = bond_count(sp);
    if (sn == 1 && !sr.gesture) {
        owner_set(&sp[0]);                               /* exactly one bond: its identity is the owner (a second bond at boot: the wipe above removed all) */
    } else {
        owner_clear();
    }
    portENTER_CRITICAL(&s_pmux);
    cn_pair_init(&s_pair, s_cfg.power_on_reset || s_cfg.wake_opens_window, sr.has_bond, sr.gesture, now_ms(), s_cfg.pairing_window_ms);
    bool open = s_pair.open;
    /* 2026-12-09d: with a bond a REPLACE window opens after a power-on reset (the pairing window length) and after any other real wake (the
     * wake length; 0 = off). Only with a known owner (exactly one bond): a replacement needs an owner to protect. */
    uint32_t rep_ms = 0;
    if (s_owner_valid && s_pair.bonded && !sr.clear_failed) {     /* a failed wipe fails closed: no replace window either */
        rep_ms = s_cfg.power_on_reset ? s_cfg.pairing_window_ms : s_cfg.replace_wake_opens ? s_cfg.replace_wake_ms : 0u;
        if (rep_ms != 0u) {
            (void)cn_pair_open_replace(&s_pair, now_ms(), rep_ms);
        }
    }
    portEXIT_CRITICAL(&s_pmux);
    if (rep_ms != 0u) {
        ESP_LOGI(TAG, "replace window open for %u ms (%s, bond present)", (unsigned)rep_ms, s_cfg.power_on_reset ? "power-on" : "wake");
        (void)esp_timer_start_once(s_window_timer, (uint64_t)rep_ms * 1000u + 100000u);
    }
    if (open) {
        ESP_LOGI(TAG, "pairing window open for %u ms (%s, no bond)", (unsigned)s_cfg.pairing_window_ms, s_cfg.power_on_reset ? "power-on" : "wake");
        (void)esp_timer_start_once(s_window_timer, (uint64_t)s_cfg.pairing_window_ms * 1000u + 100000u);
#ifdef CONFIG_CARNAV_PAIRING_PASSKEY
        (void)passkey_get();                             /* creates it if needed and prints it (window open, no bond) */
#endif
    } else {
        ESP_LOGI(TAG, "pairing window closed at start (bond=%d, power-on=%d, wake=%d)", nb > 0, (int)s_cfg.power_on_reset, (int)s_cfg.wake_opens_window);
    }
    advertise();
}

/* MED-6: with MAX_BONDS = 1 an overflow must never evict the owner bond: refuse, whatever the reason. */
static int store_status(struct ble_store_status_event *event, void *arg)
{
    (void)arg;
    /* 2026-12-09d: with MAX_BONDS 2 the second slot is for a replacement. FULL is accepted (return 0) only for a central that connected in
     * the replace window, while that window is still open and at most one bond is stored; every OVERFLOW and every other FULL is refused,
     * and a refused bond never survives (on_enc_change deletes every non-owner peer). */
    if (event->event_code == BLE_STORE_EVENT_FULL && s_conn_in_replace && replace_may_start() && bond_count(NULL) <= 1) {
        return 0;
    }
    if (event->event_code == BLE_STORE_EVENT_FULL || event->event_code == BLE_STORE_EVENT_OVERFLOW) {
        if (s_refused < 0xFFFFu) {
            s_refused++;                         /* no room for this pairing: it is refused (SMP 0x08), nothing else sees it */
        }
        return BLE_HS_ENOMEM;
    }
    return 0;
}

static void on_reset(int reason)
{
    ESP_LOGE(TAG, "host reset %d", reason);
}

static void host_task(void *p)
{
    (void)p;
    nimble_port_run();
    nimble_port_freertos_deinit();
}

esp_err_t ble_gatt_start(const ble_gatt_cfg_t *cfg, const uint8_t hw_id[6], const uint8_t devinfo[CN_DEVINFO_LEN])
{
    if (cfg == NULL || hw_id == NULL || devinfo == NULL) {
        return ESP_ERR_INVALID_ARG;
    }
    s_cfg = *cfg;
    memcpy(s_devinfo, devinfo, sizeof s_devinfo);
    snprintf(s_name, sizeof s_name, "CarNav-%02X%02X", hw_id[4], hw_id[5]);
    cn_ctl_limiter_init(&s_lim);
    const esp_timer_create_args_t ta = { .callback = guard_cb, .name = "cn_ble_guard" };
    esp_err_t e = esp_timer_create(&ta, &s_guard_timer);
    if (e != ESP_OK) {
        return e;
    }
    const esp_timer_create_args_t tr = { .callback = release_cb, .name = "cn_ble_release" };
    e = esp_timer_create(&tr, &s_release_timer);
    if (e != ESP_OK) {
        return e;
    }
    const esp_timer_create_args_t tf = { .callback = adv_fast_end_cb, .name = "cn_ble_advfast" };
    e = esp_timer_create(&tf, &s_adv_timer);
    if (e != ESP_OK) {
        return e;
    }
    const esp_timer_create_args_t tw = { .callback = window_timer_cb, .name = "cn_ble_window" };
    e = esp_timer_create(&tw, &s_window_timer);
    if (e != ESP_OK) {
        return e;
    }
    cn_pair_init(&s_pair, false, true, false, 0u, 0u);   /* closed and "bonded" until on_sync decides */
    e = nimble_port_init();
    if (e != ESP_OK) {
        return e;
    }
    ble_hs_cfg.reset_cb = on_reset;
    ble_hs_cfg.sync_cb = on_sync;
    ble_hs_cfg.store_status_cb = store_status;
    ble_hs_cfg.sm_bonding = 1;
    ble_hs_cfg.sm_sc = 1;                               /* LE Secure Connections only (legacy pairing is not compiled in) */
#ifdef CONFIG_CARNAV_PAIRING_PASSKEY
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_DISPLAY_ONLY;      /* we display the passkey: MITM-protected */
    ble_hs_cfg.sm_mitm = 1;
    ble_hs_cfg.sm_sc_only = 1;
#else
    ble_hs_cfg.sm_io_cap = BLE_HS_IO_NO_INPUT_OUTPUT;   /* LESC Just Works: encrypted and bonded, NO MITM protection */
    ble_hs_cfg.sm_mitm = 0;
    ble_hs_cfg.sm_sc_only = 0;
#endif
    ble_hs_cfg.sm_our_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_hs_cfg.sm_their_key_dist = BLE_SM_PAIR_KEY_DIST_ENC | BLE_SM_PAIR_KEY_DIST_ID;
    ble_svc_gap_init();
    ble_svc_gatt_init();
    int rc = ble_gatts_count_cfg(s_svcs);
    if (rc == 0) {
        rc = ble_gatts_add_svcs(s_svcs);
    }
    if (rc != 0) {
        return ESP_FAIL;
    }
    (void)ble_svc_gap_device_name_set(s_name);
    (void)ble_att_set_preferred_mtu(247);
    ble_store_config_init();
    nimble_port_freertos_init(host_task);
    return ESP_OK;
}
