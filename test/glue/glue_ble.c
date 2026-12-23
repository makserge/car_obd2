/* SPDX-License-Identifier: Apache-2.0
 * MED-A: behavioural tests of components/ble_gatt/src/ble_gatt.c, compiled on the host against test/fake_idf.
 * The production file is included here (not copied) so the tests can see its static state. */
#include "../../components/ble_gatt/src/ble_gatt.c"

#include "glue.h"

const ble_addr_t GLUE_PEER_A = { 0, { 0xA1, 0xA2, 0xA3, 0xA4, 0xA5, 0xA6 } };
const ble_addr_t GLUE_PEER_B = { 0, { 0xB1, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6 } };

/* ------------------------------------------------------------------ accessors for the other glue tests */

void glue_ble_reset(void)
{
    memset(&s_cfg, 0, sizeof s_cfg);
    memset(s_status, 0, sizeof s_status);
    memset(s_status_sent, 0, sizeof s_status_sent);
    s_status_pending = false;
    s_status_last_ms = 0;
    h_status = h_vdata = h_cell = h_dtc = h_ota_ctl = 0;
    s_conn = BLE_HS_CONN_HANDLE_NONE;
    s_sub_status = s_sub_vdata = s_sub_cell = s_sub_dtc = s_sub_ota = false;
    s_mtu = 23;
    s_secure = false;
    s_guard_timer = NULL;
    s_window_timer = NULL;
    memset(&s_pair, 0, sizeof s_pair);
    s_pmux.count = 0;
    s_lmux.count = 0;
    s_bond_at_connect = false;
    s_conn_in_window = false;
    s_conn_in_replace = false;
    s_owner_valid = false;
    s_replaced = 0;
    s_conn_ms = 0;
    s_fast_applied = -1;
    memset(s_vd_ring, 0, sizeof s_vd_ring);
    s_vd_n = s_vd_idx = 0;
    s_vd_bytes_t0 = s_vd_bytes = 0;
    s_synced = s_adv_on = s_secure_seen = false;
    s_adv_since = 0;
    s_adv_total = 0;
    s_gen = 0;
    s_refused = 0;
    s_release = 0;
}

const ble_gatt_cfg_t *glue_ble_cfg(void)
{
    return &s_cfg;
}

void glue_ble_connect(uint16_t conn)
{
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_CONNECT;
    e.connect.status = 0;
    e.connect.conn_handle = conn;
    (void)gap_event(&e, NULL);
}

/* a connection from a known identity (the controller reports the identity address in the CONNECT event) */
void glue_ble_connect_as(uint16_t conn, const ble_addr_t *peer)
{
    fk.conn_found = true;
    memset(&fk.conn_desc, 0, sizeof fk.conn_desc);
    fk.conn_desc.peer_id_addr = *peer;
    fk.conn_desc.peer_ota_addr = *peer;
    glue_ble_connect(conn);
}

/* ENC_CHANGE with a non-zero status (no pairing happened: stale key, hang-up, timeout) */
void glue_ble_enc_status(uint16_t conn, const ble_addr_t *peer, int status)
{
    fk.conn_found = true;
    memset(&fk.conn_desc, 0, sizeof fk.conn_desc);
    fk.conn_desc.peer_id_addr = *peer;
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_ENC_CHANGE;
    e.enc_change.status = status;
    e.enc_change.conn_handle = conn;
    (void)gap_event(&e, NULL);
}

/* write_bond: NimBLE has written the peer's bond record into the store before / around ENC_CHANGE (a NEW central next to the owner's record:
 * the two-slot store of 2026-12-09d) */
void glue_ble_enc_ex(uint16_t conn, const ble_addr_t *peer, bool encrypted, bool bonded, unsigned key_size, bool authenticated, bool write_bond)
{
    fk.conn_found = true;
    memset(&fk.conn_desc, 0, sizeof fk.conn_desc);
    fk.conn_desc.sec_state.encrypted = encrypted ? 1u : 0u;
    fk.conn_desc.sec_state.bonded = bonded ? 1u : 0u;
    fk.conn_desc.sec_state.key_size = key_size & 31u;
    fk.conn_desc.sec_state.authenticated = authenticated ? 1u : 0u;
    fk.conn_desc.peer_id_addr = *peer;
    if (write_bond) {
        bool have = false;
        for (int i = 0; i < fk.n_bonds; i++) {
            have = have || ble_addr_cmp(&fk.bonds[i], peer) == 0;
        }
        if (!have && fk.n_bonds < FAKE_MAX_BONDS) {
            fk.bonds[fk.n_bonds++] = *peer;      /* NimBLE stores the new bond (may also happen after ENC_CHANGE) */
        }
    }
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_ENC_CHANGE;
    e.enc_change.status = 0;
    e.enc_change.conn_handle = conn;
    (void)gap_event(&e, NULL);
}

void glue_ble_enc(uint16_t conn, const ble_addr_t *peer, bool encrypted, bool bonded, unsigned key_size, bool authenticated)
{
    glue_ble_enc_ex(conn, peer, encrypted, bonded, key_size, authenticated, bonded && fk.n_bonds == 0);
}

void glue_ble_disconnect(uint16_t conn)
{
    (void)conn;
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_DISCONNECT;
    (void)gap_event(&e, NULL);
}

static void subscribe(uint16_t conn, uint16_t attr)
{
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_SUBSCRIBE;
    e.subscribe.conn_handle = conn;
    e.subscribe.attr_handle = attr;
    e.subscribe.cur_notify = 1;
    (void)gap_event(&e, NULL);
}

void glue_ble_subscribe_all(uint16_t conn)
{
    subscribe(conn, h_status);
    subscribe(conn, h_vdata);
    subscribe(conn, h_cell);
    subscribe(conn, h_ota_ctl);
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_MTU;
    e.mtu.conn_handle = conn;
    e.mtu.value = 247;
    (void)gap_event(&e, NULL);
}

int glue_ble_write_ctl(uint16_t conn, const uint8_t *b, uint16_t n)
{
    struct os_mbuf om;
    memset(&om, 0, sizeof om);
    (void)os_mbuf_append(&om, b, n);
    struct ble_gatt_access_ctxt c = { BLE_GATT_ACCESS_OP_WRITE_CHR, &om };
    return acc_ctl(conn, 0, &c, NULL);
}

void glue_ble_status(uint8_t out[CN_STATUS_LEN])
{
    memcpy(out, s_status, CN_STATUS_LEN);
}

void glue_ble_devinfo(uint8_t out[CN_DEVINFO_LEN])
{
    memcpy(out, s_devinfo, CN_DEVINFO_LEN);
}

uint16_t glue_ble_vdata_handle(void)
{
    return h_vdata;
}

uint16_t glue_ble_ota_ctl_handle(void)
{
    return h_ota_ctl;
}

static int ota_write(ble_gatt_access_fn *fn, uint16_t conn, const uint8_t *b, uint16_t n)
{
    struct os_mbuf om;
    memset(&om, 0, sizeof om);
    (void)os_mbuf_append(&om, b, n);
    struct ble_gatt_access_ctxt c = { BLE_GATT_ACCESS_OP_WRITE_CHR, &om };
    return fn(conn, 0, &c, NULL);
}

int glue_ble_write_ota_ctl(uint16_t conn, const uint8_t *b, uint16_t n)
{
    return ota_write(acc_ota_ctl, conn, b, n);
}

int glue_ble_write_ota_data(uint16_t conn, const uint8_t *b, uint16_t n)
{
    return ota_write(acc_ota_data, conn, b, n);
}

int glue_ble_read_ota_info(uint16_t conn, uint8_t out[BLE_GATT_OTA_INFO_LEN])
{
    struct os_mbuf om;
    memset(&om, 0, sizeof om);
    struct ble_gatt_access_ctxt c = { BLE_GATT_ACCESS_OP_READ_CHR, &om };
    int rc = acc_ota_info(conn, 0, &c, NULL);
    memcpy(out, om.data, BLE_GATT_OTA_INFO_LEN);
    return rc == 0 && om.len == BLE_GATT_OTA_INFO_LEN ? 0 : (rc != 0 ? rc : -1);
}

/* ------------------------------------------------------------------ helpers */

static ble_gatt_cfg_t C;
static int g_links, g_reqs, g_auth;
static bool g_last_conn, g_last_sec;
static int g_link_crit;
static cn_ctl_request_t g_last_req;

static void t_link(bool c, bool s)
{
    g_links++;
    g_last_conn = c;
    g_last_sec = s;
    g_link_crit = fk.crit_depth;
}
static uint8_t g_ctx_state = 2, g_ctx_stop;
static uint32_t g_ctx_age, g_ctx_caps = CN_CAP_BOND_RELEASE;
static void t_ctx(cn_ctl_ctx_t *c)
{
    memset(c, 0, sizeof *c);
    c->adapter_state = g_ctx_state;
    c->last_stop = g_ctx_stop;
    c->since_stop_ms = g_ctx_age;
    c->car_state = 2;
    c->capabilities = g_ctx_caps;          /* as main's cb_ctl_ctx: every build offers the bond release */
}
static void t_req(const cn_ctl_request_t *r)
{
    g_reqs++;
    g_last_req = *r;
}
static void t_auth(void)
{
    g_auth++;
}
static uint32_t t_clk(void)
{
    return (uint32_t)(fk.now_us / 1000);
}

static void boot(bool por, int bonds, bool gesture)
{
    fake_reset_world();
    glue_ble_reset();
    g_links = g_reqs = g_auth = 0;
    g_link_crit = -1;
    for (int i = 0; i < bonds && i < FAKE_MAX_BONDS; i++) {
        fk.bonds[i] = i == 0 ? GLUE_PEER_A : GLUE_PEER_B;
    }
    fk.n_bonds = bonds;
    memset(&C, 0, sizeof C);
    C.get_ctl_ctx = t_ctx;
    C.on_request = t_req;
    C.on_link = t_link;
    C.on_auth_failure = t_auth;
    C.clock_ms = t_clk;
    C.pairing_window_ms = 600000u;
    C.power_on_reset = por;
    C.repair_gesture = gesture;
    uint8_t mac[6] = { 1, 2, 3, 4, 5, 6 };
    uint8_t di[CN_DEVINFO_LEN];
    memset(di, 0x11, sizeof di);
    CN_ASSERT_EQ(ble_gatt_start(&C, mac, di), ESP_OK);
    CN_ASSERT(ble_hs_cfg.sync_cb != NULL);
}

static void sync_host(void)
{
    ble_hs_cfg.sync_cb();
}

static int read_attr(ble_gatt_access_fn *fn, uint16_t conn, struct os_mbuf *om)
{
    memset(om, 0, sizeof *om);
    struct ble_gatt_access_ctxt c = { BLE_GATT_ACCESS_OP_READ_CHR, om };
    return fn(conn, 0, &c, NULL);
}

static const uint8_t PROFILE1[2] = { 0x01, 0x01 };

/* ------------------------------------------------------------------ tests */

/* every REGISTERED characteristic (whatever its callback) refuses reads and writes before the link is the bond */
static void ble_every_registered_attribute_is_closed_before_the_bond(void)
{
    boot(true, 0, false);
    sync_host();
    CN_ASSERT(fk.svcs == s_svcs);
    glue_ble_connect(7);
    int n = 0;
    for (const struct ble_gatt_svc_def *sv = fk.svcs; sv->type != 0; sv++)
    for (const struct ble_gatt_chr_def *c = sv->characteristics; c->uuid != NULL; c++, n++) {
        CN_ASSERT(c->access_cb == acc_dev || c->access_cb == acc_sta || c->access_cb == acc_ctl ||
                  c->access_cb == acc_ota_ctl || c->access_cb == acc_ota_data || c->access_cb == acc_ota_info);
        struct os_mbuf om;
        CN_ASSERT_EQ(read_attr(c->access_cb, 7, &om), BLE_ATT_ERR_INSUFFICIENT_AUTHEN);
        CN_ASSERT_EQ(om.len, 0);
        CN_ASSERT_EQ(read_attr(c->access_cb, BLE_HS_CONN_HANDLE_NONE, &om), BLE_ATT_ERR_INSUFFICIENT_AUTHEN);
        memset(&om, 0, sizeof om);
        (void)os_mbuf_append(&om, PROFILE1, 2);
        struct ble_gatt_access_ctxt w = { BLE_GATT_ACCESS_OP_WRITE_CHR, &om };
        CN_ASSERT_EQ(c->access_cb(7, 0, &w, NULL), BLE_ATT_ERR_INSUFFICIENT_AUTHEN);
    }
    CN_ASSERT_EQ(n, 9);                          /* 6 CarNav (DTC_CORE_SCOPE.md adds u_dtc) + 3 OTA (OTA_PROTOCOL.md section 3) */
    CN_ASSERT_EQ(g_reqs, 0);
    CN_ASSERT(!ble_gatt_link_secure());
    CN_ASSERT_EQ(ble_gatt_max_payload(), 0);
    CN_ASSERT(g_links >= 1 && g_last_conn && !g_last_sec);
}

static void ble_first_bond_in_the_window_wins_and_closes_it(void)
{
    boot(true, 0, false);
    sync_host();
    CN_ASSERT(ble_gatt_pairing_window_open());
    CN_ASSERT_EQ(fk.adv_starts, 1);
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_NONE);
    glue_ble_connect(3);
    glue_ble_enc(3, &GLUE_PEER_A, true, true, 16, false);
    CN_ASSERT(ble_gatt_link_secure());
    CN_ASSERT(!ble_gatt_pairing_window_open());
    CN_ASSERT(g_last_conn && g_last_sec);
    struct os_mbuf om;
    CN_ASSERT_EQ(read_attr(acc_dev, 3, &om), 0);
    CN_ASSERT_EQ(om.len, CN_DEVINFO_LEN);
    CN_ASSERT_EQ(read_attr(acc_dev, 4, &om), BLE_ATT_ERR_INSUFFICIENT_AUTHEN);      /* another handle: refused */
    CN_ASSERT_EQ(glue_ble_write_ctl(3, PROFILE1, 2), 0);
    CN_ASSERT_EQ(g_reqs, 1);
    CN_ASSERT_EQ(g_last_req.op, CN_CTL_OP_SET_POLL_PROFILE);
    CN_ASSERT_EQ(g_last_req.arg0, 1);
    CN_ASSERT_EQ(g_auth, 0);
}

/* 10v: every Control write the parser refuses is counted (0x84 wrong state, 0x83 spacing) and the last 0x84 is kept in words, for GET /api/status ble.ctl */
static void ble_control_refusals_are_counted_and_the_last_0x84_is_recorded(void)
{
    boot(true, 0, false);
    sync_host();
    glue_ble_connect(3);
    glue_ble_enc(3, &GLUE_PEER_A, true, true, 16, false);
    ble_gatt_state_t s0, s1;
    ble_gatt_get_state(&s0);
    g_ctx_caps = CN_CAP_BOND_RELEASE | CN_CAP_DTC_READ;
    g_ctx_state = 1;                                                          /* the rest state, no read outstanding */
    g_ctx_stop = 11;
    g_ctx_age = 3900;
    const uint8_t dtc[2] = { CN_CTL_OP_REQUEST_DTC, 0 };
    CN_ASSERT_EQ(glue_ble_write_ctl(3, dtc, 2), (int)CN_ATT_ERR_STATE);
    ble_gatt_get_state(&s1);
    CN_ASSERT_EQ(s1.ctl_n84, s0.ctl_n84 + 1);
    CN_ASSERT(strcmp(s1.ctl_last, "op 0x04 st 1 stop 11 age 3900 ms job 0 lock 0") == 0);
    g_ctx_state = 2;
    g_ctx_stop = 0;
    g_ctx_age = 0;
    g_ctx_caps = CN_CAP_BOND_RELEASE;
    fake_advance_ms(10);
    const uint8_t prof[2] = { CN_CTL_OP_SET_POLL_PROFILE, 1 };
    CN_ASSERT_EQ(glue_ble_write_ctl(3, prof, 2), 0);
    fake_advance_ms(100);
    CN_ASSERT_EQ(glue_ble_write_ctl(3, prof, 2), (int)CN_ATT_ERR_RATE);      /* 1 s spacing of two batch requests */
    ble_gatt_get_state(&s1);
    CN_ASSERT_EQ(s1.ctl_n83, s0.ctl_n83 + 1);
    CN_ASSERT_EQ(s1.ctl_n84, s0.ctl_n84 + 1);
}

static void ble_only_the_stored_identity_becomes_secure(void)
{
    boot(false, 1, false);
    sync_host();
    CN_ASSERT(!ble_gatt_pairing_window_open());
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_CONN);       /* accept list holding the bond */
    CN_ASSERT_EQ(fk.wl_count, 1);
    glue_ble_connect(5);
    glue_ble_enc(5, &GLUE_PEER_B, true, true, 16, false);         /* encrypted and bonded, but not THE bond */
    CN_ASSERT(!ble_gatt_link_secure());
    CN_ASSERT_EQ(g_auth, 1);
    CN_ASSERT_EQ(fk.last_term_reason, BLE_ERR_AUTH_FAIL);
    CN_ASSERT(ble_addr_cmp(&fk.last_deleted, &GLUE_PEER_B) == 0 || fake_count("ble_store_util_delete_peer") == 0);   /* only the stranger's records, never the owner's */
    CN_ASSERT(ble_addr_cmp(&fk.last_deleted, &GLUE_PEER_A) != 0);
    CN_ASSERT_EQ(fk.n_bonds, 1);
    CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_A) == 0);
    struct os_mbuf om;
    CN_ASSERT_EQ(read_attr(acc_sta, 5, &om), BLE_ATT_ERR_INSUFFICIENT_AUTHEN);
    glue_ble_disconnect(5);
    glue_ble_connect(6);
    glue_ble_enc(6, &GLUE_PEER_A, true, true, 16, false);
    CN_ASSERT(ble_gatt_link_secure());
    CN_ASSERT_EQ(read_attr(acc_sta, 6, &om), 0);
}

static void ble_weak_links_are_refused_in_the_window(void)
{
    boot(true, 0, false);
    sync_host();
    glue_ble_connect(2);
    glue_ble_enc(2, &GLUE_PEER_A, true, true, 7, false);           /* short key */
    CN_ASSERT(!ble_gatt_link_secure());
    glue_ble_disconnect(2);
    fk.n_bonds = 0;
    glue_ble_connect(2);
    glue_ble_enc(2, &GLUE_PEER_A, false, false, 16, false);        /* not encrypted */
    CN_ASSERT(!ble_gatt_link_secure());
    CN_ASSERT_EQ(g_auth, 2);
    CN_ASSERT(fake_count("ble_store_util_delete_peer") >= 1);     /* a bond that failed the policy does not survive */
}

static void ble_subscriptions_before_the_bond_are_ignored(void)
{
    boot(true, 0, false);
    sync_host();
    glue_ble_connect(9);
    glue_ble_subscribe_all(9);
    uint8_t st[CN_STATUS_LEN];
    memset(st, 0x22, sizeof st);
    fake_advance_ms(1000);
    ble_gatt_set_status(st);
    CN_ASSERT_EQ(fk.notifies, 0);
    glue_ble_enc(9, &GLUE_PEER_A, true, true, 16, false);
    fake_advance_ms(1000);
    st[0] = 3;
    ble_gatt_set_status(st);
    CN_ASSERT_EQ(fk.notifies, 0);                                   /* the early subscription did not count */
    glue_ble_subscribe_all(9);
    fake_advance_ms(1000);
    st[0] = 4;
    ble_gatt_set_status(st);
    CN_ASSERT_EQ(fk.notifies, 1);
    CN_ASSERT_EQ(fk.last_notify_attr, h_status);
}

static void ble_repair_gesture_wipes_everything_and_opens_the_window(void)
{
    boot(true, 1, true);
    sync_host();
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 1);
    CN_ASSERT_EQ(fk.n_bonds, 0);
    CN_ASSERT(ble_gatt_pairing_window_open());
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_NONE);
    glue_ble_connect(1);
    glue_ble_enc(1, &GLUE_PEER_B, true, true, 16, false);          /* a new phone pairs */
    CN_ASSERT(ble_gatt_link_secure());
}

static void ble_failed_wipe_fails_closed(void)
{
    boot(true, 1, true);
    fk.store_clear_rc = 5;
    sync_host();
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 1);
    CN_ASSERT_EQ(fk.n_bonds, 1);                                    /* the bond stays */
    CN_ASSERT(!ble_gatt_pairing_window_open());                    /* no window: the gesture is not honoured */
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_CONN);
    glue_ble_connect(1);
    glue_ble_enc(1, &GLUE_PEER_B, true, true, 16, false);
    CN_ASSERT(!ble_gatt_link_secure());
}

static void ble_no_bond_no_window_no_advertising(void)
{
    boot(false, 0, false);
    sync_host();
    CN_ASSERT(!ble_gatt_pairing_window_open());
    CN_ASSERT_EQ(fk.adv_starts, 0);
    boot(false, 2, false);                                          /* more than one bond: all deleted (MED-6) */
    sync_host();
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 1);
    CN_ASSERT_EQ(fk.n_bonds, 0);
    CN_ASSERT_EQ(fk.adv_starts, 0);
}

static void ble_guard_drops_unauthenticated_centrals(void)
{
    boot(false, 1, false);                                           /* bond, window closed */
    sync_host();
    glue_ble_connect(4);
    fake_advance_ms(1000);                                          /* 2026-12-03: with a bond at connect the guard is 5 s (GUARD_US_BONDED) */
    CN_ASSERT_EQ(fk.terminates, 0);
    for (int i = 0; i < 4; i++) {
        fake_advance_ms(1000);
    }
    CN_ASSERT_EQ(fk.terminates, 1);
    CN_ASSERT_EQ(fk.last_term_reason, BLE_ERR_AUTH_FAIL);
    /* round-3 LOW-7: inside the window an unauthenticated central is kept for at most 60 s, not the whole window */
    boot(true, 0, false);
    sync_host();
    glue_ble_connect(4);
    for (int i = 0; i < 59; i++) {
        fake_advance_ms(1000);
    }
    CN_ASSERT_EQ(fk.terminates, 0);
    CN_ASSERT(ble_gatt_pairing_window_open());
    fake_advance_ms(1000);
    fake_advance_ms(1000);
    CN_ASSERT_EQ(fk.terminates, 1);
    CN_ASSERT(ble_gatt_pairing_window_open());                     /* the window itself stays open for the owner */
}

/* round-3 LOW-6: every link change is written and posted inside the link lock, the 1 s re-post as well */
static void conn_update(uint16_t conn, int status)
{
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_CONN_UPDATE;
    e.conn_update.status = status;
    e.conn_update.conn_handle = conn;
    (void)gap_event(&e, NULL);
}

/* B-8: the slow interval waits 30 s after the link became secure, fast is immediate, applied only when the controller confirms */
static void ble_slow_interval_waits_and_is_confirmed_by_the_controller(void)
{
    boot(false, 1, false);
    sync_host();
    glue_ble_connect(5);
    glue_ble_enc(5, &GLUE_PEER_A, true, true, 16, false);
    CN_ASSERT(ble_gatt_link_secure());
    ble_gatt_set_fast_connection(false);
    CN_ASSERT_EQ(fake_count("ble_gap_update_params"), 0);             /* just secure: the app is still discovering */
    fake_advance_ms(29000);
    ble_gatt_set_fast_connection(false);
    CN_ASSERT_EQ(fake_count("ble_gap_update_params"), 0);
    fake_advance_ms(2000);
    ble_gatt_set_fast_connection(false);
    CN_ASSERT_EQ(fake_count("ble_gap_update_params"), 1);
    ble_gatt_set_fast_connection(false);                              /* asked, not confirmed yet: not asked again at once */
    CN_ASSERT_EQ(fake_count("ble_gap_update_params"), 1);
    conn_update(5, 0);
    fake_advance_ms(10000);
    ble_gatt_set_fast_connection(false);                              /* confirmed: nothing more to do */
    CN_ASSERT_EQ(fake_count("ble_gap_update_params"), 1);
    ble_gatt_set_fast_connection(true);                               /* fast is never held back */
    CN_ASSERT_EQ(fake_count("ble_gap_update_params"), 2);
}

/* B-8: a refused or unanswered request is asked again after 3 s, not every 100 ms and not never */
static void ble_connection_update_is_retried_after_a_failure(void)
{
    boot(false, 1, false);
    sync_host();
    glue_ble_connect(5);
    glue_ble_enc(5, &GLUE_PEER_A, true, true, 16, false);
    int base = fake_count("ble_gap_update_params");                   /* calls of earlier tests stay in the record */
    ble_gatt_set_fast_connection(true);
    CN_ASSERT_EQ(fake_count("ble_gap_update_params"), base + 1);
    conn_update(5, 0x3E);                                             /* the controller failed it */
    ble_gatt_set_fast_connection(true);
    CN_ASSERT_EQ(fake_count("ble_gap_update_params"), base + 1);       /* inside the retry delay */
    fake_advance_ms(3100);
    ble_gatt_set_fast_connection(true);
    CN_ASSERT_EQ(fake_count("ble_gap_update_params"), base + 2);
    fake_advance_ms(3100);                                            /* no answer at all: asked once more */
    ble_gatt_set_fast_connection(true);
    CN_ASSERT_EQ(fake_count("ble_gap_update_params"), base + 3);
}

/* B-7: Service Changed once after a layout change (no stored version), not on every secure link */
static void ble_service_changed_is_sent_once_per_layout_version(void)
{
    boot(false, 1, false);
    sync_host();
    (void)nvs_flash_init();                                           /* main initialises the NVS before the BLE stack */
    fake_nvs_set("cn_ble", "dbv", 1u);                                /* an adapter reflashed from the layout before the DTC characteristic */
    int base = fake_count("ble_svc_gatt_changed 1 65535");
    glue_ble_connect(5);
    glue_ble_enc(5, &GLUE_PEER_A, true, true, 16, false);
    CN_ASSERT_EQ(fake_count("ble_svc_gatt_changed 1 65535"), base + 1);
    glue_ble_disconnect(5);
    glue_ble_connect(6);
    glue_ble_enc(6, &GLUE_PEER_A, true, true, 16, false);
    CN_ASSERT(ble_gatt_link_secure());
    CN_ASSERT_EQ(fake_count("ble_svc_gatt_changed 1 65535"), base + 1);   /* the stored version matches now */
}

/* Owner release: the bonded secure device writes [0x23, 0xA5]; 300 ms later the bond is gone, the link ends and the window is open */
static void ble_bond_release_by_the_bonded_device(void)
{
    boot(false, 1, false);
    sync_host();
    glue_ble_connect(5);
    glue_ble_enc(5, &GLUE_PEER_A, true, true, 16, false);
    CN_ASSERT(ble_gatt_link_secure());
    const uint8_t wrong[2] = { CN_CTL_OP_RELEASE_BOND, 0x00 };
    CN_ASSERT(glue_ble_write_ctl(5, wrong, 2) != 0);                  /* no confirmation byte: refused, the bond stays */
    fake_advance_ms(500);
    CN_ASSERT(!ble_gatt_pairing_window_open());
    int clears = fake_count("ble_store_clear");
    const uint8_t rel[2] = { CN_CTL_OP_RELEASE_BOND, CN_CTL_RELEASE_CONFIRM };
    CN_ASSERT_EQ(glue_ble_write_ctl(5, rel, 2), 0);                   /* answered at once */
    CN_ASSERT_EQ(fake_count("ble_store_clear"), clears);              /* but nothing happens before the answer has left */
    fake_advance_ms(400);
    CN_ASSERT_EQ(fake_count("ble_store_clear"), clears + 1);          /* the bond is wiped */
    CN_ASSERT(ble_gatt_pairing_window_open());                        /* and a new device may pair */
    CN_ASSERT_EQ(fk.n_bonds, 0);
}

/* the opcode needs the secure bonded link: an unencrypted central cannot release anything */
static void ble_bond_release_needs_the_secure_link(void)
{
    boot(false, 1, false);
    sync_host();
    glue_ble_connect(5);
    const uint8_t rel[2] = { CN_CTL_OP_RELEASE_BOND, CN_CTL_RELEASE_CONFIRM };
    CN_ASSERT(glue_ble_write_ctl(5, rel, 2) != 0);
    int clears = fake_count("ble_store_clear");
    fake_advance_ms(1000);
    CN_ASSERT_EQ(fake_count("ble_store_clear"), clears);
    CN_ASSERT_EQ(fk.n_bonds, 1);
}

/* a bondless adapter reopens its window at a real wake, a bonded one does not, and an unconfirmed wake does not */
static void ble_wake_reopens_the_window_only_without_a_bond(void)
{
    boot(false, 0, false);                                           /* deep-sleep wake, no bond: closed (as before) */
    sync_host();
    CN_ASSERT(!ble_gatt_pairing_window_open());
    fake_reset_world();
    boot(false, 0, false);
    C.wake_opens_window = true;
    CN_ASSERT_EQ(ble_gatt_start(&C, (uint8_t[6]){ 1, 2, 3, 4, 5, 6 }, (uint8_t[CN_DEVINFO_LEN]){ 0 }), ESP_OK);
    sync_host();
    CN_ASSERT(ble_gatt_pairing_window_open());                       /* real wake, no bond: open */
    boot(false, 1, false);
    C.wake_opens_window = true;
    CN_ASSERT_EQ(ble_gatt_start(&C, (uint8_t[6]){ 1, 2, 3, 4, 5, 6 }, (uint8_t[CN_DEVINFO_LEN]){ 0 }), ESP_OK);
    sync_host();
    CN_ASSERT(!ble_gatt_pairing_window_open());                      /* real wake, bonded: never opens by itself */
}

/* statuses that are no failed pairing (stale key, hang-up, no answer) never close the window; real failures still do after 3 */
static void ble_link_endings_without_a_pairing_do_not_burn_the_attempts(void)
{
    boot(true, 0, false);
    sync_host();
    CN_ASSERT(ble_gatt_pairing_window_open());
    const int quiet[3] = { BLE_HS_ENOENT, BLE_HS_ENOTCONN, BLE_HS_ETIMEOUT };
    for (int round = 0; round < 3; round++) {
        for (int k = 0; k < 3; k++) {
            glue_ble_connect(5);
            struct ble_gap_event e;
            memset(&e, 0, sizeof e);
            e.type = BLE_GAP_EVENT_ENC_CHANGE;
            e.enc_change.status = quiet[k];
            e.enc_change.conn_handle = 5;
            (void)gap_event(&e, NULL);
            glue_ble_disconnect(5);
        }
    }
    CN_ASSERT(ble_gatt_pairing_window_open());                       /* nine stale / hung-up / timed-out links: still open */
    for (int i = 0; i < 3; i++) {
        glue_ble_connect(5);
        struct ble_gap_event e;
        memset(&e, 0, sizeof e);
        e.type = BLE_GAP_EVENT_ENC_CHANGE;
        e.enc_change.status = 1;                                     /* a real failure */
        e.enc_change.conn_handle = 5;
        (void)gap_event(&e, NULL);
        glue_ble_disconnect(5);
    }
    CN_ASSERT(!pairing_may_start());                                 /* three real failures end the pairing attempts of this power-on */
}

static void ble_link_state_is_posted_under_the_link_lock(void)
{
    boot(true, 0, false);
    sync_host();
    glue_ble_connect(8);
    CN_ASSERT(g_link_crit > 0);
    glue_ble_enc(8, &GLUE_PEER_A, true, true, 16, false);
    CN_ASSERT(g_link_crit > 0 && g_last_sec);
    g_link_crit = -1;
    ble_gatt_repost_link();
    CN_ASSERT(g_link_crit > 0 && g_last_conn && g_last_sec);
    glue_ble_disconnect(8);
    CN_ASSERT(g_link_crit > 0 && !g_last_conn && !g_last_sec);
    ble_gatt_repost_link();
    CN_ASSERT(!g_last_conn && !g_last_sec);
    CN_ASSERT_EQ(fk.crit_depth, 0);
    CN_ASSERT_EQ(fk.crit_unbalanced, 0);
    CN_ASSERT_EQ(fk.log_in_crit, 0);
}

static void ble_vehicle_data_budget_and_size(void)
{
    boot(true, 0, false);
    sync_host();
    glue_ble_connect(1);
    glue_ble_enc(1, &GLUE_PEER_A, true, true, 16, false);
    uint8_t fr[200];
    memset(fr, 1, sizeof fr);
    CN_ASSERT(ble_gatt_notify_vdata(fr, 10) < 0);                   /* not subscribed */
    glue_ble_subscribe_all(1);
    CN_ASSERT_EQ(ble_gatt_max_payload(), 244);
    int sent = 0;
    for (int i = 0; i < 15; i++) {
        if (ble_gatt_notify_vdata(fr, 100) == 0) {
            sent++;
        }
    }
    CN_ASSERT_EQ(sent, 10);                                          /* <= 10 notifications per second */
    CN_ASSERT(ble_gatt_notify_vdata(fr, 245) < 0);                  /* never above ATT MTU - 3 */
}

/* ------------------------------------------------------------------ 2026-12-09: pairing recovery (spec 2026-12-08 B, F1) */

static void enc_fail(uint16_t conn, int status)
{
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_ENC_CHANGE;
    e.enc_change.status = status;
    e.enc_change.conn_handle = conn;
    (void)gap_event(&e, NULL);
}

static void fail_pairings(int n)
{
    for (int i = 0; i < n; i++) {
        glue_ble_connect(5);
        enc_fail(5, 1);
        glue_ble_disconnect(5);
    }
}

static void sync_with_nvs(void)
{
    (void)nvs_flash_init();
    sync_host();
}

/* a peer-key record without an our-key record (no bond counted): cleared at sync, the window opens, the adapter advertises */
static void ble_orphan_peer_record_is_cleared_at_sync(void)
{
    boot(true, 0, false);
    fake_nvs_wipe();
    fk.orphan_peers = 1;
    sync_with_nvs();
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 1);
    CN_ASSERT_EQ(fk.orphan_peers, 0);
    CN_ASSERT_EQ(fk.n_bonds, 0);
    CN_ASSERT(ble_gatt_pairing_window_open());
    CN_ASSERT_EQ(fk.adv_starts, 1);
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_NONE);
    ble_gatt_state_t s;
    ble_gatt_get_state(&s);
    CN_ASSERT(!s.bonded && s.window_open);
    CN_ASSERT_EQ(s.gen, 1);                                          /* a wipe counts as a new generation */
    /* the same orphan on a timer wake (window closed): wiped too, no advertising */
    boot(false, 0, false);
    fk.orphan_peers = 2;
    sync_with_nvs();
    CN_ASSERT_EQ(fk.orphan_peers, 0);
    CN_ASSERT_EQ(fk.adv_starts, 0);
}

/* nothing to clear: no wipe call, no NVS write at every boot (wear) */
static void ble_clean_or_bonded_store_is_not_wiped_at_sync(void)
{
    boot(true, 0, false);
    fake_nvs_wipe();
    sync_with_nvs();
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 0);
    CN_ASSERT_EQ(fake_count("nvs_set_u8 cn_ble bgen"), 0);
    boot(false, 1, false);                                           /* a real bond (and its peer record) is never touched */
    sync_with_nvs();
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 0);
    CN_ASSERT_EQ(fk.n_bonds, 1);
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_CONN);
    boot(false, 1, false);                                           /* a bond plus an extra peer record: the owner bond stays (owner decision) */
    fk.orphan_peers = 1;
    sync_with_nvs();
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 0);
    CN_ASSERT_EQ(fk.n_bonds, 1);
}

/* an unreadable store is not "no bond": the bond might exist, nothing is wiped */
static void ble_unreadable_store_is_never_wiped(void)
{
    boot(true, 1, false);
    fk.bonded_rc = 7;
    fk.orphan_peers = 1;
    sync_with_nvs();
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 0);
    CN_ASSERT_EQ(fk.n_bonds, 1);
    boot(true, 0, false);                                            /* bond count fine (0), peer count unreadable: treated as an orphan */
    fk.count_rc = 7;
    sync_with_nvs();
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 1);
}

/* a failed orphan wipe changes nothing else: the window still opens, the next boot tries again */
static void ble_failed_orphan_wipe_leaves_the_window_alone(void)
{
    boot(true, 0, false);
    fk.orphan_peers = 1;
    fk.store_clear_rc = 5;
    sync_with_nvs();
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 1);
    CN_ASSERT_EQ(fk.orphan_peers, 1);
    CN_ASSERT(ble_gatt_pairing_window_open());
}

/* the release resets the failure counter, answers pending until the wipe ran, and then reports the result */
static void ble_release_resets_the_failure_counter_and_reports_after_the_wipe(void)
{
    boot(true, 0, false);
    sync_with_nvs();
    fail_pairings(3);
    ble_gatt_state_t s;
    ble_gatt_get_state(&s);
    CN_ASSERT(s.window_open && s.blocked && s.fails == 3 && s.release == 0);
    CN_ASSERT(!pairing_may_start());
    ble_gatt_release_bond();
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.release, 1);                                      /* pending: nothing has been wiped yet */
    CN_ASSERT(s.blocked);
    fake_advance_ms(400);
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.release, 2);
    CN_ASSERT(s.window_open && !s.blocked && s.fails == 0);
    CN_ASSERT(pairing_may_start());
    CN_ASSERT_EQ(fk.rsp_mfg[2], 0x22);                               /* the advertisement shows window open, not blocked */
}

static void ble_release_of_a_bond_and_a_failed_wipe_are_reported_honestly(void)
{
    boot(false, 1, false);
    sync_with_nvs();
    ble_gatt_state_t s;
    ble_gatt_get_state(&s);
    CN_ASSERT(s.bonded && !s.window_open && s.release == 0);
    ble_gatt_release_bond();
    ble_gatt_get_state(&s);
    CN_ASSERT(s.bonded && s.release == 1);                           /* still bonded, pending */
    fake_advance_ms(400);
    ble_gatt_get_state(&s);
    CN_ASSERT(!s.bonded && s.window_open && s.release == 2);
    boot(false, 1, false);
    sync_with_nvs();
    fk.store_clear_rc = 5;
    ble_gatt_release_bond();
    fake_advance_ms(400);
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.release, 3);                                      /* the wipe failed: said so */
    CN_ASSERT(s.bonded && !s.window_open);
    CN_ASSERT_EQ(fk.n_bonds, 1);
}

/* the old state byte stays where it was; flags and the bond generation are appended */
static void ble_advertisement_appends_flags_and_generation(void)
{
    boot(true, 0, false);
    fake_nvs_wipe();
    sync_with_nvs();
    CN_ASSERT_EQ(fk.rsp_mfg_len, 4);                                 /* format 2 (2026-12-09d): FF FF <flags> <gen> */
    CN_ASSERT(fk.rsp_mfg[0] == 0xFF && fk.rsp_mfg[1] == 0xFF);
    CN_ASSERT_EQ(fk.rsp_mfg[2], 0x22);                               /* format 2, window open, no bond */
    CN_ASSERT_EQ(fk.rsp_mfg[3], 0);
    glue_ble_connect(5);
    glue_ble_enc(5, &GLUE_PEER_A, true, true, 16, false);            /* first bond */
    glue_ble_disconnect(5);
    CN_ASSERT_EQ(fk.rsp_mfg[2], 0x21);                               /* bonded */
    CN_ASSERT_EQ(fk.rsp_mfg[3], 1);                                  /* generation 1 */
    uint32_t v = 0;
    CN_ASSERT(fake_nvs_get("cn_ble", "bgen", &v) && v == 1u);
    boot(true, 0, false);                                            /* blocked after 3 failed pairings */
    fake_nvs_wipe();
    sync_with_nvs();
    fail_pairings(3);
    CN_ASSERT_EQ(fk.rsp_mfg[2], 0x26);                               /* window open but blocked */
    boot(false, 0, false);                                           /* silent (no bond, window closed): nothing advertised */
    sync_with_nvs();
    CN_ASSERT_EQ(fk.adv_starts, 0);
}

/* the generation counts every new bond and every wipe and survives a reboot */
static void ble_bond_generation_counts_bonds_and_wipes_and_survives_a_reboot(void)
{
    boot(true, 0, false);
    fake_nvs_wipe();
    sync_with_nvs();
    glue_ble_connect(5);
    glue_ble_enc(5, &GLUE_PEER_A, true, true, 16, false);
    ble_gatt_state_t s;
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.gen, 1);
    boot(false, 1, false);                                           /* reboot with the bond */
    sync_with_nvs();
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.gen, 1);
    glue_ble_connect(5);
    glue_ble_enc(5, &GLUE_PEER_A, true, true, 16, false);            /* the bonded device reconnects: no new generation */
    ble_gatt_get_state(&s);
    CN_ASSERT(s.secure && s.connected && s.gen == 1);
    ble_gatt_release_bond();
    fake_advance_ms(400);
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.gen, 2);                                          /* the wipe */
    glue_ble_disconnect(5);                                          /* the terminated link ends: the advertisement is rebuilt */
    CN_ASSERT_EQ(fk.rsp_mfg[3], 2);
    boot(true, 0, false);
    fake_nvs_set("cn_ble", "bgen", 255u);                            /* the byte wraps */
    sync_with_nvs();
    glue_ble_connect(5);
    glue_ble_enc(5, &GLUE_PEER_B, true, true, 16, false);
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.gen, 0);
}

/* the store-full refusals (the one-bond policy answering) are counted; the policy itself is unchanged */
static void ble_refused_pairings_are_counted_and_still_refused(void)
{
    boot(false, 1, false);
    sync_host();
    struct ble_store_status_event ev;
    memset(&ev, 0, sizeof ev);
    ev.event_code = BLE_STORE_EVENT_FULL;
    CN_ASSERT_EQ(ble_hs_cfg.store_status_cb(&ev, NULL), BLE_HS_ENOMEM);
    ev.event_code = BLE_STORE_EVENT_OVERFLOW;
    CN_ASSERT_EQ(ble_hs_cfg.store_status_cb(&ev, NULL), BLE_HS_ENOMEM);
    ble_gatt_state_t s;
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.refused, 2);
    CN_ASSERT_EQ(fk.n_bonds, 1);
}

/* the snapshot: window countdown and link flags */
static void ble_state_snapshot_shows_window_and_link(void)
{
    boot(true, 0, false);
    sync_host();
    ble_gatt_state_t s;
    ble_gatt_get_state(&s);
    CN_ASSERT(s.window_open && !s.bonded && !s.connected && s.advertising);
    CN_ASSERT(s.window_left_s >= 599 && s.window_left_s <= 600);
    fake_advance_ms(100000);
    ble_gatt_get_state(&s);
    CN_ASSERT(s.window_left_s >= 499 && s.window_left_s <= 500);
    glue_ble_connect(5);
    ble_gatt_get_state(&s);
    CN_ASSERT(s.connected && !s.secure && !s.advertising);
    fake_advance_ms(600000);
    ble_gatt_get_state(&s);
    CN_ASSERT(!s.window_open && s.window_left_s == 0);
}

/* 2026-12-10i: link diagnostics (the car box's link that collapses 0.2 s after it came up): connects, short links, the last reason, parameters, advertising age */
static void ble_link_diagnostics_count_short_links_and_keep_the_last_reason(void)
{
    boot(true, 0, false);
    sync_host();
    ble_gatt_state_t s;
    ble_gatt_get_state(&s);
    const ble_gatt_state_t b0 = s;                                             /* the counters live since boot of the process: compare with this */
    fake_advance_ms(7000);
    ble_gatt_get_state(&s);
    CN_ASSERT(s.advertising && s.adv_age_s >= 6u && s.adv_age_s <= 8u);
    fk.conn_found = true;
    memset(&fk.conn_desc, 0, sizeof fk.conn_desc);
    fk.conn_desc.conn_itvl = 24;
    fk.conn_desc.conn_latency = 0;
    fk.conn_desc.supervision_timeout = 500;
    glue_ble_connect(5);
    fake_advance_ms(245);
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_DISCONNECT;
    e.disconnect.reason = 0x3E + 0x200;
    (void)gap_event(&e, NULL);
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.connects, b0.connects + 1);
    CN_ASSERT_EQ(s.disconnects, b0.disconnects + 1);
    CN_ASSERT_EQ(s.short_links, b0.short_links + 1);
    CN_ASSERT_EQ(s.last_disc_reason, 0x23E);
    CN_ASSERT(s.last_link_ms >= 240u && s.last_link_ms <= 260u);
    CN_ASSERT_EQ(s.conn_itvl, 24);
    CN_ASSERT_EQ(s.conn_timeout, 500);
    glue_ble_connect(6);                                                       /* a long link is not a short one */
    fake_advance_ms(5000);
    e.disconnect.reason = 0x13;
    (void)gap_event(&e, NULL);
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.connects, b0.connects + 2);
    CN_ASSERT_EQ(s.short_links, b0.short_links + 1);
    CN_ASSERT_EQ(s.last_disc_reason, 0x13);
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_CONNECT;
    e.connect.status = 62;
    (void)gap_event(&e, NULL);
    ble_gatt_get_state(&s);
    CN_ASSERT_EQ(s.conn_failed, b0.conn_failed + 1);
    CN_ASSERT_EQ(s.last_conn_status, 62);
}

/* ------------------------------------------------------------------ 2026-12-09d R2: automatic replacement of the bond
 * Fake store: two bond slots (NimBLE CONFIG_BT_NIMBLE_MAX_BONDS 2). A NEW central that pairs has its record written next to the owner's
 * BEFORE ENC_CHANGE (the code comment at on_enc_change says the order varies; both orders are tolerated by the policy). */

static void boot_ex(bool por, int bonds, bool wake_opens)
{
    boot(por, bonds, false);
    C.wake_opens_window = wake_opens;
    C.replace_wake_opens = wake_opens;
    C.replace_wake_ms = 180000u;
    s_cfg = C;                                       /* ble_gatt_start copied the old config: the test sets the fields after the start */
}

static uint8_t adv_flags(void)
{
    return fk.rsp_mfg[2];
}

static void sync_replace(bool por, bool wake_opens)
{
    boot_ex(por, 1, wake_opens);
    s_cfg.power_on_reset = por;
    sync_host();
}

static void ble_replace_power_on_opens_the_window_and_a_new_central_takes_over(void)
{
    sync_replace(true, true);
    CN_ASSERT(replace_may_start());
    CN_ASSERT(!ble_gatt_pairing_window_open());                      /* it is not the normal window */
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_NONE);         /* unfiltered: the new central must be able to connect */
    CN_ASSERT_EQ(fk.wl_sets, 0);
    CN_ASSERT_EQ(fk.rsp_mfg_len, CN_ADV_MFG_LEN);
    CN_ASSERT_EQ(adv_flags(), 0x29);                                 /* format 2, bonded, replace */
    CN_ASSERT_EQ(fk.rsp_mfg[3], 0);
    ble_gatt_state_t gs;
    ble_gatt_get_state(&gs);
    CN_ASSERT(gs.replace_open && gs.bonded && gs.replace_left_s >= 599 && gs.replaced == 0);
    glue_ble_connect_as(3, &GLUE_PEER_B);
    CN_ASSERT(s_conn_in_replace);
    CN_ASSERT_EQ(fk.terminates, 0);                                  /* a stranger may stay inside the window */
    glue_ble_enc_ex(3, &GLUE_PEER_B, true, true, 16, false, true);   /* B pairs: its record is stored next to A's, then ENC_CHANGE */
    CN_ASSERT(ble_gatt_link_secure());
    CN_ASSERT_EQ(fk.n_bonds, 1);                                     /* exactly one bond: the new peer */
    CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_B) == 0);
    CN_ASSERT(ble_addr_cmp(&fk.last_deleted, &GLUE_PEER_A) == 0);    /* the OLD bond was deleted, after the success */
    CN_ASSERT(owner_is(&GLUE_PEER_B) && !owner_is(&GLUE_PEER_A));
    CN_ASSERT_EQ(s_gen, 1);                                          /* a new bond */
    CN_ASSERT_EQ(s_replaced, 1);
    CN_ASSERT(!replace_active());                                    /* window closed */
    ble_gatt_get_state(&gs);
    CN_ASSERT(!gs.replace_open && gs.bonded && gs.replaced == 1 && gs.gen == 1);
    CN_ASSERT_EQ(g_auth, 0);
    struct os_mbuf om;
    CN_ASSERT_EQ(read_attr(acc_sta, 3, &om), 0);
    glue_ble_disconnect(3);
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_CONN);         /* the accept list holds the new identity */
    CN_ASSERT_EQ(fk.wl_count, 1);
    CN_ASSERT_EQ(adv_flags(), 0x21);
    CN_ASSERT_EQ(fk.rsp_mfg[3], 1);
    /* the replaced device: dropped at once if it still gets through (unfiltered fallback), and its pairing never creates a bond */
    int t0 = fk.terminates;
    glue_ble_connect_as(4, &GLUE_PEER_A);
    CN_ASSERT_EQ(fk.terminates, t0 + 1);
    glue_ble_enc_ex(4, &GLUE_PEER_A, true, true, 16, false, true);
    CN_ASSERT(!ble_gatt_link_secure());
    CN_ASSERT_EQ(fk.n_bonds, 1);
    CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_B) == 0);
    glue_ble_disconnect(4);
    glue_ble_connect_as(5, &GLUE_PEER_B);                            /* the new owner reconnects as usual */
    glue_ble_enc_ex(5, &GLUE_PEER_B, true, true, 16, false, false);
    CN_ASSERT(ble_gatt_link_secure());
    CN_ASSERT_EQ(s_gen, 1);
}

static void ble_replace_failed_pairing_keeps_the_owner_and_three_failures_close_the_window(void)
{
    sync_replace(true, true);
    for (int i = 1; i <= 3; i++) {
        glue_ble_connect_as(6, &GLUE_PEER_B);
        glue_ble_enc_ex(6, &GLUE_PEER_B, true, true, 7, false, true);    /* key too short: refused; its record was written */
        CN_ASSERT(!ble_gatt_link_secure());
        CN_ASSERT_EQ(fk.n_bonds, 1);                                     /* the refused record is deleted again */
        CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_A) == 0);        /* the owner is intact */
        CN_ASSERT(ble_addr_cmp(&fk.last_deleted, &GLUE_PEER_B) == 0);
        CN_ASSERT(owner_is(&GLUE_PEER_A));
        CN_ASSERT_EQ(s_pair.fails, i);
        CN_ASSERT_EQ(g_auth, i);
        glue_ble_disconnect(6);
    }
    CN_ASSERT(!replace_may_start());                                     /* 3 counted failures close it ... */
    CN_ASSERT(replace_active());                                         /* ... the advertisement says blocked until the time ends */
    CN_ASSERT_EQ(adv_flags(), 0x2D);
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_CONN);             /* the accept list is back, the bond stays */
    CN_ASSERT(s_pair.bonded);
    CN_ASSERT_EQ(s_gen, 0);
    /* a later trigger (a car wake) gives a fresh counter */
    ble_gatt_open_replace_window(180000u);
    CN_ASSERT(replace_may_start());
    CN_ASSERT_EQ(adv_flags(), 0x29);
    CN_ASSERT_EQ(s_pair.fails, 0);
    /* link endings that are no pairing (ENOENT / ENOTCONN / ETIMEOUT) are not counted */
    glue_ble_connect_as(6, &GLUE_PEER_B);
    glue_ble_enc_status(6, &GLUE_PEER_B, BLE_HS_ENOENT);
    CN_ASSERT_EQ(s_pair.fails, 0);
    glue_ble_disconnect(6);
}

static void ble_replace_delete_of_the_owner_fails_keeps_the_owner(void)
{
    sync_replace(true, true);
    fk.delete_fail_set = true;
    fk.delete_fail_peer = GLUE_PEER_A;                                   /* the store cannot remove the owner's records */
    glue_ble_connect_as(3, &GLUE_PEER_B);
    glue_ble_enc_ex(3, &GLUE_PEER_B, true, true, 16, false, true);
    CN_ASSERT(!ble_gatt_link_secure());
    CN_ASSERT_EQ(fk.n_bonds, 1);                                         /* the new peer is deleted again, the owner stays */
    CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_A) == 0);
    CN_ASSERT(owner_is(&GLUE_PEER_A));
    CN_ASSERT_EQ(s_gen, 0);
    CN_ASSERT_EQ(s_replaced, 0);
    CN_ASSERT_EQ(s_pair.fails, 1);
    CN_ASSERT(fk.terminates >= 1);                                       /* the link is dropped */
    glue_ble_disconnect(3);
    fk.delete_fail_set = false;
    glue_ble_connect_as(4, &GLUE_PEER_A);                                /* the owner still works */
    glue_ble_enc_ex(4, &GLUE_PEER_A, true, true, 16, false, false);
    CN_ASSERT(ble_gatt_link_secure());
}

static void ble_replace_owner_connecting_first_closes_the_window_and_strangers_cannot_pair(void)
{
    sync_replace(true, true);
    glue_ble_connect_as(2, &GLUE_PEER_A);
    glue_ble_enc_ex(2, &GLUE_PEER_A, true, true, 16, false, false);
    CN_ASSERT(ble_gatt_link_secure());
    CN_ASSERT(!replace_active());                                        /* the owner is present: window closed */
    CN_ASSERT_EQ(s_gen, 0);
    glue_ble_disconnect(2);
    CN_ASSERT_EQ(adv_flags(), 0x21);
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_CONN);
    int t0 = fk.terminates;
    glue_ble_connect_as(3, &GLUE_PEER_B);                                /* a stranger later: no window, not the owner: dropped at once */
    CN_ASSERT_EQ(fk.terminates, t0 + 1);
    glue_ble_enc_ex(3, &GLUE_PEER_B, true, true, 16, false, true);
    CN_ASSERT(!ble_gatt_link_secure());
    CN_ASSERT_EQ(fk.n_bonds, 1);                                         /* nothing stays stored */
    CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_A) == 0);
    CN_ASSERT(owner_is(&GLUE_PEER_A) && s_gen == 0);
}

static void ble_replace_no_window_without_a_trigger_and_an_unresolved_address_is_not_dropped(void)
{
    sync_replace(false, false);                                          /* an unconfirmed timer wake / no power-on: no replace window */
    CN_ASSERT(!replace_active());
    CN_ASSERT_EQ(adv_flags(), 0x21);
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_CONN);
    ble_addr_t rpa = { 1, { 0x11, 0x22, 0x33, 0x44, 0x55, 0x66 } };      /* resolvable private: top bits 01 */
    CN_ASSERT(addr_is_unresolved_rpa(&rpa));
    int t0 = fk.terminates;
    glue_ble_connect_as(3, &rpa);
    CN_ASSERT_EQ(fk.terminates, t0);                                     /* decides nothing on an address that is not an identity yet */
    glue_ble_enc_ex(3, &GLUE_PEER_A, true, true, 16, false, false);      /* the owner after the identity resolved */
    CN_ASSERT(ble_gatt_link_secure());
    glue_ble_disconnect(3);
    /* the wake trigger length 0 = off */
    sync_replace(false, true);
    CN_ASSERT(replace_active());
    boot_ex(false, 1, true);
    s_cfg.replace_wake_ms = 0;
    sync_host();
    CN_ASSERT(!replace_active());
    ble_gatt_open_replace_window(0);
    CN_ASSERT(!replace_active());
}

static void ble_replace_wake_window_times_out_and_the_car_wake_trigger_skips_a_present_owner(void)
{
    sync_replace(false, true);                                           /* a boot that is a real wake: 180 s */
    CN_ASSERT(replace_may_start());
    CN_ASSERT_EQ(adv_flags(), 0x29);
    fake_advance_ms(179000);
    CN_ASSERT(replace_may_start());
    fake_advance_ms(2000);                                               /* the window timer fires: accept list back */
    CN_ASSERT(!replace_active());
    CN_ASSERT_EQ(adv_flags(), 0x21);
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_CONN);
    ble_gatt_open_replace_window(180000u);                               /* the car woke */
    CN_ASSERT(replace_may_start());
    CN_ASSERT_EQ(adv_flags(), 0x29);
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_NONE);
    fake_advance_ms(100000);
    ble_gatt_open_replace_window(30000u);                                /* a shorter request never shortens the running window */
    fake_advance_ms(79000);
    CN_ASSERT(replace_may_start());
    fake_advance_ms(2000);
    CN_ASSERT(!replace_active());
    /* the owner is connected and secure: a wake does not open anything */
    glue_ble_connect_as(2, &GLUE_PEER_A);
    glue_ble_enc_ex(2, &GLUE_PEER_A, true, true, 16, false, false);
    CN_ASSERT(ble_gatt_link_secure());
    ble_gatt_open_replace_window(180000u);
    CN_ASSERT(!replace_active());
    /* no bond: nothing to replace (the normal window rules apply) */
    boot(false, 0, false);
    sync_host();
    ble_gatt_open_replace_window(180000u);
    CN_ASSERT(!replace_active());
}

static void ble_replace_repeat_pairing_inside_and_outside_the_window(void)
{
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_REPEAT_PAIRING;
    e.repeat_pairing.conn_handle = 3;
    /* outside the window: ignored, nothing deleted */
    sync_replace(false, false);
    glue_ble_connect_as(3, &GLUE_PEER_A);
    int d0 = fake_count("ble_store_util_delete_peer");
    CN_ASSERT_EQ(gap_event(&e, NULL), BLE_GAP_REPEAT_PAIRING_IGNORE);
    CN_ASSERT_EQ(fake_count("ble_store_util_delete_peer"), d0);
    CN_ASSERT(owner_is(&GLUE_PEER_A) && fk.n_bonds == 1);
    /* inside the window, a NEW central with a stale record: its record goes, the pairing is retried, the owner stays */
    sync_replace(true, true);
    fk.bonds[fk.n_bonds++] = GLUE_PEER_B;
    glue_ble_connect_as(3, &GLUE_PEER_B);
    CN_ASSERT_EQ(gap_event(&e, NULL), BLE_GAP_REPEAT_PAIRING_RETRY);
    CN_ASSERT(ble_addr_cmp(&fk.last_deleted, &GLUE_PEER_B) == 0);
    CN_ASSERT_EQ(fk.n_bonds, 1);
    CN_ASSERT(owner_is(&GLUE_PEER_A) && replace_may_start() && !ble_gatt_pairing_window_open());
    glue_ble_disconnect(3);
    /* inside the window, the OWNER identity pairs again: its records go, the rest of the window is an ordinary pairing window */
    glue_ble_connect_as(3, &GLUE_PEER_A);
    uint8_t g0 = s_gen;
    CN_ASSERT_EQ(gap_event(&e, NULL), BLE_GAP_REPEAT_PAIRING_RETRY);
    CN_ASSERT_EQ(fk.n_bonds, 0);
    CN_ASSERT(!owner_known() && !s_pair.bonded && ble_gatt_pairing_window_open() && !replace_active());
    CN_ASSERT_EQ(s_gen, g0);                                             /* S4 (2026-12-09e): the delete alone does not bump */
    glue_ble_enc_ex(3, &GLUE_PEER_A, true, true, 16, false, true);       /* the retried pairing completes: first bond wins */
    CN_ASSERT(ble_gatt_link_secure());
    CN_ASSERT(owner_is(&GLUE_PEER_A) && s_pair.bonded && !ble_gatt_pairing_window_open());
    CN_ASSERT_EQ(s_gen, (uint8_t)(g0 + 1));                              /* S4: the whole pairing is exactly +1 (the app stores advertised gen + 1) */
}

/* 2026-12-09e S2: the replacement needs BOTH records in the store. The new peer's record was not written (store failure): the old bond must
 * NOT be deleted, the new central is dropped, the owner works on. (Old code: delete first, accept "0 bonds" = no bond at all.) */
static void ble_replace_requires_the_new_record_before_the_old_bond_is_deleted(void)
{
    sync_replace(true, true);
    int d0 = fake_count("ble_store_util_delete_peer");
    glue_ble_connect_as(3, &GLUE_PEER_B);
    glue_ble_enc_ex(3, &GLUE_PEER_B, true, true, 16, false, false);      /* ENC_CHANGE, but no record of B was stored */
    CN_ASSERT(!ble_gatt_link_secure());
    CN_ASSERT_EQ(fk.n_bonds, 1);
    CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_A) == 0);            /* the owner's bond was never touched */
    CN_ASSERT(owner_is(&GLUE_PEER_A) && s_pair.bonded);
    CN_ASSERT_EQ(s_gen, 0);
    CN_ASSERT_EQ(s_replaced, 0);
    CN_ASSERT_EQ(fake_count("ble_store_util_delete_peer"), d0 + 1);      /* only the failed peer's cleanup, never the owner */
    CN_ASSERT(ble_addr_cmp(&fk.last_deleted, &GLUE_PEER_A) != 0);
    CN_ASSERT_EQ(s_pair.fails, 1);
    CN_ASSERT(fk.terminates >= 1);
    glue_ble_disconnect(3);
    glue_ble_connect_as(4, &GLUE_PEER_A);                                /* the owner still works */
    glue_ble_enc_ex(4, &GLUE_PEER_A, true, true, 16, false, false);
    CN_ASSERT(ble_gatt_link_secure());
}

/* 2026-12-09e S3: a failing delete in REPEAT_PAIRING must answer IGNORE (NimBLE loops on RETRY while the record exists) and change nothing */
static void ble_replace_repeat_pairing_with_a_failing_delete_is_ignored_and_changes_nothing(void)
{
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_REPEAT_PAIRING;
    e.repeat_pairing.conn_handle = 3;
    /* a non-owner record that cannot be deleted */
    sync_replace(true, true);
    fk.bonds[fk.n_bonds++] = GLUE_PEER_B;
    fk.delete_fail_set = true;
    fk.delete_fail_peer = GLUE_PEER_B;
    glue_ble_connect_as(3, &GLUE_PEER_B);
    CN_ASSERT_EQ(gap_event(&e, NULL), BLE_GAP_REPEAT_PAIRING_IGNORE);
    CN_ASSERT(owner_is(&GLUE_PEER_A) && replace_may_start() && !ble_gatt_pairing_window_open());
    glue_ble_disconnect(3);
    fk.delete_fail_set = false;
    /* the OWNER identity, delete fails: the owner stays owner, the replace window stays a replace window, gen unchanged */
    sync_replace(true, true);
    fk.delete_fail_set = true;
    fk.delete_fail_peer = GLUE_PEER_A;
    glue_ble_connect_as(3, &GLUE_PEER_A);
    uint8_t g0 = s_gen;
    CN_ASSERT_EQ(gap_event(&e, NULL), BLE_GAP_REPEAT_PAIRING_IGNORE);
    CN_ASSERT(owner_is(&GLUE_PEER_A) && s_pair.bonded && fk.n_bonds == 1);
    CN_ASSERT(replace_may_start() && !ble_gatt_pairing_window_open());
    CN_ASSERT_EQ(s_gen, g0);
    fk.delete_fail_set = false;
}

/* 2026-12-09e S7: a failed wipe must not make the adapter forget its owner (a second stored bond would then lead to a wipe of everything) */
static void ble_failed_wipe_keeps_the_owner_known(void)
{
    sync_replace(false, false);
    CN_ASSERT(owner_is(&GLUE_PEER_A));
    fk.store_clear_rc = 5;                                               /* ble_store_clear fails and leaves the bonds */
    CN_ASSERT(!bonds_clear_all());
    CN_ASSERT_EQ(fk.n_bonds, 1);
    CN_ASSERT(owner_is(&GLUE_PEER_A));
    fk.store_clear_rc = 0;
    CN_ASSERT(bonds_clear_all());                                        /* a successful wipe clears it as before */
    CN_ASSERT(!owner_known());
}

static void ble_replace_store_status_rules(void)
{
    struct ble_store_status_event full = { BLE_STORE_EVENT_FULL }, ovf = { BLE_STORE_EVENT_OVERFLOW };
    sync_replace(true, true);
    glue_ble_connect_as(3, &GLUE_PEER_B);
    CN_ASSERT_EQ(store_status(&full, NULL), 0);                          /* inside the window, one bond stored: accepted */
    CN_ASSERT_EQ(s_refused, 0);
    CN_ASSERT_EQ(store_status(&ovf, NULL), BLE_HS_ENOMEM);               /* OVERFLOW: always refused */
    CN_ASSERT_EQ(s_refused, 1);
    fk.bonds[fk.n_bonds++] = GLUE_PEER_B;                                /* two bonds stored: refused */
    CN_ASSERT_EQ(store_status(&full, NULL), BLE_HS_ENOMEM);
    CN_ASSERT_EQ(s_refused, 2);
    glue_ble_disconnect(3);
    fk.n_bonds = 1;
    sync_replace(false, false);                                          /* no window at all: refused as before */
    glue_ble_connect_as(3, &GLUE_PEER_B);
    CN_ASSERT_EQ(store_status(&full, NULL), BLE_HS_ENOMEM);
    CN_ASSERT_EQ(s_refused, 1);
}

static void ble_replace_extra_bond_at_runtime_keeps_the_owner_and_two_bonds_at_boot_wipe_all(void)
{
    sync_replace(false, false);
    fk.bonds[fk.n_bonds++] = GLUE_PEER_B;                                /* a leftover record next to the owner's */
    glue_ble_connect_as(3, &GLUE_PEER_A);
    glue_ble_disconnect(3);                                              /* advertise(): owner known and stored: only B goes */
    CN_ASSERT_EQ(fk.n_bonds, 1);
    CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_A) == 0);
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 0);
    CN_ASSERT(owner_is(&GLUE_PEER_A));
    CN_ASSERT_EQ(fk.last_adv_filter, BLE_HCI_ADV_FILT_CONN);
    /* owner unknown: wipe all, as before */
    fk.bonds[fk.n_bonds++] = GLUE_PEER_B;
    owner_clear();
    glue_ble_connect_as(3, &GLUE_PEER_A);
    glue_ble_disconnect(3);
    CN_ASSERT_EQ(fake_count("ble_store_clear"), 1);
    CN_ASSERT_EQ(fk.n_bonds, 0);
    /* power loss between "new bond stored" and "old bond deleted": two bonds at boot, owner unknown: wipe all, no replace window, no owner */
    boot_ex(true, 2, true);
    sync_host();
    CN_ASSERT_EQ(fk.n_bonds, 0);
    CN_ASSERT(!owner_known() && !replace_active());
    CN_ASSERT(ble_gatt_pairing_window_open());                           /* power-on without a bond: the normal window, the user pairs again */
}

static void ble_replace_release_wipes_and_opens_the_normal_window(void)
{
    sync_replace(true, true);
    CN_ASSERT(replace_active());
    ble_gatt_release_bond();
    fake_advance_ms(400);
    CN_ASSERT_EQ(s_release, 2);
    CN_ASSERT_EQ(fk.n_bonds, 0);
    CN_ASSERT(!owner_known() && !replace_active() && !s_pair.bonded);
    CN_ASSERT(ble_gatt_pairing_window_open());
    CN_ASSERT_EQ(adv_flags(), 0x22);
    CN_ASSERT_EQ(s_gen, 1);
    ble_gatt_state_t gs;
    ble_gatt_get_state(&gs);
    CN_ASSERT(!gs.replace_open && gs.window_open && gs.window_left_s >= 599);
}


/* ------------------------------------------------------------------ 2026-12-09f (review 09e S2', S7', gen of an empty wipe) */

/* S2': a delete that fails AFTER the owner's bond record went (NimBLE returns at the first error): the replacement continues, no "bonded without a bond" state */
static void ble_replace_partly_failed_delete_of_the_old_bond_still_completes(void)
{
    for (int calls = 1; calls <= 2; calls++) {                           /* 1: the retry of the leftovers works, 2: it fails too */
        sync_replace(true, true);
        fk.delete_partial_on = true;
        fk.delete_partial_peer = GLUE_PEER_A;
        fk.delete_partial_calls = calls;
        glue_ble_connect_as(3, &GLUE_PEER_B);
        glue_ble_enc_ex(3, &GLUE_PEER_B, true, true, 16, false, true);
        CN_ASSERT(ble_gatt_link_secure());                               /* the new central is the owner ... */
        CN_ASSERT(owner_is(&GLUE_PEER_B) && s_pair.bonded);
        CN_ASSERT_EQ(fk.n_bonds, 1);
        CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_B) == 0);        /* ... not "no bond and no window until a reboot" */
        CN_ASSERT_EQ(s_replaced, 1);
        CN_ASSERT_EQ(s_gen, 1);
        CN_ASSERT(!replace_active());
        glue_ble_disconnect(3);
        CN_ASSERT_EQ(adv_flags(), 0x21);
    }
}

/* S2' in REPEAT_PAIRING: the owner identity's delete fails half way: the bond is gone, so the state follows (pairing window for the rest of the
 * replace window); RETRY only when the leftovers could be removed too (NimBLE loops on RETRY while its peer record exists), else IGNORE */
static void ble_replace_repeat_pairing_with_a_partly_failed_delete_follows_the_store(void)
{
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_REPEAT_PAIRING;
    e.repeat_pairing.conn_handle = 3;
    for (int calls = 1; calls <= 2; calls++) {
        sync_replace(true, true);
        fk.delete_partial_on = true;
        fk.delete_partial_peer = GLUE_PEER_A;
        fk.delete_partial_calls = calls;
        glue_ble_connect_as(3, &GLUE_PEER_A);
        int rc = gap_event(&e, NULL);
        CN_ASSERT_EQ(rc, calls == 1 ? BLE_GAP_REPEAT_PAIRING_RETRY : BLE_GAP_REPEAT_PAIRING_IGNORE);
        CN_ASSERT_EQ(fk.n_bonds, 0);
        CN_ASSERT(!owner_known() && !s_pair.bonded);                     /* not a stale owner with no bond */
        CN_ASSERT(ble_gatt_pairing_window_open() && !replace_active());  /* the first bond wins again */
        glue_ble_disconnect(3);
    }
}

/* 2026-12-09g (review 09f S-a): both deletes of the owner's repeat pairing failed: the bond record is gone but the peer-key record stayed, so NimBLE
 * raises REPEAT_PAIRING again for that identity. The pairing window is open then (owner forgotten), and the owner's own phone must be able to pair again
 * without a reboot: the event is accepted for a peer that is not a bond (09f answered IGNORE: not in a replace window any more). A listed bond is never
 * touched by this path (a bonded peer outside a replace window is still ignored). */
static void ble_repeat_pairing_after_two_failed_deletes_lets_the_owner_pair_again(void)
{
    struct ble_gap_event e;
    memset(&e, 0, sizeof e);
    e.type = BLE_GAP_EVENT_REPEAT_PAIRING;
    e.repeat_pairing.conn_handle = 3;
    sync_replace(true, true);
    fk.delete_partial_on = true;
    fk.delete_partial_peer = GLUE_PEER_A;
    fk.delete_partial_calls = 2;                                         /* both deletes fail after the bond record went */
    glue_ble_connect_as(3, &GLUE_PEER_A);
    CN_ASSERT_EQ(gap_event(&e, NULL), BLE_GAP_REPEAT_PAIRING_IGNORE);
    CN_ASSERT(fk.n_bonds == 0 && !owner_known() && ble_gatt_pairing_window_open() && !replace_active());
    glue_ble_disconnect(3);
    fk.delete_partial_calls = 0;                                         /* the store works again (an absent record deletes with 0, as in NimBLE); the leftover peer record is still there */
    glue_ble_connect_as(3, &GLUE_PEER_A);
    CN_ASSERT_EQ(gap_event(&e, NULL), BLE_GAP_REPEAT_PAIRING_RETRY);     /* 09f: IGNORE, the owner's phone was locked out */
    CN_ASSERT_EQ(fk.n_bonds, 0);
    glue_ble_enc_ex(3, &GLUE_PEER_A, true, true, 16, false, true);       /* the retried pairing completes: first bond wins */
    CN_ASSERT(ble_gatt_link_secure() && owner_is(&GLUE_PEER_A) && s_pair.bonded);
    glue_ble_disconnect(3);
    /* a peer that IS a bond, outside any replace window: still ignored, nothing deleted (the pairing window is closed now) */
    int d0 = fake_count("ble_store_util_delete_peer");
    glue_ble_connect_as(3, &GLUE_PEER_A);
    CN_ASSERT_EQ(gap_event(&e, NULL), BLE_GAP_REPEAT_PAIRING_IGNORE);
    CN_ASSERT_EQ(fake_count("ble_store_util_delete_peer"), d0);
    CN_ASSERT(fk.n_bonds == 1 && owner_is(&GLUE_PEER_A));
}

/* S7': a PARTIAL wipe that removed the owner but left another record forgets the owner (a stale owner would get the rest dropped until a reboot) */
static void ble_partial_wipe_forgets_an_owner_that_is_no_longer_stored(void)
{
    sync_replace(false, false);                                          /* owner A */
    fk.bonds[fk.n_bonds++] = GLUE_PEER_B;                                /* a second record */
    fk.store_clear_rc = 5;
    fk.store_clear_partial = true;                                       /* the wipe removes the first record (A) and fails */
    int g0 = s_gen;
    CN_ASSERT(!bonds_clear_all());
    CN_ASSERT_EQ(fk.n_bonds, 1);
    CN_ASSERT(ble_addr_cmp(&fk.bonds[0], &GLUE_PEER_B) == 0);
    CN_ASSERT(!owner_known());                                           /* 09e kept A */
    CN_ASSERT_EQ(s_gen, g0);                                             /* a failed wipe never bumps */
    /* an owner that is still stored stays known */
    sync_replace(false, false);
    fk.bonds[fk.n_bonds++] = GLUE_PEER_B;
    fk.bonds[0] = GLUE_PEER_B;
    fk.bonds[1] = GLUE_PEER_A;                                           /* the partial wipe takes B (index 0), A stays */
    fk.store_clear_rc = 5;
    fk.store_clear_partial = true;
    CN_ASSERT(!bonds_clear_all());
    CN_ASSERT_EQ(fk.n_bonds, 1);
    CN_ASSERT(owner_is(&GLUE_PEER_A));
}

/* the generation moves only when a wipe really removes something: an anonymous web release of an EMPTY store is +0 and writes no NVS */
static void ble_wipe_of_an_empty_store_neither_bumps_the_generation_nor_writes_nvs(void)
{
    boot(true, 0, false);
    sync_with_nvs();
    fake_nvs_wipe();
    uint8_t g0 = s_gen;
    int w0 = fake_count("nvs_set_u8 cn_ble bgen");
    for (int i = 0; i < 3; i++) {
        ble_gatt_release_bond();                                         /* POST /api/bond/release, no bond */
        fake_advance_ms(400);
        CN_ASSERT_EQ(s_release, 2);
    }
    CN_ASSERT_EQ(s_gen, g0);
    CN_ASSERT_EQ(fake_count("nvs_set_u8 cn_ble bgen"), w0);
    CN_ASSERT(ble_gatt_pairing_window_open());                           /* the release itself still works as before */
    /* a real wipe is exactly +1 and one write */
    boot(false, 1, false);
    sync_with_nvs();
    g0 = s_gen;
    w0 = fake_count("nvs_set_u8 cn_ble bgen");
    ble_gatt_release_bond();
    fake_advance_ms(400);
    CN_ASSERT_EQ(s_gen, (uint8_t)(g0 + 1));
    CN_ASSERT_EQ(fake_count("nvs_set_u8 cn_ble bgen"), w0 + 1);
    ble_gatt_release_bond();                                             /* and the next one, the store being empty now, is +0 */
    fake_advance_ms(400);
    CN_ASSERT_EQ(s_gen, (uint8_t)(g0 + 1));
    CN_ASSERT_EQ(fake_count("nvs_set_u8 cn_ble bgen"), w0 + 1);
    /* an orphan peer record without a bond IS something removed */
    boot(true, 0, false);
    sync_with_nvs();
    fk.orphan_peers = 1;
    g0 = s_gen;
    CN_ASSERT(bonds_clear_all());
    CN_ASSERT_EQ(s_gen, (uint8_t)(g0 + 1));
    CN_ASSERT_EQ(fk.orphan_peers, 0);
}
const cn_test_case_t glue_suite_ble[] = {
    { "ble_replace_power_on_opens_the_window_and_a_new_central_takes_over", ble_replace_power_on_opens_the_window_and_a_new_central_takes_over },
    { "ble_replace_failed_pairing_keeps_the_owner_and_three_failures_close_the_window", ble_replace_failed_pairing_keeps_the_owner_and_three_failures_close_the_window },
    { "ble_replace_delete_of_the_owner_fails_keeps_the_owner", ble_replace_delete_of_the_owner_fails_keeps_the_owner },
    { "ble_replace_owner_connecting_first_closes_the_window_and_strangers_cannot_pair", ble_replace_owner_connecting_first_closes_the_window_and_strangers_cannot_pair },
    { "ble_replace_no_window_without_a_trigger_and_an_unresolved_address_is_not_dropped", ble_replace_no_window_without_a_trigger_and_an_unresolved_address_is_not_dropped },
    { "ble_replace_wake_window_times_out_and_the_car_wake_trigger_skips_a_present_owner", ble_replace_wake_window_times_out_and_the_car_wake_trigger_skips_a_present_owner },
    { "ble_replace_repeat_pairing_inside_and_outside_the_window", ble_replace_repeat_pairing_inside_and_outside_the_window },
    { "ble_replace_requires_the_new_record_before_the_old_bond_is_deleted", ble_replace_requires_the_new_record_before_the_old_bond_is_deleted },
    { "ble_replace_repeat_pairing_with_a_failing_delete_is_ignored_and_changes_nothing", ble_replace_repeat_pairing_with_a_failing_delete_is_ignored_and_changes_nothing },
    { "ble_failed_wipe_keeps_the_owner_known", ble_failed_wipe_keeps_the_owner_known },
    { "ble_replace_store_status_rules", ble_replace_store_status_rules },
    { "ble_replace_extra_bond_at_runtime_keeps_the_owner_and_two_bonds_at_boot_wipe_all", ble_replace_extra_bond_at_runtime_keeps_the_owner_and_two_bonds_at_boot_wipe_all },
    { "ble_replace_release_wipes_and_opens_the_normal_window", ble_replace_release_wipes_and_opens_the_normal_window },
    { "ble_replace_partly_failed_delete_of_the_old_bond_still_completes", ble_replace_partly_failed_delete_of_the_old_bond_still_completes },
    { "ble_replace_repeat_pairing_with_a_partly_failed_delete_follows_the_store", ble_replace_repeat_pairing_with_a_partly_failed_delete_follows_the_store },
    { "ble_repeat_pairing_after_two_failed_deletes_lets_the_owner_pair_again", ble_repeat_pairing_after_two_failed_deletes_lets_the_owner_pair_again },
    { "ble_partial_wipe_forgets_an_owner_that_is_no_longer_stored", ble_partial_wipe_forgets_an_owner_that_is_no_longer_stored },
    { "ble_wipe_of_an_empty_store_neither_bumps_the_generation_nor_writes_nvs", ble_wipe_of_an_empty_store_neither_bumps_the_generation_nor_writes_nvs },

    { "ble_every_registered_attribute_is_closed_before_the_bond", ble_every_registered_attribute_is_closed_before_the_bond },
    { "ble_first_bond_in_the_window_wins_and_closes_it", ble_first_bond_in_the_window_wins_and_closes_it },
    { "ble_only_the_stored_identity_becomes_secure", ble_only_the_stored_identity_becomes_secure },
    { "ble_weak_links_are_refused_in_the_window", ble_weak_links_are_refused_in_the_window },
    { "ble_subscriptions_before_the_bond_are_ignored", ble_subscriptions_before_the_bond_are_ignored },
    { "ble_repair_gesture_wipes_everything_and_opens_the_window", ble_repair_gesture_wipes_everything_and_opens_the_window },
    { "ble_failed_wipe_fails_closed", ble_failed_wipe_fails_closed },
    { "ble_no_bond_no_window_no_advertising", ble_no_bond_no_window_no_advertising },
    { "ble_guard_drops_unauthenticated_centrals", ble_guard_drops_unauthenticated_centrals },
    { "ble_wake_reopens_the_window_only_without_a_bond", ble_wake_reopens_the_window_only_without_a_bond },
    { "ble_link_endings_without_a_pairing_do_not_burn_the_attempts", ble_link_endings_without_a_pairing_do_not_burn_the_attempts },
    { "ble_bond_release_by_the_bonded_device", ble_bond_release_by_the_bonded_device },
    { "ble_bond_release_needs_the_secure_link", ble_bond_release_needs_the_secure_link },
    { "ble_slow_interval_waits_and_is_confirmed_by_the_controller", ble_slow_interval_waits_and_is_confirmed_by_the_controller },
    { "ble_connection_update_is_retried_after_a_failure", ble_connection_update_is_retried_after_a_failure },
    { "ble_service_changed_is_sent_once_per_layout_version", ble_service_changed_is_sent_once_per_layout_version },
    { "ble_link_state_is_posted_under_the_link_lock", ble_link_state_is_posted_under_the_link_lock },
    { "ble_vehicle_data_budget_and_size", ble_vehicle_data_budget_and_size },
    { "ble_orphan_peer_record_is_cleared_at_sync", ble_orphan_peer_record_is_cleared_at_sync },
    { "ble_clean_or_bonded_store_is_not_wiped_at_sync", ble_clean_or_bonded_store_is_not_wiped_at_sync },
    { "ble_unreadable_store_is_never_wiped", ble_unreadable_store_is_never_wiped },
    { "ble_failed_orphan_wipe_leaves_the_window_alone", ble_failed_orphan_wipe_leaves_the_window_alone },
    { "ble_release_resets_the_failure_counter_and_reports_after_the_wipe", ble_release_resets_the_failure_counter_and_reports_after_the_wipe },
    { "ble_release_of_a_bond_and_a_failed_wipe_are_reported_honestly", ble_release_of_a_bond_and_a_failed_wipe_are_reported_honestly },
    { "ble_advertisement_appends_flags_and_generation", ble_advertisement_appends_flags_and_generation },
    { "ble_bond_generation_counts_bonds_and_wipes_and_survives_a_reboot", ble_bond_generation_counts_bonds_and_wipes_and_survives_a_reboot },
    { "ble_refused_pairings_are_counted_and_still_refused", ble_refused_pairings_are_counted_and_still_refused },
    { "ble_state_snapshot_shows_window_and_link", ble_state_snapshot_shows_window_and_link },
    { "ble_link_diagnostics_count_short_links_and_keep_the_last_reason", ble_link_diagnostics_count_short_links_and_keep_the_last_reason },
    { "ble_control_refusals_are_counted_and_the_last_0x84_is_recorded", ble_control_refusals_are_counted_and_the_last_0x84_is_recorded },
};
const size_t glue_suite_ble_n = sizeof glue_suite_ble / sizeof glue_suite_ble[0];
