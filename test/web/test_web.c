/* SPDX-License-Identifier: Apache-2.0
 * Host tests of the web UI core (components/cn_web) and of the upload path through the real cn_ota core with a fake flash:
 * window rules, token / lockout, request authorisation, limits, log switches and scrubbing, the values JSON from a fake signal
 * store (the Android app's list, no-data states), signed / unsigned / foreign images. Links cn_web + cn_ota + cn_codec only:
 * no safety core, no CAN code (scripts/test_web.sh checks it with nm). `test_web --dump DIR` writes sample JSON for validation. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cn_test.h"
#include "cn_web.h"

#ifndef CN_OTA_VEC_DIR
#define CN_OTA_VEC_DIR "test/ota/vectors"
#endif

/* ================================================================ helpers */

static cn_ota_env_t env_quiet(void)
{
    cn_ota_env_t e;
    memset(&e, 0, sizeof e);
    e.link_connected = true;
    e.link_secure = true;
    e.core_asleep = true;
    e.bus_quiet_ms = 120000;
    e.v12_valid = true;
    e.v12_mv = 12400;
    e.car_seen = true;
    e.lock_gate = true;                                /* 10r: 12.4 V is below the lock gate's block level: the gate is closed (the real glue sets it from the core) */
    return e;
}

/* 10r (F3): the car in the silent-bus rest state with the DC/DC on: the core says "listen only, asleep" (nothing polls), the lock gate is OPEN (14.5 V held) */
static cn_ota_env_t env_dcdc_on(void)
{
    cn_ota_env_t e = env_quiet();
    e.v12_mv = 14500;
    e.lock_gate = false;
    return e;
}

static void rnd_fill(uint8_t r[CN_WEB_RND_BYTES], uint8_t base)
{
    for (size_t i = 0; i < CN_WEB_RND_BYTES; i++) {
        r[i] = (uint8_t)(base + 7u * i);
    }
}

static cn_webwin_t W;
static uint32_t T;

static void open_ok(void)
{
    uint8_t r[CN_WEB_RND_BYTES];
    cn_ota_env_t e = env_quiet();
    rnd_fill(r, 1);
    cn_webwin_init(&W);
    T = 1000;
    CN_ASSERT_EQ(cn_webwin_open(&W, T, true, &e, 200000u, r), 0);
}

/* ================================================================ window manager */

static void t_open_rules(void)
{
    uint8_t r[CN_WEB_RND_BYTES];
    cn_ota_env_t e = env_quiet();
    rnd_fill(r, 9);
    cn_webwin_init(&W);
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, false, &e, 200000u, r), CN_OTA_ERR_WINDOW_CLOSED);      /* no gate */
    e.link_secure = false;
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, 200000u, r), CN_OTA_ERR_LINK_NOT_SECURE);      /* not the bonded link */
    /* 2026-12-04: V12 >= 13 V, the car awake, foreign traffic, a bus that is not quiet, an awake core do NOT refuse opening;
     * only the adapter's own transmitting (gate / polling) and a V12 below 12.0 V do */
    static const uint16_t ok_mv[] = { 13100, 14700, 15000, 12060, 12000 };
    for (size_t i = 0; i < sizeof ok_mv / sizeof ok_mv[0]; i++) {
        e = env_quiet();
        e.v12_mv = ok_mv[i];
        e.car_awake = true; e.bus_rate_1s = 400; e.bus_quiet_ms = 0; e.core_asleep = false;
        cn_webwin_init(&W);
        CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, 200000u, r), 0);
        CN_ASSERT_EQ(W.st, CN_WEB_ON);
    }
    e = env_quiet();
    e.bus_quiet_ms = 29000;
    cn_webwin_init(&W);
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, 200000u, r), 0);
    cn_webwin_init(&W);
    e = env_quiet();
    e.polling = true;
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, 200000u, r), CN_OTA_ERR_BUS_ACTIVE);
    e = env_quiet();
    e.gate_open = true;
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, 200000u, r), CN_OTA_ERR_BUS_ACTIVE);
    e = env_quiet();
    e.v12_mv = 14700;
    e.polling = true;
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, 200000u, r), CN_OTA_ERR_BUS_ACTIVE);
    e = env_quiet();
    e.v12_mv = 11999;
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, 200000u, r), CN_OTA_ERR_V12_LOW);             /* below the 12.0 V floor */
    e = env_quiet();
    e.v12_valid = false;
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, 200000u, r), CN_OTA_ERR_V12_LOW);             /* unusable after a car was seen */
    e = env_quiet();
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, CN_WEB_MIN_HEAP - 1u, r), CN_WEB_ERR_NO_MEM);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);                                                              /* every refusal left it OFF */
    CN_ASSERT_EQ(W.token[0], 0);
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, CN_WEB_MIN_HEAP, r), 0);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT_EQ(strlen(W.token), CN_WEB_TOKEN_HEX);
    CN_ASSERT_EQ(strlen(W.pw), CN_WEB_PW_LEN);
    CN_ASSERT_EQ(cn_webwin_left_s(&W, 1000), 600);
    /* bench: no car battery, no car seen: V12 < 6 V is allowed (as in cn_ota) */
    cn_webwin_init(&W);
    e = env_quiet();
    e.car_seen = false;
    e.v12_valid = false;
    CN_ASSERT_EQ(cn_webwin_open(&W, 1000, true, &e, 200000u, r), 0);
}

static void t_credentials(void)
{
    open_ok();
    for (size_t i = 0; i < CN_WEB_PW_LEN; i++) {
        CN_ASSERT(strchr("ABCDEFGHJKLMNPQRSTUVWXYZ23456789", W.pw[i]) != NULL);
    }
    for (size_t i = 0; i < CN_WEB_TOKEN_HEX; i++) {
        CN_ASSERT((W.token[i] >= '0' && W.token[i] <= '9') || (W.token[i] >= 'a' && W.token[i] <= 'f'));
    }
    uint8_t n[CN_WEB_N_WIFI_LEN];
    cn_web_wifi_notify(&W, T + 1000u, n);
    CN_ASSERT_EQ(n[0], CN_WEB_N_WIFI);
    CN_ASSERT_EQ(n[1] | (n[2] << 8), 599);
    char hex[33];
    for (size_t i = 0; i < 16; i++) {
        (void)snprintf(&hex[2 * i], 3, "%02x", n[3 + i]);
    }
    CN_ASSERT(strcmp(hex, W.token) == 0);
    CN_ASSERT(memcmp(&n[19], W.pw, 10) == 0);
    uint8_t rs[CN_OTA_RESP_LEN];
    cn_web_wifi_resp(CN_OTA_ERR_LINK_NOT_SECURE, 0, rs);
    CN_ASSERT_EQ(rs[0], CN_OTA_N_RESP);
    CN_ASSERT_EQ(rs[1], CN_WEB_OP_WIFI_ON);
    CN_ASSERT_EQ(rs[2] | (rs[3] << 8), CN_OTA_ERR_LINK_NOT_SECURE);
    /* asking again while ON keeps the same credentials */
    char tok[33];
    strcpy(tok, W.token);
    uint8_t r2[CN_WEB_RND_BYTES];
    cn_ota_env_t e = env_quiet();
    rnd_fill(r2, 99);
    CN_ASSERT_EQ(cn_webwin_open(&W, T + 5, true, &e, 200000u, r2), 0);
    CN_ASSERT(strcmp(tok, W.token) == 0);
    /* two windows never share a token */
    cn_webwin_close(&W, T, CN_WEB_CLOSE_USER);
    cn_webwin_tick(&W, T + CN_WEB_GRACE_MS, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT_EQ(cn_webwin_open(&W, T + 6000u, true, &e, 200000u, r2), 0);
    CN_ASSERT(strcmp(tok, W.token) != 0);
}

static void t_close_rules(void)
{
    cn_ota_env_t e = env_quiet();
    open_ok();
    cn_webwin_tick(&W, T + 1000u, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    cn_webwin_tick(&W, T + CN_WEB_WINDOW_MS - 1u, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    cn_webwin_tick(&W, T + CN_WEB_WINDOW_MS, true, &e);                  /* 10 min, never longer */
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_EXPIRED);
    CN_ASSERT(cn_webwin_ap_wanted(&W));                                  /* grace: the page can still say why */
    cn_webwin_tick(&W, T + CN_WEB_WINDOW_MS + CN_WEB_GRACE_MS - 1u, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    cn_webwin_tick(&W, T + CN_WEB_WINDOW_MS + CN_WEB_GRACE_MS, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT(!cn_webwin_ap_wanted(&W));
    CN_ASSERT_EQ(W.token[0], 0);                                         /* credentials wiped when the AP goes down */

    /* 2026-12-04: foreign traffic, the car awake, V12 >= 13 V do not close the window; the adapter transmitting does */
    open_ok();
    e.bus_rate_1s = 2;                                                   /* foreign frames */
    cn_webwin_tick(&W, T + 100u, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    open_ok();
    e = env_quiet();
    e.car_awake = true; e.core_asleep = false; e.bus_quiet_ms = 0; e.bus_rate_1s = 400;   /* car awake and busy */
    cn_webwin_tick(&W, T + 100u, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    open_ok();
    e = env_quiet();
    e.v12_mv = 13000;                                                    /* V12 >= 13 V */
    cn_webwin_tick(&W, T + 100u, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    e.v12_mv = 14700;
    cn_webwin_tick(&W, T + 200u, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    open_ok();
    e = env_quiet();
    e.polling = true;                                                    /* the adapter itself transmits */
    cn_webwin_tick(&W, T + 100u, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_BUS);
    open_ok();
    e = env_quiet();
    e.gate_open = true;
    cn_webwin_tick(&W, T + 100u, true, &e);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_BUS);
    open_ok();
    e = env_quiet();
    e.v12_mv = 11900;                                                    /* hard stop below 12.0 V */
    cn_webwin_tick(&W, T + 100u, true, &e);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_V12_LOW);
    open_ok();
    e = env_quiet();
    e.v12_mv = 12100;                                                    /* 12.0 V and above: a running window continues */
    cn_webwin_tick(&W, T + 100u, true, &e);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    open_ok();
    e = env_quiet();
    cn_webwin_tick(&W, T + 100u, false, &e);                             /* the OTA window / gesture window closed */
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_GATE);
    open_ok();
    cn_webwin_close(&W, T + 50u, CN_WEB_CLOSE_USER);
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    cn_webwin_close(&W, T + 60u, CN_WEB_CLOSE_BUS);                      /* the first reason stays */
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_USER);
    cn_ota_env_t e2 = env_quiet();
    uint8_t r[CN_WEB_RND_BYTES];
    rnd_fill(r, 4);
    CN_ASSERT_EQ(cn_webwin_open(&W, T + 70u, true, &e2, 200000u, r), CN_OTA_ERR_BUSY);   /* not while closing */
}

static void t_token_lockout(void)
{
    open_ok();
    char good[33];
    strcpy(good, W.token);
    CN_ASSERT(cn_webwin_token_check(&W, good, T));
    char bad[33];
    strcpy(bad, good);
    bad[31] = bad[31] == '0' ? '1' : '0';
    CN_ASSERT(!cn_webwin_token_check(&W, bad, T));
    CN_ASSERT(!cn_webwin_token_check(&W, "", T));
    CN_ASSERT_EQ(W.bad_tries, 2);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT(cn_webwin_token_check(&W, good, T));                      /* a good token still works before the 3rd failure */
    CN_ASSERT(!cn_webwin_token_check(&W, NULL, T));                     /* 3rd wrong try */
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);                                     /* AP down at once, no grace */
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_LOCKOUT);
    CN_ASSERT(!cn_webwin_token_check(&W, good, T));                     /* the old token is dead */
    /* prefix / extension / case variants never match */
    open_ok();
    strcpy(good, W.token);
    char longer[40];
    (void)snprintf(longer, sizeof longer, "%sa", good);
    CN_ASSERT(!cn_webwin_token_check(&W, longer, T));
    CN_ASSERT(!cn_webwin_token_check(&W, "0123", T));
}

/* ================================================================ request authorisation */

static cn_web_req_t rq(const char *m, const char *path)
{
    cn_web_req_t r;
    memset(&r, 0, sizeof r);
    r.method = m;
    r.path = path;
    r.host = CN_WEB_HOST_IP;
    return r;
}

static void t_authorize(void)
{
    open_ok();
    cn_web_req_t r = rq("GET", "/api/status");
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, false, T), 0);
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 401);              /* token missing */
    r.token = W.token;
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 0);
    r.host = "evil.example";                                            /* DNS rebinding */
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 403);
    r.host = NULL;
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 403);
    r.host = "192.168.4.1:80";
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 0);
    r.host = "192.168.4.1:8080";
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 403);
    r.host = CN_WEB_HOST_IP;
    r.origin = "http://evil.example";                                   /* cross-site */
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 403);
    r.origin = "null";
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 403);
    r.origin = "http://192.168.4.1";
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 0);
    r = rq("POST", "/api/close");
    r.token = W.token;
    r.referer = "http://evil.example/x";
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 403);
    r.referer = "http://192.168.4.1/index.html";
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 0);
    r = rq("DELETE", "/");
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, false, T), 405);
    /* wrong tokens count; the third closes the window (423 afterwards) */
    r = rq("GET", "/api/status");
    r.token = "nope";
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 403);
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 403);
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 423);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, false, T), 423);             /* AP is down: nothing is served */
    /* mutating calls are refused while closing */
    open_ok();
    cn_webwin_close(&W, T, CN_WEB_CLOSE_USER);
    r = rq("POST", "/api/log/clear");
    r.token = W.token;
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 423);
    r = rq("GET", "/api/status");
    r.token = W.token;
    CN_ASSERT_EQ(cn_web_authorize(&W, &r, true, T), 0);                /* reading the reason is still possible */
}

/* ================================================================ log: switches, scrubbing, ring */

static cn_weblog_t L;

static void t_log_quiet_default(void)
{
    cn_weblog_init(&L);
    CN_ASSERT_EQ(L.level, CN_WL_OFF);
    CN_ASSERT(!cn_weblog_add(&L, 1, CN_WL_ERROR, CN_WL_CAT_CORE, "boom"));       /* quiet after boot: even errors are not kept */
    CN_ASSERT(!cn_weblog_add_esp(&L, 2, "E (1) carnav: boom"));
    char b[256];
    uint32_t nx = 0;
    CN_ASSERT_EQ(cn_weblog_read(&L, 0, b, sizeof b, &nx), 0);
    /* a fresh cn_web_t (= a boot) is quiet again whatever the last one did */
    cn_web_t w;
    cn_web_init(&w);
    cn_weblog_set_level(&w.log, CN_WL_DEBUG);
    cn_web_init(&w);
    CN_ASSERT_EQ(w.log.level, CN_WL_OFF);
}

static void t_log_levels_cats(void)
{
    char b[1024];
    uint32_t nx = 0;
    cn_weblog_init(&L);
    cn_weblog_set_level(&L, CN_WL_WARN);
    CN_ASSERT(cn_weblog_add(&L, 10, CN_WL_ERROR, CN_WL_CAT_OTA, "e1"));
    CN_ASSERT(cn_weblog_add(&L, 11, CN_WL_WARN, CN_WL_CAT_BLE, "w1"));
    CN_ASSERT(!cn_weblog_add(&L, 12, CN_WL_INFO, CN_WL_CAT_BLE, "i1"));
    CN_ASSERT(!cn_weblog_add(&L, 13, CN_WL_DEBUG, CN_WL_CAT_BLE, "d1"));
    cn_weblog_set_cat(&L, CN_WL_CAT_BLE, false);
    CN_ASSERT(!cn_weblog_add(&L, 14, CN_WL_ERROR, CN_WL_CAT_BLE, "e2"));            /* category off */
    CN_ASSERT(cn_weblog_add(&L, 15, CN_WL_ERROR, CN_WL_CAT_CAN, "e3"));
    size_t n = cn_weblog_read(&L, 0, b, sizeof b, &nx);
    CN_ASSERT(n > 0);
    CN_ASSERT(strstr(b, "e1") != NULL && strstr(b, "e3") != NULL);
    CN_ASSERT(strstr(b, "w1") == NULL);                                             /* hidden by the category switch at display time */
    CN_ASSERT(strstr(b, "ota") != NULL && strstr(b, " E ota e1") != NULL);
    cn_weblog_set_cat(&L, CN_WL_CAT_BLE, true);
    n = cn_weblog_read(&L, 0, b, sizeof b, &nx);
    CN_ASSERT(strstr(b, "w1") != NULL);                                             /* kept lines come back when the switch is on */
    cn_weblog_set_level(&L, CN_WL_OFF);
    CN_ASSERT_EQ(cn_weblog_read(&L, 0, b, sizeof b, &nx), 0);                        /* OFF displays nothing */
    cn_weblog_set_level(&L, CN_WL_ERROR);
    n = cn_weblog_read(&L, 0, b, sizeof b, &nx);
    CN_ASSERT(strstr(b, "e1") != NULL && strstr(b, "w1") == NULL);
    CN_ASSERT_EQ(cn_weblog_level_from_name("debug"), CN_WL_DEBUG);
    CN_ASSERT_EQ(cn_weblog_level_from_name("trace"), -1);
    CN_ASSERT_EQ(cn_weblog_cat_from_name("hal"), CN_WL_CAT_HAL);
    CN_ASSERT_EQ(cn_weblog_cat_from_tag("cn_ota"), CN_WL_CAT_OTA);
    CN_ASSERT_EQ(cn_weblog_cat_from_tag("cn_ble"), CN_WL_CAT_BLE);
    CN_ASSERT_EQ(cn_weblog_cat_from_tag("carnav"), CN_WL_CAT_CORE);
    CN_ASSERT_EQ(cn_weblog_cat_from_tag("cn_hal"), CN_WL_CAT_HAL);
    CN_ASSERT_EQ(cn_weblog_cat_from_tag("wifi"), CN_WL_CAT_WEB);
    CN_ASSERT_EQ(cn_weblog_cat_from_tag("zzz"), CN_WL_CAT_OTHER);
}

static void t_log_ring_tail_clear(void)
{
    char b[8192];
    uint32_t nx = 0;
    cn_weblog_init(&L);
    cn_weblog_set_level(&L, CN_WL_INFO);
    for (unsigned i = 0; i < 100; i++) {                                            /* more than the 64 slots */
        char t[32];
        (void)snprintf(t, sizeof t, "line %u", i);
        CN_ASSERT(cn_weblog_add(&L, i, CN_WL_INFO, CN_WL_CAT_CORE, t));
    }
    size_t n = cn_weblog_read(&L, 0, b, sizeof b, &nx);
    CN_ASSERT(n > 0);
    CN_ASSERT(strstr(b, "line 99") != NULL);
    CN_ASSERT(strstr(b, "line 35\n") == NULL);                                       /* overwritten */
    CN_ASSERT(strstr(b, "line 36\n") != NULL);
    CN_ASSERT_EQ(nx, 101);
    /* tail: only what is new since `next` */
    CN_ASSERT(cn_weblog_add(&L, 200, CN_WL_INFO, CN_WL_CAT_CORE, "fresh"));
    n = cn_weblog_read(&L, nx, b, sizeof b, &nx);
    CN_ASSERT(strstr(b, "fresh") != NULL && strstr(b, "line 99") == NULL);
    CN_ASSERT_EQ(nx, 102);
    CN_ASSERT_EQ(cn_weblog_read(&L, nx, b, sizeof b, &nx), 0);
    /* a small buffer returns the lines that fit and a next that continues without a gap */
    char s[100];
    uint32_t got = 0, nx2 = 0, since = 0;
    for (int k = 0; k < 200 && since < L.next_seq; k++) {
        size_t m = cn_weblog_read(&L, since, s, sizeof s, &nx2);
        if (m == 0u && nx2 == since) {
            break;
        }
        for (const char *c = s; *c != '\0'; c++) {
            if (*c == '\n') {
                got++;
            }
        }
        since = nx2;
    }
    CN_ASSERT_EQ(got, 64);
    /* clear: only the RAM ring */
    cn_weblog_clear(&L);
    CN_ASSERT_EQ(cn_weblog_read(&L, 0, b, sizeof b, &nx), 0);
    CN_ASSERT(cn_weblog_add(&L, 300, CN_WL_INFO, CN_WL_CAT_CORE, "after clear"));
    n = cn_weblog_read(&L, 0, b, sizeof b, &nx);
    CN_ASSERT(strstr(b, "after clear") != NULL && strstr(b, "line") == NULL);
}

static void scrub(const char *in, char *out, size_t cap)
{
    strncpy(out, in, cap - 1u);
    out[cap - 1u] = '\0';
    (void)cn_weblog_scrub(&L, out, cap);
}

static void t_log_scrub(void)
{
    char o[200];
    cn_weblog_init(&L);
    cn_weblog_set_secret(&L, 0, "ZQXW234567");                                      /* the AP passphrase of this window */
    cn_weblog_set_secret(&L, 1, "a1b2c3d4e5f60718293a4b5c6d7e8f90");               /* the token */
    scrub("plain text without secrets: state 2 -> 3", o, sizeof o);
    CN_ASSERT(strcmp(o, "plain text without secrets: state 2 -> 3") == 0);
    scrub("passphrase is ZQXW234567 ok", o, sizeof o);
    CN_ASSERT(strstr(o, "ZQXW234567") == NULL && strstr(o, "[redacted]") != NULL);
    scrub("token a1b2c3d4e5f60718293a4b5c6d7e8f90 accepted", o, sizeof o);
    CN_ASSERT(strstr(o, "a1b2c3d4") == NULL);
    scrub("X-CN-Token: wrongvalue123", o, sizeof o);
    CN_ASSERT(strstr(o, "wrongvalue123") == NULL);
    scrub("passkey 123456 shown", o, sizeof o);
    CN_ASSERT(strstr(o, "123456") == NULL);
    scrub("pairing passkey=654321, retry", o, sizeof o);
    CN_ASSERT(strstr(o, "654321") == NULL && strstr(o, "retry") != NULL);
    scrub("password=hunter2 user=x", o, sizeof o);
    CN_ASSERT(strstr(o, "hunter2") == NULL && strstr(o, "user=x") != NULL);
    scrub("ltk: 00112233 key:abcdef", o, sizeof o);
    CN_ASSERT(strstr(o, "00112233") == NULL && strstr(o, "abcdef") == NULL);
    scrub("sha256 0123456789abcdef0123456789ABCDEF done", o, sizeof o);              /* key / hash sized hex runs */
    CN_ASSERT(strstr(o, "0123456789abcdef") == NULL && strstr(o, "[hex]") != NULL);
    scrub("addr 0x1234 crc deadbeef ok", o, sizeof o);                               /* short hex is not a secret */
    CN_ASSERT(strcmp(o, "addr 0x1234 crc deadbeef ok") == 0);
    scrub("monkey=banana", o, sizeof o);                                              /* word boundary: not a key */
    CN_ASSERT(strcmp(o, "monkey=banana") == 0);
    /* it holds on the way into the ring, from ESP_LOG and from the debug log, and again at display time */
    cn_weblog_set_level(&L, CN_WL_DEBUG);
    CN_ASSERT(cn_weblog_add(&L, 1, CN_WL_INFO, CN_WL_CAT_BLE, "bond ltk=0011223344556677 stored"));
    CN_ASSERT(cn_weblog_add_esp(&L, 2, "\033[0;32mI (555) cn_ble: passkey 987654 requested\033[0m\n"));
    CN_ASSERT(cn_weblog_add_esp(&L, 3, "W (556) wifi: psk=ZQXW234567"));
    char b[2048];
    uint32_t nx;
    (void)cn_weblog_read(&L, 0, b, sizeof b, &nx);
    CN_ASSERT(strstr(b, "0011223344556677") == NULL && strstr(b, "987654") == NULL && strstr(b, "ZQXW234567") == NULL);
    CN_ASSERT(strstr(b, " I ble ") != NULL && strstr(b, " W web ") != NULL);        /* level and category from the ESP_LOG line */
    CN_ASSERT(strstr(b, "\033") == NULL);
    /* a secret registered AFTER the line was stored is still hidden (the passphrase appears in a late log line only when the
     * secrets list is current: sets are made at window open, before any line) */
    scrub("overlong " "AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA", o, sizeof o);
    CN_ASSERT(strlen(o) < sizeof o);
    /* control and non-ASCII bytes cannot break the page / download */
    CN_ASSERT(cn_weblog_add(&L, 4, CN_WL_INFO, CN_WL_CAT_CORE, "bin \x01\x7f\xff ok\r\n"));
    (void)cn_weblog_read(&L, 0, b, sizeof b, &nx);
    CN_ASSERT(strstr(b, "bin ??? ok\n") != NULL);
}

typedef struct { uint32_t w; } dlsrc_t;
static uint32_t dl_written(void *c) { return ((dlsrc_t *)c)->w; }
static bool dl_get(void *c, uint32_t i, cn_web_dlogent_t *o)
{
    dlsrc_t *s = c;
    if (i >= s->w) {
        return false;
    }
    memset(o, 0, sizeof *o);
    o->ms = 100u * i;
    o->boot = 3;
    o->ev = 5;
    o->arg = i;
    strcpy(o->name, i % 2u == 0u ? "error" : "state");
    return true;
}

static void t_log_dlog(void)
{
    dlsrc_t s = { 5 };
    cn_web_dlog_src_t src = { &s, dl_written, dl_get };
    char b[2048];
    uint32_t nx;
    cn_weblog_init(&L);
    cn_weblog_pull_dlog(&L, &src);
    CN_ASSERT_EQ(cn_weblog_read(&L, 0, b, sizeof b, &nx), 0);                        /* quiet by default: kept, not shown */
    cn_weblog_set_level(&L, CN_WL_ERROR);
    (void)cn_weblog_read(&L, 0, b, sizeof b, &nx);
    CN_ASSERT(strstr(b, " E core dlog boot 3 error 0x4") != NULL);
    CN_ASSERT(strstr(b, " state ") == NULL);                                          /* info events below the level */
    cn_weblog_set_level(&L, CN_WL_INFO);
    (void)cn_weblog_read(&L, 0, b, sizeof b, &nx);
    CN_ASSERT(strstr(b, "dlog boot 3 state 0x3") != NULL);
    s.w = 7;                                                                          /* two new entries, no duplicates of the old */
    cn_weblog_pull_dlog(&L, &src);
    cn_weblog_pull_dlog(&L, &src);
    CN_ASSERT_EQ(L.next_seq, 8);
    /* a ring that wrapped by more than its size: only what is retained */
    s.w = 1000;
    cn_weblog_pull_dlog(&L, &src);
    CN_ASSERT_EQ(L.next_seq, 8 + 64);
    s.w = 3;                                                                          /* reset ring (smaller counter): start over */
    cn_weblog_pull_dlog(&L, &src);
    CN_ASSERT_EQ(L.next_seq, 8 + 64 + 3);
}

/* ================================================================ values JSON (fake signal store) */

static cn_web_in_t IN;

static void in_init(bool bus_read)
{
    memset(&IN, 0, sizeof IN);
    cn_sigstore_init(&IN.sig);
    IN.now_ms = 100000;
    IN.bus_read = bus_read;
    IN.can_link = bus_read ? 2u : 4u;                 /* 4 = error passive: the current real-car state */
    IN.car_state = 2;
    IN.poll_profile = 1;
    IN.v12_valid = true;
    IN.v12_mv = 12400;
    strcpy(IN.fw_str, "3.0.0-test");
    strcpy(IN.slot, "ota_0");
    IN.ota_allowed = true;
}

static const cn_sigdef_t *sd(const char *name) { return cn_sig_find_by_name(name); }

static void put(const char *name, int64_t raw, uint32_t rx)
{
    CN_ASSERT_EQ(cn_sigstore_update(&IN.sig, sd(name)->id, raw, CN_SRC_UDS, rx), 0);
}

static int count_sub(const char *h, const char *n)
{
    int c = 0;
    for (const char *p = strstr(h, n); p != NULL; p = strstr(p + 1, n)) {
        c++;
    }
    return c;
}

static void t_values_no_data(void)
{
    char b[CN_WEB_RESP_MAX];
    in_init(false);                                   /* bus not read (error passive) ... */
    put("SOC_DISPLAY", 814, 99000);                   /* ... but the store holds young, valid numbers */
    put("HV_POWER", -125, 99500);
    put("ODOMETER", 123456, 99900);
    put("V12_ADAPTER", 12400, 99900);                 /* measured by the adapter itself: shown even when the bus is not read */
    size_t n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
    CN_ASSERT(n > 0);
    /* 2026-12-09: values already received stay on screen, but only as STALE with their real age; the others never had a value */
    CN_ASSERT_EQ(count_sub(b, "\"state\":\"no_data\""), 30);                           /* 37 bus-derived signals minus the 3 that were received */
    CN_ASSERT_EQ(count_sub(b, "\"text\":null"), 30);
    CN_ASSERT(strstr(strstr(b, "\"name\":\"V12_ADAPTER\""), "\"v\":12.4") != NULL);
    CN_ASSERT_EQ(count_sub(b, "\"state\":\"stale\""), 3);
    CN_ASSERT(strncmp(strstr(strstr(b, "\"name\":\"SOC_DISPLAY\""), "\"state\":"), "\"state\":\"stale\"", 15) == 0);
    CN_ASSERT(strstr(strstr(b, "\"name\":\"SOC_DISPLAY\""), "\"text\":\"81.4\"") != NULL);    /* the stored number is kept ... */
    CN_ASSERT(strstr(strstr(b, "\"name\":\"SOC_DISPLAY\""), "\"age_ms\":1000") != NULL);      /* ... with its real age, never as live */
    CN_ASSERT_EQ(count_sub(b, "\"fresh\""), 1);                                         /* only the local V12 reading */
    CN_ASSERT(strstr(b, "\"read\":false") != NULL);
    CN_ASSERT(strstr(b, "error passive") != NULL);
    for (uint8_t cl = 0; cl <= 6; cl++) {              /* every link state without reading says no data with a reason */
        IN.can_link = cl;
        IN.bus_read = false;
        n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
        CN_ASSERT(n > 0 && count_sub(b, "\"state\":\"no_data\"") == 30 && count_sub(b, "\"state\":\"stale\"") == 3 && strstr(b, "\"note\":\"\"") == NULL);
    }
}

static void t_values_old_snapshot(void)
{
    char b[CN_WEB_RESP_MAX];
    in_init(true);                                    /* the bus was read when the owner task posted the snapshot ... */
    put("SOC_DISPLAY", 814, 99000);
    CN_ASSERT(cn_web_values_json(&IN, IN.now_ms + 1000, b, sizeof b) > 0 && strstr(b, "\"read\":true") != NULL);
    size_t n = cn_web_values_json(&IN, IN.now_ms + 3001, b, sizeof b);   /* ... but nothing was posted for over 3 s (owner stalled) */
    CN_ASSERT(n > 0 && strstr(b, "\"read\":false") != NULL);
    CN_ASSERT(strncmp(strstr(strstr(b, "\"name\":\"SOC_DISPLAY\""), "\"state\":"), "\"state\":\"stale\"", 15) == 0);   /* kept, but never as live */
    CN_ASSERT_EQ(count_sub(b, "\"state\":\"no_data\""), 32);
}

/* 2026-12-10l (owner rule): the word "invalid" (any case) is never produced for the user */
static bool has_word_invalid(const char *t)
{
    for (; *t != '\0'; t++) {
        if ((t[0] | 0x20) == 'i' && (t[1] | 0x20) == 'n' && (t[2] | 0x20) == 'v' && (t[3] | 0x20) == 'a' && (t[4] | 0x20) == 'l' && (t[5] | 0x20) == 'i' && (t[6] | 0x20) == 'd') {
            return true;
        }
    }
    return false;
}

static void t_values_live(void)
{
    char b[CN_WEB_RESP_MAX];
    in_init(true);
    put("SOC_DISPLAY", 814, 98000);                   /* 81.4 %, age 2 s */
    put("HV_CURRENT", -125, 99000);                   /* -12.5 A */
    put("HV_POWER", -125, 99000);                     /* raw 100 per unit: -1.25 kW */
    put("ODOMETER", 123456, 99000);                   /* 12345.6 km */
    put("CELL_V_MIN", 3412, 99000);                   /* mV, 0 decimals */
    put("V12_CAR", 12345, 99000);                     /* 3 decimals */
    put("SPEED", 5000, 60000);                        /* 50.00 km/h, 40 s old, interval 10 s: stale after 30 s */
    put("OUTSIDE_TEMP", -35, 90000);                  /* -3.5 C, 10 s, interval 60 s: fresh */
    cn_sigstore_set_na(&IN.sig, sd("RANGE_REMAINING")->id, CN_SRC_UDS, 99000);
    CN_ASSERT(cn_sigstore_update(&IN.sig, sd("CELL_V_MAX")->id, 9999, CN_SRC_UDS, 99000) == 0);   /* out of range: INVALID */
    size_t n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
    CN_ASSERT(n > 0);
    CN_ASSERT(strstr(b, "\"v\":81.4") != NULL && strstr(b, "\"text\":\"81.4\"") != NULL);
    CN_ASSERT(strstr(b, "\"v\":-12.5") != NULL);
    CN_ASSERT(strstr(b, "\"v\":-1.25") != NULL);
    CN_ASSERT(strstr(b, "\"v\":12345.6") != NULL);
    CN_ASSERT(strstr(b, "\"v\":3412") != NULL);
    CN_ASSERT(strstr(b, "\"v\":12.345") != NULL);
    CN_ASSERT(strstr(b, "\"v\":-3.5") != NULL);
    CN_ASSERT(strstr(b, "\"age_ms\":2000") != NULL);
    CN_ASSERT(strstr(b, "\"src\":\"uds\"") != NULL);
    CN_ASSERT(strstr(b, "\"read\":true") != NULL && strstr(b, "listening, traffic") != NULL);
    /* states as the app derives them */
    const char *sp = strstr(b, "\"name\":\"SPEED\"");
    CN_ASSERT(sp != NULL && strstr(sp, "\"state\":\"stale\"") != NULL && strstr(sp, "\"state\":\"stale\"") < strstr(sp, "\"name\":\"OUTSIDE_TEMP\""));
    const char *ot = strstr(b, "\"name\":\"OUTSIDE_TEMP\"");
    CN_ASSERT(ot != NULL && strncmp(strstr(ot, "\"state\":"), "\"state\":\"fresh\"", 15) == 0);
    const char *rr = strstr(b, "\"name\":\"RANGE_REMAINING\"");
    CN_ASSERT(rr != NULL && strncmp(strstr(rr, "\"state\":"), "\"state\":\"unavailable\"", 21) == 0);
    const char *cv = strstr(b, "\"name\":\"CELL_V_MAX\"");
    CN_ASSERT(cv != NULL && strncmp(strstr(cv, "\"state\":"), "\"state\":\"stale\"", 15) == 0);   /* 2026-12-10l: INVALID is shown as stale without a value, never as "invalid" */
    CN_ASSERT(!has_word_invalid(b));                                                              /* the document never contains the word, whatever the state */
    const char *en = strstr(b, "\"name\":\"ENERGY_IN_TOTAL\"");                        /* never seen */
    CN_ASSERT(en != NULL && strncmp(strstr(en, "\"state\":"), "\"state\":\"unavailable\"", 21) == 0);
    CN_ASSERT(strstr(cv, "\"v\":null") != NULL);
    /* same list and order as the app's dashboard tiles, then the rest of the catalogue: 34 signals in all (2026-12-10k: no charge / drive state, no cell temperatures) */
    CN_ASSERT_EQ(count_sub(b, "\"id\":"), 34);
    CN_ASSERT(strstr(b, "\"label\":\"Charge (displayed)\"") != NULL && strstr(b, "\"label\":\"12 V battery\"") != NULL);
    CN_ASSERT(strstr(b, "\"unit\":\"\xc2\xb0" "C\"") != NULL);
    CN_ASSERT(strstr(b, "SOC_DISPLAY") < strstr(b, "SOC_BMS") && strstr(b, "SOC_BMS") < strstr(b, "HV_POWER") && strstr(b, "HV_POWER") < strstr(b, "CHARGE_POWER") && strstr(b, "CHARGE_POWER") < strstr(b, "HV_TEMP_MIN"));
    /* the age keeps growing, the freshness limit is max(3 x the interval, 12 s) (SOC 10 s -> 30 s) */
    IN.now_ms = 98000u + 30000u; n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
    CN_ASSERT(strncmp(strstr(strstr(b, "\"name\":\"SOC_DISPLAY\""), "\"state\":"), "\"state\":\"fresh\"", 15) == 0);
    IN.now_ms = 98000u + 30001u; n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
    CN_ASSERT(strncmp(strstr(strstr(b, "\"name\":\"SOC_DISPLAY\""), "\"state\":"), "\"state\":\"stale\"", 15) == 0);
    /* the limit does not depend on the profile any more (HV_POWER 5 s -> 15 s in every profile) */
    for (uint8_t prof = 1; prof <= 3; prof++) {
        IN.poll_profile = prof;
        IN.now_ms = 99000u + 15000u; n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
        CN_ASSERT(strncmp(strstr(strstr(b, "\"name\":\"HV_POWER\""), "\"state\":"), "\"state\":\"fresh\"", 15) == 0);
        IN.now_ms = 99000u + 15001u; n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
        CN_ASSERT(strncmp(strstr(strstr(b, "\"name\":\"HV_POWER\""), "\"state\":"), "\"state\":\"stale\"", 15) == 0);
    }
    /* a value from the future (clock inconsistency) is stale with no age */
    IN.poll_profile = 1;
    n = cn_web_values_json(&IN, 50000u, b, sizeof b);
    CN_ASSERT(n > 0 && strstr(strstr(b, "\"name\":\"SOC_DISPLAY\""), "\"state\":\"stale\"") != NULL);
    /* too small a buffer is an error, never a cut-off document */
    CN_ASSERT_EQ(cn_web_values_json(&IN, IN.now_ms, b, 200), 0);
    /* mock data is flagged */
    IN.mock = true;
    n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
    CN_ASSERT(strstr(b, "\"mock\":true") != NULL);
}

/* 2026-12-10l: whatever the stored state (INVALID included, from any writer), with the bus read or not, no tile / document text says "invalid", and the page itself never contains the word */
static void t_never_says_invalid(void)
{
    char b[CN_WEB_RESP_MAX];
    for (unsigned bus = 0; bus < 2u; bus++) {
        in_init(bus != 0u);
        put("SOC_DISPLAY", 814, 98000);
        CN_ASSERT(cn_sigstore_update(&IN.sig, sd("HV_POWER")->id, 99999, CN_SRC_DERIVED, 99500) == 0);        /* out of range: INVALID in the store */
        CN_ASSERT(cn_sigstore_update(&IN.sig, sd("CHARGE_POWER")->id, 99999, CN_SRC_DERIVED, 99500) == 0);
        CN_ASSERT(cn_sigstore_update(&IN.sig, sd("CELL_V_MAX")->id, 9999, CN_SRC_UDS, 99000) == 0);
        CN_ASSERT(cn_sigstore_update(&IN.sig, sd("CELL_V_MIN")->id, 9999, CN_SRC_UDS, 99000) == 0);
        size_t n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
        CN_ASSERT(n > 0);
        CN_ASSERT(!has_word_invalid(b));
        const char *hp = strstr(b, "\"name\":\"HV_POWER\"");
        CN_ASSERT(hp != NULL && strstr(hp, "\"v\":null") != NULL);
    }
    CN_ASSERT(!has_word_invalid(cn_web_html) && !has_word_invalid(cn_web_js) && !has_word_invalid(cn_web_css));
    CN_ASSERT(strstr(cn_web_js, "no valid reading") != NULL);                                                /* the text of a tile without a value */
}

static void t_status_json(void)
{
    char b[4096];
    cn_webwin_t w;
    in_init(false);
    IN.last_error = 2;
    open_ok();
    w = W;
    size_t n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(n > 0);
    CN_ASSERT(strstr(b, "\"tx_built\":false") != NULL);
    CN_ASSERT(strstr(b, "\"slot\":\"ota_0\"") != NULL && strstr(b, "\"str\":\"3.0.0-test\"") != NULL);
    CN_ASSERT(strstr(b, "\"v12_mv\":12400") != NULL);
    CN_ASSERT(strstr(b, "error passive") != NULL && strstr(b, "\"state\":\"on\"") != NULL && strstr(b, "\"left_s\":599") != NULL);
    CN_ASSERT(strstr(b, w.token) == NULL && strstr(b, w.pw) == NULL);                   /* the status never carries the credentials */
    IN.v12_valid = false;
    IN.tx_built = true;
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(strstr(b, "\"v12_mv\":null") != NULL && strstr(b, "\"tx_built\":true") != NULL);
    CN_ASSERT_EQ(cn_web_status_json(&w, &IN, T, b, 50), 0);
}

/* ================================================================ dispatcher */

static cn_web_t WEB;
static uint8_t g_level_cb;
static int g_ctl_op;
static void on_level(void *c, uint8_t lv) { (void)c; g_level_cb = lv; }
static int ota_ctl(void *c, uint8_t op) { (void)c; g_ctl_op = op; return 0; }
static int g_poll_n, g_poll_start_n, g_poll_stop_n, g_poll_chg_n;
static uint8_t g_poll_last;
static void on_poll(void *c, uint8_t mode)
{
    (void)c;
    g_poll_n++;
    g_poll_last = mode;
    if (mode == CN_WEB_POLL_STOP) {
        g_poll_stop_n++;
    } else {
        g_poll_start_n++;
        g_poll_chg_n += mode == CN_WEB_POLL_CHG ? 1 : 0;
    }
}
/* 2026-12-10h: the job hook; g_job_rc is what the glue answers (0 = queued) */
static int g_job_n, g_job_cells_n, g_job_dtc_n, g_job_rc;
static uint8_t g_job_kind, g_job_ecu;
static int on_job(void *c, uint8_t kind, uint8_t ecu)
{
    (void)c;
    g_job_n++;
    g_job_kind = kind;
    g_job_ecu = ecu;
    g_job_cells_n += kind == CN_WEB_JOB_CELLS ? 1 : 0;
    g_job_dtc_n += kind == CN_WEB_JOB_DTC ? 1 : 0;
    return g_job_rc;
}
static int g_cancel_n;
static void on_cancel(void *c) { (void)c; g_cancel_n++; }
static cn_ota_env_t env_car_awake(void)
{
    cn_ota_env_t e = env_quiet();
    e.core_asleep = false;
    e.car_awake = true;
    e.bus_quiet_ms = 0;
    e.v12_mv = 14500;                                  /* 10r: an awake car, the lock gate open (a request is not refused by it) */
    e.lock_gate = false;
    return e;
}

static void web_open(void)
{
    uint8_t r[CN_WEB_RND_BYTES];
    cn_ota_env_t e = env_quiet();
    rnd_fill(r, 33);
    cn_web_init(&WEB);
    WEB.on_level = on_level;
    WEB.on_poll = on_poll;
    g_poll_n = g_poll_start_n = g_poll_stop_n = g_poll_chg_n = 0;
    WEB.on_job = on_job;
    g_job_n = g_job_cells_n = g_job_dtc_n = g_job_rc = 0;
    WEB.on_cancel = on_cancel;
    g_cancel_n = 0;
    WEB.env = env_car_awake();                                            /* 2026-12-10h: the car is awake unless a test says otherwise */
    WEB.have_env = true;
    WEB.ota_ctl = ota_ctl;
    WEB.log_max = CN_WL_INFO;
    in_init(false);
    WEB.in = IN;
    WEB.have_in = true;
    CN_ASSERT_EQ(cn_webwin_open(&WEB.win, 1000, true, &e, 200000u, r), 0);
    T = 2000;
    g_level_cb = 99;
    g_ctl_op = 0;
}

static char RB[CN_WEB_RESP_MAX];
static cn_web_resp_t RS;

static void call(const char *m, const char *path, const char *query, bool tok)
{
    cn_web_req_t r = rq(m, path);
    r.query = query;
    r.token = tok ? WEB.win.token : NULL;
    cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
}

static void t_dispatch(void)
{
    web_open();
    call("GET", "/", NULL, false);                                       /* the page loads without a token */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.ctype, "text/html") != NULL && strstr(RS.body, "/app.js") != NULL);
    call("GET", "/app.js", NULL, false);
    CN_ASSERT_EQ(RS.status, 200);
    call("GET", "/app.css", NULL, false);
    CN_ASSERT_EQ(RS.status, 200);
    for (const char *p = "/api/status"; p != NULL; p = strcmp(p, "/api/status") == 0 ? "/api/values" : strcmp(p, "/api/values") == 0 ? "/api/log" :
                                                          strcmp(p, "/api/log") == 0 ? "/api/log/download" : strcmp(p, "/api/log/download") == 0 ? "/api/log/cfg" : NULL) {
        call("GET", p, NULL, false);
        CN_ASSERT_EQ(RS.status, 401);                                      /* everything under /api needs the token */
    }
    call("GET", "/api/status", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    call("GET", "/api/values", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "no_data") != NULL);
    call("GET", "/nope", NULL, true);
    CN_ASSERT_EQ(RS.status, 404);
    /* the pin test was removed (2026-12-03): no pin test page, script or route exists, whatever the request */
    call("GET", "/pin.js", NULL, false);
    CN_ASSERT_EQ(RS.status, 404);
    call("GET", "/api/pin/state", NULL, true);
    CN_ASSERT_EQ(RS.status, 404);
    call("POST", "/api/pin/start", "mode=rx&force=1", true);
    CN_ASSERT_EQ(RS.status, 404);
    call("GET", "/", NULL, false);
    CN_ASSERT(strstr(RS.body, "Pin test") == NULL && strstr(RS.body, "pin.js") == NULL);
    /* the permanent-mode routes do not exist in the windowed mode */
    call("POST", "/api/wifi/psk", NULL, true);
    CN_ASSERT_EQ(RS.status, 404);
    call("POST", "/api/status", NULL, true);
    CN_ASSERT_EQ(RS.status, 405);
    call("GET", "/api/close", NULL, true);
    CN_ASSERT_EQ(RS.status, 405);                                          /* no state change by GET */
    CN_ASSERT_EQ(WEB.win.st, CN_WEB_ON);
    WEB.have_in = false;
    call("GET", "/api/values", NULL, true);
    CN_ASSERT_EQ(RS.status, 503);                                          /* no snapshot: no invented numbers */
    /* log switches */
    call("POST", "/api/log/set", "level=info", true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(WEB.log.level, CN_WL_INFO);
    CN_ASSERT_EQ(g_level_cb, CN_WL_INFO);
    call("POST", "/api/log/set", "level=loud", true);
    CN_ASSERT_EQ(RS.status, 400);
    call("POST", "/api/log/set", "cat=ble&on=0", true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT((WEB.log.cats & (1u << CN_WL_CAT_BLE)) == 0u);
    CN_ASSERT(strstr(RS.body, "\"ble\":false") != NULL && strstr(RS.body, "\"level\":\"info\"") != NULL && strstr(RS.body, "\"max\":\"info\"") != NULL);
    call("POST", "/api/log/set", "cat=nosuch&on=1", true);
    CN_ASSERT_EQ(RS.status, 400);
    call("POST", "/api/log/set", "cat=ble", true);
    CN_ASSERT_EQ(RS.status, 400);
    call("POST", "/api/log/set", "level=debug", false);
    CN_ASSERT_EQ(RS.status, 401);                                          /* the switches exist only inside the authenticated window */
    CN_ASSERT_EQ(WEB.log.level, CN_WL_INFO);
    /* tail + download + clear */
    CN_ASSERT(cn_weblog_add(&WEB.log, 5, CN_WL_INFO, CN_WL_CAT_CORE, "hello log"));
    call("GET", "/api/log", "since=0", true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "hello log") != NULL && RS.x_next[0] != '\0' && !RS.attachment);
    call("GET", "/api/log/download", NULL, true);
    CN_ASSERT(RS.attachment && strstr(RS.body, "hello log") != NULL);
    call("POST", "/api/log/clear", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    call("GET", "/api/log", "since=0", true);
    CN_ASSERT_EQ(RS.len, 0);
    /* close, reboot */
    call("POST", "/api/ota/reboot", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_ctl_op, CN_OTA_OP_REBOOT);
    call("POST", "/api/close", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(WEB.win.st, CN_WEB_CLOSING);
    call("POST", "/api/log/clear", NULL, true);
    CN_ASSERT_EQ(RS.status, 423);
    /* a buffer below the contract is refused, not overrun */
    cn_web_req_t r = rq("GET", "/api/status");
    r.token = WEB.win.token;
    cn_web_handle(&WEB, &r, RB, 100, T, &RS);
    CN_ASSERT_EQ(RS.status, 500);
}

static void t_page_no_external(void)
{
    const char *pages[3] = { cn_web_html, cn_web_js, cn_web_css };
    for (int i = 0; i < 3; i++) {
        CN_ASSERT(strstr(pages[i], "http:") == NULL && strstr(pages[i], "https:") == NULL);           /* no external resource */
        CN_ASSERT(strstr(pages[i], "//cdn") == NULL && strstr(pages[i], "@import") == NULL);
        CN_ASSERT(strstr(pages[i], "eval(") == NULL && strstr(pages[i], "document.write") == NULL);
        CN_ASSERT(strstr(pages[i], "localStorage") == NULL);                                          /* the token is not persisted */
    }
    CN_ASSERT(strstr(cn_web_html, "<script>") == NULL && strstr(cn_web_html, " onclick") == NULL);   /* CSP: no inline script */
    CN_ASSERT(strstr(cn_web_html, "style=") == NULL);
    CN_ASSERT(strlen(cn_web_html) + strlen(cn_web_js) + strlen(cn_web_css) < 32000u);          /* dashboard included (2026-12-03); 2026-12-10h: Charge, Battery, cells, fault codes (spec R8: about +6 KB) */
    CN_ASSERT(strstr(cn_web_js, "/update") != NULL && strstr(cn_web_js, "CNOTAHDR") != NULL);   /* raw upload, .cnota cut to its image */
    CN_ASSERT(strstr(cn_web_js, "/api/wifi/psk") != NULL);
    CN_ASSERT(strstr(cn_web_js, "SOC_DISPLAY") != NULL && strstr(cn_web_js, "CELL_V_DELTA") != NULL);   /* the app's tiles */
    CN_ASSERT(strstr(CN_WEB_CSP, "default-src 'none'") != NULL);
    CN_ASSERT(strstr(cn_web_js, "X-CN-Token") != NULL);
    CN_ASSERT(strstr(cn_web_js, "/api/ota/upload") != NULL && strstr(cn_web_js, "/api/log/set") != NULL);
}

/* the web page may REQUEST one batch of read-only reads, only through the on_poll callback (never a transmit path of its own) */
static void t_poll_endpoints(void)
{
    web_open();
    const char *paths[2] = { "/api/poll", "/api/poll/stop" };
    for (int i = 0; i < 2; i++) {
        call("GET", paths[i], NULL, true);
        CN_ASSERT_EQ(RS.status, 405);                                      /* POST only */
        call("PUT", paths[i], NULL, true);
        CN_ASSERT_EQ(RS.status, 405);
        call("POST", paths[i], NULL, false);
        CN_ASSERT_EQ(RS.status, 401);                                      /* the same session rules as /api/log/set */
    }
    CN_ASSERT_EQ(g_poll_n, 0);
    call("POST", "/api/poll", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "\"ok\":true") != NULL && strstr(RS.body, "\"busy\":false") != NULL);
    CN_ASSERT_EQ(g_poll_start_n, 1);
    T += 1999u;                                                            /* within 2 s: answered busy, NOT forwarded */
    call("POST", "/api/poll", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "\"busy\":true") != NULL && strstr(RS.body, "\"ok\":true") != NULL);
    CN_ASSERT_EQ(g_poll_n, 1);
    call("POST", "/api/poll/stop", NULL, true);                            /* a stop is never rate limited */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_poll_stop_n, 1);
    call("POST", "/api/poll/stop", NULL, true);
    CN_ASSERT_EQ(g_poll_stop_n, 2);
    T += 1u;                                                               /* 2000 ms after the first start */
    call("POST", "/api/poll", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"busy\":false") != NULL);
    CN_ASSERT_EQ(g_poll_start_n, 2);
    WEB.on_poll = NULL;                                                    /* no glue: an honest error, no crash */
    T += 5000u;
    call("POST", "/api/poll", NULL, true);
    CN_ASSERT_EQ(RS.status, 503);
    CN_ASSERT_EQ(g_poll_n, 4);
    WEB.on_poll = on_poll;
    cn_webwin_close(&WEB.win, T, CN_WEB_CLOSE_USER);                       /* window closed: nothing is forwarded */
    T += 5000u;
    call("POST", "/api/poll", NULL, true);
    CN_ASSERT(RS.status == 423 || RS.status == 401);
    CN_ASSERT_EQ(g_poll_n, 4);
}

/* ================================================================ 2026-12-10h: web EV parity (poll profile, cell check, fault codes) */

/* POST /api/poll?p=: only dash (the default) and chg; anything else is 400 and nothing is forwarded */
static void t_ev_poll_profile_is_an_enum(void)
{
    web_open();
    call("POST", "/api/poll", NULL, true);                                 /* no p: DASHBOARD, as before */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_poll_last, CN_WEB_POLL_DASH);
    T += 2000u;
    call("POST", "/api/poll", "p=dash", true);
    CN_ASSERT_EQ(g_poll_last, CN_WEB_POLL_DASH);
    CN_ASSERT_EQ(g_poll_n, 2);
    T += 2000u;
    call("POST", "/api/poll", "p=chg", true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "\"ok\":true") != NULL);
    CN_ASSERT_EQ(g_poll_last, CN_WEB_POLL_CHG);
    CN_ASSERT_EQ(g_poll_chg_n, 1);
    const char *bad[] = { "p=3", "p=1", "p=drive", "p=", "p=CHG", "p=chg2", "p=dashx", "p=0x3", "p=-1", "p=%63hg", "x=1&p=3", "p=chargingchargingcharging",
                          "p=dash%20", "p=chg;" };
    int n0 = g_poll_n;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        T += 2000u;
        call("POST", "/api/poll", bad[i], true);
        CN_ASSERT_EQ(RS.status, 400);
    }
    CN_ASSERT_EQ(g_poll_n, n0);                                            /* the hook was not called once */
    T += 2000u;
    call("POST", "/api/poll", "other=1", true);                            /* an unrelated key is ignored: the default */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_poll_last, CN_WEB_POLL_DASH);
    call("POST", "/api/poll/stop", "p=3", true);                           /* a stop never looks at it */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_poll_last, CN_WEB_POLL_STOP);
}

/* the Charge batch needs the car awake (owner decision 2026-12-10); the plain Start is unchanged */
static void t_ev_poll_chg_needs_the_car_awake(void)
{
    web_open();
    cn_ota_env_t asleep = env_dcdc_on();                                   /* asleep for the request guard; the lock gate is open (10r: the radio evidence is no permit) */
    WEB.env = asleep;
    call("POST", "/api/poll", "p=chg", true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"ok\":false") != NULL && strstr(RS.body, "\"why\":\"car_asleep\"") != NULL);
    CN_ASSERT_EQ(g_poll_n, 0);                                             /* nothing forwarded, the rate window not used */
    call("POST", "/api/poll", "p=dash", true);                             /* plain Start: behaviour unchanged (owner skipped that item) */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_poll_last, CN_WEB_POLL_DASH);
    T += 2000u;
    WEB.have_env = false;                                                  /* no environment yet: not awake */
    call("POST", "/api/poll", "p=chg", true);
    CN_ASSERT_EQ(RS.status, 409);
    WEB.have_env = true;
    WEB.env = env_car_awake();
    call("POST", "/api/poll", "p=chg", true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_poll_last, CN_WEB_POLL_CHG);
}

/* 10r: the car_locked_or_sleeping gate reaches the page: every request for car data (plain Start, Charge Start, cell check, fault codes) is 409
 * {"why":"car_locked_or_sleeping"} and nothing is forwarded; Stop and Cancel always pass */
static void t_lock_gate_409_on_every_request_route(void)
{
    web_open();
    WEB.env = env_car_awake();                                             /* the core says awake and polling is allowed otherwise ... */
    WEB.env.lock_gate = true;                                              /* ... but the 12 V rule says locked / asleep */
    call("POST", "/api/poll", NULL, true);                                 /* plain Start (no car_asleep guard before 10r) */
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"ok\":false") != NULL && strstr(RS.body, "\"why\":\"car_locked_or_sleeping\"") != NULL);
    T += 2000u;
    call("POST", "/api/poll", "p=dash", true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"car_locked_or_sleeping\"") != NULL);
    T += 2000u;
    call("POST", "/api/poll", "p=chg", true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"car_locked_or_sleeping\"") != NULL);
    call("POST", "/api/cells/check", NULL, true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"car_locked_or_sleeping\"") != NULL);
    T += 5000u;
    call("POST", "/api/dtc", "ecu=1", true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"car_locked_or_sleeping\"") != NULL);
    CN_ASSERT_EQ(g_poll_n, 0);                                             /* nothing was forwarded to the core */
    CN_ASSERT_EQ(g_job_n, 0);
    call("POST", "/api/poll/stop", NULL, true);                            /* stopping always passes */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_poll_last, CN_WEB_POLL_STOP);
    call("POST", "/api/job/cancel", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_cancel_n, 1);
    /* a bad value is still 400 (checked first), the gate does not change the validation order */
    call("POST", "/api/poll", "p=3", true);
    CN_ASSERT_EQ(RS.status, 400);
    /* the gate opens: the same requests go through */
    WEB.env.lock_gate = false;
    T += 2000u;
    call("POST", "/api/poll", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_poll_last, CN_WEB_POLL_DASH);
    T += 2000u;
    call("POST", "/api/poll", "p=chg", true);
    CN_ASSERT_EQ(RS.status, 200);
    call("POST", "/api/cells/check", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    /* the DC/DC-on evidence of the radio is no permit: a rest state with the gate open is still "car_asleep" for the charge batch / jobs */
    WEB.env = env_dcdc_on();
    T += 5000u;
    call("POST", "/api/poll", "p=chg", true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"car_asleep\"") != NULL);
    /* no environment yet: the core refuses by itself (stop mask), the web layer has nothing to say */
    WEB.have_env = false;
    T += 2000u;
    call("POST", "/api/poll", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
}

/* 10s: a request for car data that cannot run is answered at once with 409 and a reason, never accepted and dropped: with nothing polling and the core asleep
 * cells and fault codes (all three units) say car_asleep, the lock gate wins over it, a busy job says busy; every reason has a text on the page */
static void t_refusals_are_explicit_and_shown(void)
{
    web_open();
    WEB.env = env_dcdc_on();                                               /* nothing polls, the core is asleep, the lock gate is open */
    for (int e = 0; e < 3; e++) {
        char q[8];
        (void)snprintf(q, sizeof q, "ecu=%d", e);
        T += 20000u;
        call("POST", "/api/dtc", q, true);
        CN_ASSERT_EQ(RS.status, 409);
        CN_ASSERT(strstr(RS.body, "\"ok\":false") != NULL && strstr(RS.body, "\"why\":\"car_asleep\"") != NULL);
    }
    T += 20000u;
    call("POST", "/api/cells/check", NULL, true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"car_asleep\"") != NULL);
    CN_ASSERT_EQ(g_job_n, 0);                                              /* nothing was queued: no silent accept */
    WEB.env.lock_gate = true;                                              /* the lock gate wins over the asleep answer */
    T += 20000u;
    call("POST", "/api/dtc", "ecu=0", true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"car_locked_or_sleeping\"") != NULL && strstr(RS.body, "car_asleep") == NULL);
    T += 20000u;
    call("POST", "/api/cells/check", NULL, true);
    CN_ASSERT(RS.status == 409 && strstr(RS.body, "\"why\":\"car_locked_or_sleeping\"") != NULL);
    WEB.env = env_car_awake();
    g_job_rc = CN_WEB_JOB_BUSY;                                            /* a job runs: busy, with its reason */
    T += 20000u;
    call("POST", "/api/dtc", "ecu=2", true);
    CN_ASSERT(RS.status == 409 && strstr(RS.body, "\"why\":\"busy\"") != NULL);
    g_job_rc = 0;
    /* every reason the routes answer has a text in the page (an unknown reason would show only "Refused (409)") */
    static const char *const why[6] = { "car_asleep", "car_locked_or_sleeping", "busy", "rate", "no_poller", "ota" };
    for (int i = 0; i < 6; i++) {
        char k[48];
        (void)snprintf(k, sizeof k, "%s:'", why[i]);
        CN_ASSERT(strstr(cn_web_js, k) != NULL);
    }
    CN_ASSERT(strstr(cn_web_js, "Car locked or asleep (12 V low)") != NULL);
}

/* 10r: adapter.car in /api/status and bus.car in /api/values say why nothing is asked of the car */
static void t_lock_gate_status_text(void)
{
    char b[4096];
    cn_webwin_t w;
    in_init(false);
    open_ok();
    w = W;
    IN.car_state = 2;
    size_t n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(n > 0 && strstr(b, "\"car\":\"awake, parked\"") != NULL && strstr(b, "\"lock_gate\":false") != NULL);
    IN.lock_gate = 1;
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(n > 0 && strstr(b, "\"car\":\"locked/asleep (12 V low)\"") != NULL && strstr(b, "\"lock_gate\":true") != NULL);
    IN.lock_gate = 2;
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(strstr(b, "\"car\":\"locked/asleep (12 V low)\"") != NULL);
    IN.lock_gate = 3;
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(strstr(b, "\"car\":\"no 12 V reading\"") != NULL && strstr(b, "\"lock_gate\":true") != NULL);
    IN.lock_gate = 1;
    static char big[CN_WEB_RESP_MAX];
    n = cn_web_values_json(&IN, IN.now_ms, big, sizeof big);
    CN_ASSERT(n > 0 && strstr(big, "\"car\":\"locked/asleep (12 V low)\"") != NULL);
}

static void t_ev_cells_check_route(void)
{
    web_open();
    call("GET", "/api/cells/check", NULL, true);
    CN_ASSERT_EQ(RS.status, 405);                                          /* a write route: POST only */
    call("PUT", "/api/cells/check", NULL, true);
    CN_ASSERT_EQ(RS.status, 405);
    call("POST", "/api/cells/check", NULL, false);
    CN_ASSERT_EQ(RS.status, 401);                                          /* the same session rules */
    CN_ASSERT_EQ(g_job_n, 0);
    call("POST", "/api/cells/check", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "{\"ok\":true}") != NULL);
    CN_ASSERT_EQ(g_job_cells_n, 1);
    CN_ASSERT_EQ(g_job_kind, CN_WEB_JOB_CELLS);
    CN_ASSERT_EQ(g_job_ecu, 0);
    T += 1999u;
    call("POST", "/api/cells/check", NULL, true);                          /* 2 s limit, like the BLE request */
    CN_ASSERT_EQ(RS.status, 429);
    CN_ASSERT(strstr(RS.body, "\"why\":\"rate\"") != NULL);
    CN_ASSERT_EQ(g_job_n, 1);
    T += 1u;
    call("POST", "/api/cells/check", "ecu=7&p=3&x=%00", true);             /* a query on this route is never read */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_job_n, 2);
    CN_ASSERT_EQ(g_job_ecu, 0);
    /* the glue's refusals reach the page as they are, and do not use up the rate window */
    T += 2000u;
    g_job_rc = CN_WEB_JOB_BUSY;
    call("POST", "/api/cells/check", NULL, true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"busy\"") != NULL);
    g_job_rc = CN_WEB_JOB_OTA;
    call("POST", "/api/cells/check", NULL, true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"ota\"") != NULL);
    g_job_rc = CN_WEB_JOB_NO_POLLER;
    call("POST", "/api/cells/check", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"why\":\"no_poller\"") != NULL);
    g_job_rc = 0;
    call("POST", "/api/cells/check", NULL, true);                          /* the refused ones did not start the window */
    CN_ASSERT_EQ(RS.status, 200);
    WEB.env = env_dcdc_on();                                               /* the car is asleep (10r: lock gate open, so the car_asleep rule answers) */
    T += 2000u;
    int n = g_job_n;
    call("POST", "/api/cells/check", NULL, true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"car_asleep\"") != NULL);
    CN_ASSERT_EQ(g_job_n, n);
    WEB.env = env_car_awake();
    WEB.on_job = NULL;
    T += 2000u;
    call("POST", "/api/cells/check", NULL, true);                          /* no glue: an honest answer, no crash */
    CN_ASSERT(strstr(RS.body, "\"why\":\"no_poller\"") != NULL);
}

/* POST /api/dtc?ecu=: only 0, 1, 2 (the three ECUs of the app); anything else is 400 and nothing is forwarded */
static void t_ev_dtc_route_takes_only_the_three_ecus(void)
{
    web_open();
    call("PUT", "/api/dtc", "ecu=0", true);
    CN_ASSERT_EQ(RS.status, 405);
    call("POST", "/api/dtc", "ecu=0", false);
    CN_ASSERT_EQ(RS.status, 401);
    CN_ASSERT_EQ(g_job_n, 0);
    for (uint8_t e = 0; e < 3u; e++) {
        char q[16];
        (void)snprintf(q, sizeof q, "ecu=%u", (unsigned)e);
        T += 5000u;
        call("POST", "/api/dtc", q, true);
        CN_ASSERT_EQ(RS.status, 200);
        CN_ASSERT(strstr(RS.body, "{\"ok\":true}") != NULL);
        CN_ASSERT_EQ(g_job_kind, CN_WEB_JOB_DTC);
        CN_ASSERT_EQ(g_job_ecu, e);
    }
    CN_ASSERT_EQ(g_job_dtc_n, 3);
    const char *bad[] = { "ecu=3", "ecu=4", "ecu=-1", "ecu=0x0", "ecu=", "ecu=00", "ecu=01", "ecu=1%20", "ecu=2;", "ecu=255", "ecu=256", "ecu=a",
                          "ecu=1.0", "ecu=%30", "ecu=99999999999999999999999999999999", "x=1", "" };
    int n0 = g_job_n;
    for (size_t i = 0; i < sizeof bad / sizeof bad[0]; i++) {
        T += 5000u;
        call("POST", "/api/dtc", bad[i], true);
        CN_ASSERT_EQ(RS.status, 400);
    }
    T += 5000u;
    call("POST", "/api/dtc", NULL, true);                                  /* the ECU is not optional */
    CN_ASSERT_EQ(RS.status, 400);
    CN_ASSERT_EQ(g_job_n, n0);
    /* rate limit 5 s, car_asleep and the glue's refusals */
    T += 5000u;
    call("POST", "/api/dtc", "ecu=1", true);
    CN_ASSERT_EQ(RS.status, 200);
    T += 4999u;
    call("POST", "/api/dtc", "ecu=1", true);
    CN_ASSERT_EQ(RS.status, 429);
    CN_ASSERT(strstr(RS.body, "\"why\":\"rate\"") != NULL);
    T += 1u;
    g_job_rc = CN_WEB_JOB_BUSY;
    call("POST", "/api/dtc", "ecu=2", true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"busy\"") != NULL);
    g_job_rc = 0;
    WEB.env = env_dcdc_on();
    n0 = g_job_n;
    call("POST", "/api/dtc", "ecu=2", true);
    CN_ASSERT_EQ(RS.status, 409);
    CN_ASSERT(strstr(RS.body, "\"why\":\"car_asleep\"") != NULL);
    CN_ASSERT_EQ(g_job_n, n0);
    call("POST", "/api/dtc", "ecu=9", true);                               /* validation comes first: a bad ECU is 400 also with the car asleep */
    CN_ASSERT_EQ(RS.status, 400);
}

/* a body on any of the new POST routes is never read: the only inputs are the route and the query word */
static void t_ev_bodies_are_ignored_and_the_window_closed_forwards_nothing(void)
{
    web_open();
    cn_web_req_t r = rq("POST", "/api/dtc");
    r.query = "ecu=1";
    r.token = WEB.win.token;
    r.body = "ecu=2&did=1E3D&raw=22";
    r.body_len = strlen(r.body);
    cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_job_ecu, 1);
    r = rq("POST", "/api/cells/check");
    r.token = WEB.win.token;
    r.body = "ecu=2";
    r.body_len = 5;
    cn_web_handle(&WEB, &r, RB, sizeof RB, T + 3000u, &RS);
    CN_ASSERT_EQ(g_job_cells_n, 1);
    CN_ASSERT_EQ(g_job_ecu, 0);
    cn_webwin_close(&WEB.win, T, CN_WEB_CLOSE_USER);                       /* window closed: nothing is forwarded */
    int n = g_job_n, p = g_poll_n;
    T += 10000u;
    call("POST", "/api/dtc", "ecu=1", true);
    CN_ASSERT(RS.status == 423 || RS.status == 401);
    call("POST", "/api/cells/check", NULL, true);
    CN_ASSERT(RS.status == 423 || RS.status == 401);
    call("POST", "/api/poll", "p=chg", true);
    CN_ASSERT(RS.status == 423 || RS.status == 401);
    CN_ASSERT_EQ(g_job_n, n);
    CN_ASSERT_EQ(g_poll_n, p);
}

/* fuzz: whatever query and method reaches the five routes, the hooks only ever see one of the fixed values */
static void t_ev_fuzz_hooks_only_see_enum_values(void)
{
    web_open();
    static const char *const paths[] = { "/api/poll", "/api/poll/stop", "/api/cells/check", "/api/dtc", "/api/cells", "/api/dtc/x", "/api/cells/", "/api/pol" };
    static const char *const meth[] = { "POST", "GET", "PUT", "POST", "POST" };
    static const char alpha[] = "pecudhgrbn0123456789=&-x%;. ";
    uint32_t x = 99u;
    char q[48];
    for (unsigned it = 0; it < 6000u; it++) {
        x = x * 1664525u + 1013904223u;
        size_t ql = (x >> 8) % 24u;
        for (size_t k = 0; k < ql; k++) {
            x = x * 1664525u + 1013904223u;
            q[k] = alpha[(x >> 16) % (sizeof alpha - 1u)];
        }
        q[ql] = '\0';
        if ((x & 3u) == 0u) {
            (void)snprintf(q, sizeof q, "ecu=%u", (unsigned)((x >> 12) % 6u));
        } else if ((x & 3u) == 1u) {
            (void)snprintf(q, sizeof q, "p=%s", ((x >> 12) & 1u) ? "chg" : "dash");
        }
        cn_web_req_t r = rq(meth[(x >> 20) % 5u], paths[(x >> 24) % 8u]);
        r.query = ((x >> 5) & 7u) == 0u ? NULL : q;
        r.token = WEB.win.token;
        T += 1500u;
        cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
        CN_ASSERT(RS.status == 200 || RS.status == 400 || RS.status == 404 || RS.status == 405 || RS.status == 409 || RS.status == 429);
        if (g_job_n != 0) {
            CN_ASSERT(g_job_kind == CN_WEB_JOB_CELLS || g_job_kind == CN_WEB_JOB_DTC);
            CN_ASSERT(g_job_ecu <= 2u);
        }
        CN_ASSERT(g_poll_n == 0 || g_poll_last <= CN_WEB_POLL_CHG);
    }
    CN_ASSERT(g_job_n > 20 && g_poll_n > 20);
}

/* GET /api/cells: always `count` entries, null for 0xFFFF; state and age */
static void t_ev_cells_json(void)
{
    web_open();
    T = 100000;
    call("GET", "/api/cells", NULL, true);                                 /* nothing read yet */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "\"state\":\"idle\"") != NULL && strstr(RS.body, "\"complete\":false") != NULL && strstr(RS.body, "\"t_ms\":null") != NULL);
    cn_web_cells_t *c = &WEB.in.cells;
    c->state = 2;
    c->source = 1;
    c->count = 108;
    c->attempted = 40;
    c->have = true;
    c->t_ms = 90000;
    for (unsigned i = 0; i < 108u; i++) {
        c->mv[i] = i < 40u ? (uint16_t)(3673u + i % 3u) : 0xFFFFu;
    }
    c->mv[2] = 0xFFFFu;
    WEB.in.now_ms = 94200;
    call("GET", "/api/cells", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "\"state\":\"done\",\"count\":108,\"attempted\":40,\"complete\":false,\"t_ms\":90000,\"age_ms\":10000") != NULL);   /* T = 100000 */
    CN_ASSERT(strstr(RS.body, "\"source\":\"web\",\"mv\":[3673,3674,null,3673") != NULL);
    int commas = 0, nulls = 0;
    for (const char *p = RS.body; *p != '\0'; p++) {
        commas += *p == ',' ? 1 : 0;
    }
    for (const char *p = RS.body; (p = strstr(p, "null")) != NULL; p += 4) {
        nulls++;
    }
    CN_ASSERT_EQ(nulls, 1 + 68);                                           /* 68 = 67 unread + cell 3; the first "null" is not in mv (checked above) */
    CN_ASSERT(commas >= 107);
    CN_ASSERT(strstr(RS.body, "\"mv\":[") != NULL && RS.body[RS.len - 1] == '}' && RS.body[RS.len - 2] == ']');
    c->state = 2;
    c->complete = true;
    c->attempted = 108;
    c->source = 2;
    call("GET", "/api/cells", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"complete\":true") != NULL && strstr(RS.body, "\"source\":\"ble\"") != NULL);
    c->state = 3;
    call("GET", "/api/cells", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"state\":\"failed\"") != NULL);
    CN_ASSERT(RS.len < 1200u);                                             /* about 700 bytes, far inside CN_WEB_RESP_MAX */
    WEB.have_in = false;
    call("GET", "/api/cells", NULL, true);
    CN_ASSERT_EQ(RS.status, 503);
    call("POST", "/api/cells", NULL, true);
    CN_ASSERT_EQ(RS.status, 405);                                          /* GET only */
}

/* GET /api/dtc: 0, 1 and 31 records; failed with the NRC or without an answer */
static void t_ev_dtc_json(void)
{
    web_open();
    T = 100000;
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "\"state\":\"idle\"") != NULL && strstr(RS.body, "\"age_ms\":null") != NULL && strstr(RS.body, "\"codes\":[]") != NULL);
    cn_web_dtc_t *d = &WEB.in.dtc;
    d->state = 2;
    d->ecu = 0;
    d->source = 1;
    d->t_ms = 98500;
    d->n = 0;
    WEB.in.now_ms = 98500;
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"state\":\"done\",\"ecu\":0,\"ecu_name\":\"Battery\",\"source\":\"web\",\"age_ms\":1500,\"nrc\":0,\"codes\":[]") != NULL);
    d->n = 1;
    d->rec[0] = 0x0A; d->rec[1] = 0x7F; d->rec[2] = 0x00; d->rec[3] = 0x08;
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT(strstr(RS.body, "{\"code\":\"P0A7F00\",\"raw\":\"0A7F00\",\"status\":8,\"active\":false,\"pending\":false,\"confirmed\":true,\"warning\":false,\"since_clear\":false}") != NULL);
    d->n = (uint8_t)CN_WEB_DTC_MAX;
    d->ecu = 2;
    for (unsigned i = 0; i < CN_WEB_DTC_MAX; i++) {
        d->rec[4u * i] = (uint8_t)(0x40u * (i % 4u) + i);                  /* P, C, B, U */
        d->rec[4u * i + 1u] = (uint8_t)(0x10u + i);
        d->rec[4u * i + 2u] = 0x01;
        d->rec[4u * i + 3u] = (uint8_t)(i & 1u ? 0x04 : 0x0C);
    }
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "\"ecu_name\":\"Gateway\"") != NULL && strstr(RS.body, "\"code\":\"P0010") != NULL && strstr(RS.body, "\"code\":\"C0111") != NULL);
    CN_ASSERT(strstr(RS.body, "\"pending\":true,\"confirmed\":false") != NULL);
    CN_ASSERT(RS.len < 6500u);                                             /* 31 records with the decoded status fit in the 9216-byte response buffer */
    int objs = 0;
    for (const char *p = RS.body; (p = strstr(p, "\"raw\"")) != NULL; p += 5) {
        objs++;
    }
    CN_ASSERT_EQ(objs, 31);
    d->state = 3;
    d->nrc = 0;
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"state\":\"failed\"") != NULL && strstr(RS.body, "\"nrc\":0,\"codes\":[]") != NULL);
    d->nrc = 0x31;
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"nrc\":49,\"codes\":[]") != NULL);
    d->state = 1;
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"state\":\"running\"") != NULL && strstr(RS.body, "\"age_ms\":null") != NULL);
}

/* 2026-12-10i: the list is cut at 31 records: count / total / more are in the answer; the restart diagnosis (reset_raw, sleep_why) is in the status */
static void t_ev_dtc_more_and_status_restart_diagnosis(void)
{
    web_open();
    T = 100000;
    cn_web_dtc_t *d = &WEB.in.dtc;
    d->state = 2;
    d->ecu = 2;
    d->source = 1;
    d->t_ms = 99000;
    d->n = (uint8_t)CN_WEB_DTC_MAX;
    d->more = true;
    d->total = 50;
    WEB.in.now_ms = 99000;
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT(strstr(RS.body, "],\"count\":31,\"total\":50,\"more\":true,\"active_count\":0}") != NULL);
    d->n = 0;
    d->more = false;
    d->total = 0;
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"codes\":[],\"count\":0,\"total\":0,\"more\":false,\"active_count\":0}") != NULL);
    d->state = 3;
    d->more = true;                                                        /* only a finished read can be "more" */
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"more\":false,\"active_count\":0}") != NULL);
    WEB.in.reset_reason = 0;
    WEB.in.wake_cause = 2;
    WEB.in.reset_raw = 5;
    WEB.in.sleep_why = 0x39AC1505u;
    call("GET", "/api/status", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "\"reset_reason\":0,\"wake_cause\":2,\"reset_raw\":5,\"sleep_why\":967578885,\"mock\":") != NULL);
}

/* 2026-12-10j: the status byte decoded (ISO 14229-1), active codes first (stable), the Car Scanner gateway list (27 records, 6 active, 2 history-only) */
static const uint8_t k_cs_gateway_records_w[108] = { 0x10, 0x02, 0xA2, 0x2C, 0x26, 0x30, 0xBA, 0x20, 0x80, 0x23, 0x01, 0x2C, 0x80, 0x23, 0x03, 0x24, 0x81, 0x45, 0x06, 0x2E, 0x82, 0x51, 0x01, 0x2C, 0x71, 0xF2, 0x01, 0x2F, 0x71, 0xF2, 0x02, 0x2F, 0x81, 0x91, 0x02, 0x2F, 0x8F, 0x01, 0x0A, 0x2E, 0x82, 0x91, 0x01, 0x24, 0x82, 0x93, 0x02, 0x24, 0x10, 0x01, 0x54, 0x24, 0x04, 0x13, 0x18, 0x24, 0x26, 0x10, 0x69, 0x28, 0x81, 0xF1, 0x06, 0x64, 0x81, 0xF1, 0x18, 0x6C, 0x81, 0xF3, 0x02, 0x64, 0x81, 0xF3, 0x0A, 0x6C, 0x22, 0x40, 0x73, 0x20, 0x81, 0xF0, 0x56, 0x6C, 0x71, 0xF2, 0x06, 0x2F, 0x71, 0xF2, 0x04, 0x2F, 0x26, 0x21, 0x08, 0x28, 0x81, 0xF5, 0x09, 0x64, 0x81, 0xF5, 0x05, 0x6C, 0x80, 0x27, 0x22, 0x2F };
static void t_ev_dtc_status_decoded_active_first(void)
{
    web_open();
    T = 100000;
    cn_web_dtc_t *d = &WEB.in.dtc;
    memset(d, 0, sizeof *d);
    d->state = 2; d->ecu = 2; d->source = 1; d->t_ms = 99000; WEB.in.now_ms = 99000;
    d->n = 27; d->total = 27;
    memcpy(d->rec, k_cs_gateway_records_w, sizeof k_cs_gateway_records_w);
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, ",\"count\":27,\"total\":27,\"more\":false,\"active_count\":6}") != NULL);
    /* the first code in the list is the first ACTIVE one (71F201 = C31F201, status 0x2F), not the first record (1002A2) */
    CN_ASSERT(strstr(RS.body, "\"codes\":[{\"code\":\"C31F201\",\"raw\":\"71F201\",\"status\":47,\"active\":true,\"pending\":true,\"confirmed\":true,\"warning\":false,\"since_clear\":true}") != NULL);
    const char *a1 = strstr(RS.body, "C31F201"), *a2 = strstr(RS.body, "C31F202"), *a3 = strstr(RS.body, "B019102"), *a4 = strstr(RS.body, "C31F206"), *a5 = strstr(RS.body, "C31F204"),
               *a6 = strstr(RS.body, "B002722"), *s1 = strstr(RS.body, "\"code\":\"P1002A2");
    CN_ASSERT(a1 != NULL && a2 > a1 && a3 > a2 && a4 > a3 && a5 > a4 && a6 > a5);      /* stable among the active ones: record order */
    CN_ASSERT(s1 != NULL && s1 > a6);                                                    /* the stored group follows */
    CN_ASSERT(strstr(RS.body, "\"code\":\"B0F010A\",\"raw\":\"8F010A\",\"status\":46,\"active\":false,\"pending\":true,\"confirmed\":true,\"warning\":false,\"since_clear\":true") != NULL);
    CN_ASSERT(strstr(RS.body, "\"status\":32,\"active\":false,\"pending\":false,\"confirmed\":false,\"warning\":false,\"since_clear\":true") != NULL);   /* history 0x20 */
    CN_ASSERT(strstr(RS.body, "\"status\":100,\"active\":false,\"pending\":true,\"confirmed\":false,\"warning\":false,\"since_clear\":true") != NULL);        /* 0x64 */
    int objs = 0, act = 0;
    for (const char *p = RS.body; (p = strstr(p, "\"raw\"")) != NULL; p += 5) {
        objs++;
    }
    for (const char *p = RS.body; (p = strstr(p, "\"active\":true")) != NULL; p += 5) {
        act++;
    }
    CN_ASSERT_EQ(objs, 27);
    CN_ASSERT_EQ(act, 6);
    d->n = 1; d->total = 1;                                                              /* bit 7 (warning indicator) and bit 0 */
    d->rec[0] = 0x0A; d->rec[1] = 0x7F; d->rec[2] = 0x00; d->rec[3] = 0xA1;
    call("GET", "/api/dtc", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"status\":161,\"active\":true,\"pending\":false,\"confirmed\":false,\"warning\":true,\"since_clear\":true}") != NULL);
    CN_ASSERT(strstr(cn_web_js, "Active now") != NULL && strstr(cn_web_js, "'Stored'") != NULL);
}

/* /api/values: the running batch and the profile name */
static void t_ev_values_has_profile_and_batch(void)
{
    web_open();
    WEB.in.poll_profile = 3;
    WEB.in.batch_running = true;
    WEB.in.batch_left_ms = 8200;
    call("GET", "/api/values", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "\"profile\":3,\"profile_name\":\"charging\",\"batch\":{\"running\":true,\"left_ms\":8200}") != NULL);
    WEB.in.poll_profile = 0;
    WEB.in.batch_running = false;
    WEB.in.batch_left_ms = 0;
    call("GET", "/api/values", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"profile_name\":\"off\",\"batch\":{\"running\":false,\"left_ms\":0}") != NULL);
    WEB.in.poll_profile = 1;
    call("GET", "/api/values", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"profile_name\":\"dashboard\"") != NULL);
    CN_ASSERT(RS.len < CN_WEB_RESP_MAX - 1500u);
}

/* the page: Start / Stop buttons, the 2.5 s loop, the state text; the only request it can cause is the poll POST */
static void t_page_poll_buttons(void)
{
    CN_ASSERT(strstr(cn_web_html, "id='ps'") != NULL && strstr(cn_web_html, "id='pt'") != NULL && strstr(cn_web_html, "id='pst'") != NULL);
    CN_ASSERT(strstr(cn_web_html, ">Start<") != NULL && strstr(cn_web_html, ">Stop<") != NULL);
    CN_ASSERT(strstr(cn_web_html, "only while a batch runs") != NULL);        /* data come from the car only while the batch runs */
    CN_ASSERT(strstr(cn_web_js, "'/api/poll'") != NULL && strstr(cn_web_js, "'/api/poll/stop'") != NULL);
    CN_ASSERT(strstr(cn_web_js, "setTimeout(ptick,2500)") != NULL);
    CN_ASSERT(strstr(cn_web_js, "polling every 2.5 s") != NULL && strstr(cn_web_js, "'stopped'") != NULL);
    /* idle banner: no "NO DATA" text while the bus is simply not read (link codes 0,1,2,3,6); real faults and the stale snapshot stay red */
    CN_ASSERT(strstr(cn_web_js, "[0,1,2,3,6].indexOf(j.bus.link_code)>=0") != NULL);
    CN_ASSERT(strstr(cn_web_js, "indexOf('adapter snapshot')!=0") != NULL);
    CN_ASSERT(strstr(cn_web_js, "'NO DATA - '+j.bus.note") != NULL);          /* the red text for the real faults is still there */
    CN_ASSERT(strstr(cn_web_js, "c.hidden=!c.textContent") != NULL);          /* empty banner is hidden */
    CN_ASSERT(strstr(cn_web_js, "'pagehide'") != NULL);                       /* closing the page stops it */
    CN_ASSERT(strstr(cn_web_js, "'visibilitychange'") != NULL && strstr(cn_web_js, "if(document.hidden)pend()") != NULL);   /* 10p: a hidden page stops it */
    CN_ASSERT(strstr(cn_web_js, "if(document.hidden){pend();return}if(!pon)return;pq(true)") != NULL);                       /* 10p: the loop never posts while hidden */
    CN_ASSERT(strstr(cn_web_js, "setInterval") == NULL);                      /* no timer outlives the loop's own on / off flag */
    CN_ASSERT(strstr(cn_web_js, "boot();") != NULL && strstr(cn_web_js, "/api/values") != NULL);   /* values refresh unchanged */
    CN_ASSERT(strstr(cn_web_html, "never starts") == NULL);
    /* the page's POST routes: the old ones, the two poll routes (?p=chg only on Charge), the cell check and the fault-code read (2026-12-10h); no route can carry a transmit request */
    const char *p = cn_web_js;
    while ((p = strstr(p, "'/api/")) != NULL) {
        CN_ASSERT(strncmp(p, "'/api/poll", 10) == 0 || strncmp(p, "'/api/status", 12) == 0 || strncmp(p, "'/api/values", 12) == 0 ||
                  strncmp(p, "'/api/log", 9) == 0 || strncmp(p, "'/api/close", 11) == 0 || strncmp(p, "'/api/ota/", 10) == 0 ||
                  strncmp(p, "'/api/wifi/psk", 14) == 0 || strncmp(p, "'/api/bond/release", 18) == 0 || strncmp(p, "'/api/cells", 11) == 0 || strncmp(p, "'/api/dtc", 9) == 0 || strncmp(p, "'/api/job/cancel", 16) == 0);
        p += 6;
    }
    for (const char *w = cn_web_js; (w = strstr(w, "/api/")) != NULL; w += 5) {   /* no CAN / diag / raw frame route exists in the page */
        CN_ASSERT(strncmp(w, "/api/can", 8) != 0 && strncmp(w, "/api/diag", 9) != 0 && strncmp(w, "/api/tx", 7) != 0);
        CN_ASSERT(strncmp(w, "/api/dtc", 8) != 0 || w[8] == '?' || w[8] == '\'');            /* /api/dtc is only asked for as /api/dtc?ecu=N or the plain GET */
    }
    CN_ASSERT(strstr(cn_web_js, "'/api/cells/check'") != NULL && strstr(cn_web_js, "'/api/dtc?ecu='") != NULL && strstr(cn_web_js, "?p=chg") != NULL);
    CN_ASSERT(strstr(cn_web_html, "id='ck'") != NULL && strstr(cn_web_html, ">Check<") != NULL && strstr(cn_web_html, "id='d0'") != NULL);
    CN_ASSERT(strstr(cn_web_html, "id='t_ch'") != NULL && strstr(cn_web_html, "id='t_ba'") != NULL && strstr(cn_web_html, ">Charge<") != NULL);
    CN_ASSERT(strstr(cn_web_js, "'Checking '") != NULL && strstr(cn_web_js, "Not checked yet") != NULL && strstr(cn_web_js, "Car not ready") != NULL);
    CN_ASSERT(strstr(cn_web_js, "Math.max(0,2100-") != NULL && strstr(cn_web_js, "ck.n>=12") != NULL && strstr(cn_web_js, "150000") != NULL);   /* the app's loop: 2.1 s between requests, 12 chunks, 150 s */
    CN_ASSERT(strstr(cn_web_js, "Battery limit") != NULL && strstr(cn_web_js, "Cable") != NULL && strstr(cn_web_js, "no fault codes") != NULL);
    CN_ASSERT(strstr(cn_web_html, "style=") == NULL);                                         /* CSP: no inline style (the cell colours are classes) */
    CN_ASSERT(strstr(cn_web_js, "press Start") != NULL && strstr(cn_web_js, "Not charging") != NULL && strstr(cn_web_js, "Press Check") != NULL);
}

/* 2026-12-10k (tab audit): no tile whose signal has no source on the real car; the More values block is a fixed list of three diagnostics */
static void t_page_has_no_dead_tiles(void)
{
    char b[CN_WEB_RESP_MAX];
    in_init(true);
    CN_ASSERT(cn_web_values_json(&IN, IN.now_ms, b, sizeof b) > 0);
    static const char *const dead[] = { "CHARGE_STATE", "DRIVE_STATE", "CELL_T_MIN", "CELL_T_MAX" };
    for (unsigned i = 0; i < 4u; i++) {
        CN_ASSERT(strstr(cn_web_js, dead[i]) == NULL);
        CN_ASSERT(strstr(b, dead[i]) == NULL);
    }
    CN_ASSERT(strstr(cn_web_js, "'Drive state'") == NULL && strstr(cn_web_js, "'Cell count'") == NULL && strstr(cn_web_js, "Cell voltage min / max / delta") == NULL);
    CN_ASSERT(strstr(cn_web_js, "MV=['HV_VOLTAGE','HV_CURRENT','V12_ADAPTER']") != NULL);
    CN_ASSERT(strstr(cn_web_js, "['Battery temp.',['HV_TEMP_MIN','HV_TEMP_MAX'],0,1]") != NULL && strstr(cn_web_js, "['Charging power',['CHARGE_POWER'],0,1]") != NULL);
    CN_ASSERT(strstr(cn_web_js, "['Charging',['CHARGE_STATE']]") == NULL);
    CN_ASSERT(strstr(b, "\"label\":\"Cell temperature") == NULL && strstr(b, "\"label\":\"Drive state\"") == NULL);
}

/* the exact list and order of /api/values (the contract with the app, tab-contract-2026-12-10.md): the Car tab first, then the rest */
static void t_values_ids_are_the_contract_list(void)
{
    static const unsigned want[34] = { 0x01, 0x02, 0x05, 0x14, 0x06, 0x07, 0x0D, 0x0E, 0x11, 0x12, 0x10, 0x15, 0x08, 0x09, 0x0A, 0x03, 0x04, 0x0F, 0x16, 0x17, 0x19, 0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26 };
    char b[CN_WEB_RESP_MAX];
    in_init(true);
    CN_ASSERT(cn_web_values_json(&IN, IN.now_ms, b, sizeof b) > 0);
    unsigned n = 0;
    for (const char *p = strstr(b, "{\"id\":"); p != NULL; p = strstr(p + 1, "{\"id\":")) {
        CN_ASSERT(n < 34u);
        CN_ASSERT_EQ((unsigned)strtoul(p + 6, NULL, 10), want[n]);
        n++;
    }
    CN_ASSERT_EQ(n, 34u);
    CN_ASSERT(strstr(b, "\"name\":\"HV_POWER\"") < strstr(b, "\"name\":\"CHARGE_POWER\"") && strstr(b, "\"name\":\"CHARGE_POWER\"") < strstr(b, "\"name\":\"HV_TEMP_MIN\""));
    CN_ASSERT_EQ(count_sub(b, "\"dash\":true"), 12);
}

/* ================================================================ upload through the real cn_ota (fake flash) */

#define MAXPKG 12000u
static uint8_t PK[MAXPKG];
static size_t PKN;
static cn_ota_key_t KEYS[2];

static size_t load_hex(const char *name, uint8_t *out, size_t max)
{
    char path[512];
    (void)snprintf(path, sizeof path, "%s/%s", CN_OTA_VEC_DIR, name);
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
        for (size_t i = 0; line[i] != '\0' && line[i + 1u] != '\0' && line[i] != '\n' && line[i] != '\r'; i += 2) {
            unsigned v;
            if (sscanf(&line[i], "%2x", &v) != 1 || n >= max) {
                (void)fclose(f);
                return 0;
            }
            out[n++] = (uint8_t)v;
        }
    }
    (void)fclose(f);
    return n;
}

static bool load_pkg(const char *name)
{
    PKN = load_hex(name, PK, sizeof PK);
    return PKN > CN_OTA_HDR_LEN + CN_OTA_SIG_LEN;
}

static void load_keys(void)
{
    uint8_t b[66];
    CN_ASSERT_EQ(load_hex("testkeys.hex", b, sizeof b), 66);
    KEYS[0].key_id = b[0];
    memcpy(KEYS[0].pub, &b[1], 32);
    KEYS[1].key_id = b[33];
    memcpy(KEYS[1].pub, &b[34], 32);
}

/* the web body: header | signature | image (the .cnota file has the signature last) */
static size_t web_body(uint8_t *out)
{
    size_t il = PKN - CN_OTA_HDR_LEN - CN_OTA_SIG_LEN;
    memcpy(out, PK, CN_OTA_HDR_LEN);
    memcpy(&out[CN_OTA_HDR_LEN], &PK[PKN - CN_OTA_SIG_LEN], CN_OTA_SIG_LEN);
    memcpy(&out[CN_WEB_UP_PREFIX], &PK[CN_OTA_HDR_LEN], il);
    return CN_WEB_UP_PREFIX + il;
}

static struct { int begin, write, finish, activate, abort; uint8_t img[MAXPKG]; uint32_t len; } F;
static int ff_begin(void *c, uint32_t n) { (void)c; (void)n; F.begin++; F.len = 0; return 0; }
static int ff_write(void *c, uint32_t off, const uint8_t *d, size_t n)
{
    (void)c;
    F.write++;
    if (off != F.len || off + n > sizeof F.img) {
        return -1;
    }
    memcpy(&F.img[off], d, n);
    F.len += (uint32_t)n;
    return 0;
}
static int ff_finish(void *c) { (void)c; F.finish++; return 0; }
static int ff_activate(void *c) { (void)c; F.activate++; return 0; }
static void ff_abort(void *c) { (void)c; F.abort++; }

static cn_ota_t O;
static cn_ota_env_t OE;
static cn_web_up_t U;
static uint32_t UT;
static uint16_t g_mtu = 247;
static int g_data_refuse;                      /* queue-full simulation: the next N data posts return 1 */
static int g_ctl_refuse;
static int n_resp;

static void up_notify(void *c, const uint8_t *b, size_t n)
{
    (void)c;
    cn_web_up_on_notify(&U, b, n, UT);        /* what ota_web_on_notify + the handler do on target */
    n_resp++;
}
static int io_ctl(void *c, const uint8_t *b, size_t n)
{
    (void)c;
    if (g_ctl_refuse > 0) {
        g_ctl_refuse--;
        return 1;
    }
    cn_ota_on_control(&O, b, n, &OE, g_mtu, UT);     /* the same entry the OTA task uses for a BLE write */
    return 0;
}
static int io_data(void *c, const uint8_t *b, size_t n)
{
    (void)c;
    if (g_data_refuse > 0) {
        g_data_refuse--;
        return 1;
    }
    cn_ota_on_data(&O, b, n, &OE, UT);
    return 0;
}

/* a device with the test keys at `running` version; mock flag follows the package */
static void ota_setup(const cn_ota_key_t *keys, uint32_t running, uint32_t min)
{
    memset(&F, 0, sizeof F);
    cn_ota_cfg_t c;
    memset(&c, 0, sizeof c);
    c.keys = keys;
    c.board_id = CN_OTA_BOARD_WICAN_S3_V300;
    c.running_version = running;
    c.min_version = min;
    c.mock_build = PKN > 28u && (PK[24] & CN_OTA_FLAG_MOCK) != 0u;
    c.flash.begin = ff_begin;
    c.flash.write = ff_write;
    c.flash.finish = ff_finish;
    c.flash.activate = ff_activate;
    c.flash.abort = ff_abort;
    c.notify = up_notify;
    cn_ota_init(&O, &c);
    OE = env_quiet();
    UT = 1000;
    g_data_refuse = 0;
    g_ctl_refuse = 0;
    g_mtu = 247;
    n_resp = 0;
    cn_ota_open_window(&O, UT, CN_OTA_WINDOW_MS);
}

/* drives the handler loop: feeds `n` body bytes in `piece` sized reads, pumps while waiting */
static cn_up_state_t upload(const uint8_t *body, size_t n, size_t piece, uint32_t clen)
{
    cn_web_up_io_t io = { NULL, io_ctl, io_data };
    memset(&U, 0, sizeof U);
    uint16_t e = cn_web_up_start(&U, &io, true, clen, UT);
    if (e != 0u) {
        return CN_UP_FAIL;
    }
    size_t off = 0;
    int guard = 0;
    while (off < n && guard++ < 100000) {
        size_t chunk = n - off < piece ? n - off : piece;
        size_t used = 0;
        cn_up_state_t s = cn_web_up_feed(&U, &body[off], chunk, &used, UT);
        off += used;
        UT += 1;
        if (s == CN_UP_FAIL || s == CN_UP_DONE) {
            return s;
        }
        if (used == 0u) {
            cn_web_up_tick(&U, UT);               /* retry queued sends, check timeouts */
            cn_ota_tick(&O, &OE, UT);
        }
    }
    for (int i = 0; i < 1000 && (U.st == CN_UP_FINISH_WAIT || U.st == CN_UP_SEND || U.st == CN_UP_BEGIN_WAIT); i++) {
        size_t used = 0;
        (void)cn_web_up_feed(&U, body, 0, &used, UT);
        cn_web_up_tick(&U, UT);
        UT += 1;
    }
    return U.st;
}

static void t_up_signed_ok(void)
{
    uint8_t body[MAXPKG];
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    load_keys();
    size_t n = web_body(body);
    size_t il = PKN - CN_OTA_HDR_LEN - CN_OTA_SIG_LEN;
    static const size_t pieces[] = { 1460, 7, 4096, 192, 193 };
    for (size_t k = 0; k < sizeof pieces / sizeof pieces[0]; k++) {
        ota_setup(KEYS, 1, 0);
        CN_ASSERT_EQ(upload(body, n, pieces[k], (uint32_t)n), CN_UP_DONE);
        CN_ASSERT_EQ(U.err, 0);
        CN_ASSERT_EQ(F.activate, 1);                                          /* activated once, by cn_ota's FINISH */
        CN_ASSERT_EQ(F.begin, 1);
        CN_ASSERT_EQ(F.len, il);
        CN_ASSERT(memcmp(F.img, &PK[CN_OTA_HDR_LEN], il) == 0);               /* the image is bit-exact in the slot */
        CN_ASSERT_EQ(O.state, CN_OTA_ST_READY);
        CN_ASSERT_EQ(cn_web_up_http(&U), 200);
        char j[200];
        CN_ASSERT(cn_web_up_json(&U, j, sizeof j) > 0 && strstr(j, "\"ok\":true") != NULL);
    }
    /* the REBOOT of the dispatcher reaches the same cn_ota: accepted in READY with the window open and the car quiet */
    uint8_t op = CN_OTA_OP_REBOOT;
    cn_ota_on_control(&O, &op, 1, &OE, g_mtu, UT);
    CN_ASSERT(cn_ota_reboot_due(&O, &OE, UT + CN_OTA_REBOOT_DELAY_MS));
    /* a small ATT-MTU worth of chunk (MTU 196 -> chunk_max 183) works the same */
    ota_setup(KEYS, 1, 0);
    g_mtu = 196;
    CN_ASSERT_EQ(upload(body, n, 1000, (uint32_t)n), CN_UP_DONE);
    CN_ASSERT_EQ(U.chunk_max, 183);
    CN_ASSERT_EQ(F.activate, 1);
}

static void t_up_refusals(void)
{
    uint8_t body[MAXPKG];
    load_keys();
    /* unsigned: an all-zero signature, refused at BEGIN before anything is erased or written */
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    size_t n = web_body(body);
    memset(&body[CN_OTA_HDR_LEN], 0, CN_OTA_SIG_LEN);
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_SIGNATURE);
    CN_ASSERT_EQ(F.begin, 0);
    CN_ASSERT_EQ(F.write, 0);
    CN_ASSERT_EQ(F.activate, 0);
    CN_ASSERT_EQ(cn_web_up_http(&U), 422);
    CN_ASSERT_EQ(U.sent, 0);                                                  /* no image byte was even sent */
    /* one flipped signature bit */
    n = web_body(body);
    body[CN_OTA_HDR_LEN + 5] ^= 0x01;
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_SIGNATURE);
    CN_ASSERT_EQ(F.begin, 0);
    /* an image signed by a key this device does not have (foreign) */
    n = web_body(body);
    cn_ota_key_t other[2];
    memset(other, 0, sizeof other);
    other[0] = KEYS[0];                                                        /* the package says key 0xF2 */
    ota_setup(other, 1, 0);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_KEY_UNKNOWN);
    CN_ASSERT_EQ(F.begin, 0);
    /* the right key id with the wrong key bytes */
    other[0].key_id = 0xF2;
    memcpy(other[0].pub, KEYS[0].pub, 32);
    ota_setup(other, 1, 0);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_SIGNATURE);
    /* a validly signed image with the TX-enabled flag */
    CN_ASSERT(load_pkg("tx_v9.hex"));
    n = web_body(body);
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_TX_ENABLED);
    CN_ASSERT_EQ(F.begin, 0);
    /* header fine, fw-info says TX_BUILT: refused at FINISH, never activated */
    CN_ASSERT(load_pkg("fwi_txbuilt_v6.hex"));
    n = web_body(body);
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_FWINFO);
    CN_ASSERT_EQ(F.activate, 0);
    CN_ASSERT(F.abort >= 1);
    /* downgrade / not newer (anti-rollback) */
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    n = web_body(body);
    ota_setup(KEYS, 7, 0);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_DOWNGRADE);
    ota_setup(KEYS, 1, 9);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_DOWNGRADE);
    CN_ASSERT_EQ(F.begin, 0);
    /* mock / real build mismatch */
    ota_setup(KEYS, 1, 0);
    O.cfg.mock_build = !O.cfg.mock_build;
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_MOCK_MISMATCH);
    /* the board is not this one */
    ota_setup(KEYS, 1, 0);
    O.cfg.board_id = CN_OTA_BOARD_WICAN_PRO_S3;
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_HDR_BOARD);
    /* window closed (not opened): the same code as BLE */
    ota_setup(KEYS, 1, 0);
    cn_ota_close_window(&O, CN_OTA_ERR_WINDOW_CLOSED);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_WINDOW_CLOSED);
    CN_ASSERT_EQ(cn_web_up_http(&U), 409);
    /* not a CarNav package at all */
    n = web_body(body);
    memset(body, 'X', 8);
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_HDR_MAGIC);
    CN_ASSERT_EQ(F.begin, 0);
}

static void t_up_limits(void)
{
    uint8_t body[MAXPKG];
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    load_keys();
    size_t n = web_body(body);
    cn_web_up_io_t io = { NULL, io_ctl, io_data };
    cn_web_up_t u;
    CN_ASSERT_EQ(cn_web_up_start(&u, &io, false, 1000, 0), CN_UP_E_LENGTH);                       /* no Content-Length */
    CN_ASSERT_EQ(cn_web_up_start(&u, &io, true, CN_WEB_UP_MAX + 1u, 0), CN_UP_E_TOOBIG);          /* above slot + 192 */
    CN_ASSERT_EQ(cn_web_up_start(&u, &io, true, CN_WEB_UP_MAX, 0), 0);
    CN_ASSERT_EQ(cn_web_up_start(&u, &io, true, 100, 0), CN_UP_E_LENGTH);
    CN_ASSERT_EQ(cn_web_up_start(&u, &io, true, CN_WEB_UP_PREFIX + CN_OTA_IMAGE_MIN - 1u, 0), CN_UP_E_LENGTH);
    /* Content-Length longer / shorter than the header's image_len: refused before BEGIN, nothing reaches cn_ota */
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n + 1u), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_UP_E_LENGTH);
    CN_ASSERT_EQ(n_resp, 0);
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n - 1u), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_UP_E_LENGTH);
    CN_ASSERT_EQ(n_resp, 0);
    CN_ASSERT_EQ(F.begin, 0);
    /* header image_len beyond one slot: Content-Length matches but cn_ota refuses 0x0113 */
    uint8_t big[CN_WEB_UP_PREFIX + 64];
    memcpy(big, body, CN_WEB_UP_PREFIX);
    big[20] = 1; big[21] = 0; big[22] = 0x10; big[23] = 0;                      /* 0x100001 */
    memset(&big[CN_WEB_UP_PREFIX], 0, 64);
    /* (Content-Length would then be 1 MB + 193: above the limit, refused 413 before any read) */
    CN_ASSERT_EQ(cn_web_up_start(&u, &io, true, CN_WEB_UP_PREFIX + 0x100001u, 0), CN_UP_E_TOOBIG);
    /* the HTTP gate */
    web_open();
    cn_web_req_t r = rq("PUT", "/api/ota/upload");
    r.token = WEB.win.token;
    r.ctype = "application/octet-stream";
    r.has_clen = true;
    r.clen = 5000;
    CN_ASSERT(cn_web_is_upload(&r));
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 0);
    r.ctype = "multipart/form-data; boundary=x";
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 415);
    r.ctype = "application/octet-stream";
    r.has_clen = false;
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 411);
    r.has_clen = true;
    r.clen = CN_WEB_UP_MAX + 1u;
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 413);
    r.clen = 10;
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 400);
    r.clen = 5000;
    r.token = NULL;
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 401);
    r.token = "wrong";
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 403);
    r.token = WEB.win.token;
    r.origin = "http://evil.example";
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 403);                        /* cross-site upload */
    r.origin = NULL;
    r.method = "POST";
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 405);
    r.method = "PUT";
    r.path = "/api/ota/other";
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 405);
    r.path = "/api/ota/upload";
    cn_webwin_close(&WEB.win, T, CN_WEB_CLOSE_USER);
    CN_ASSERT_EQ(cn_web_upload_check(&WEB, &r, T), 423);                        /* window closing: no new upload */
}

static void t_up_midway_aborts(void)
{
    uint8_t body[MAXPKG];
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    load_keys();
    size_t n = web_body(body);
    cn_web_up_io_t io = { NULL, io_ctl, io_data };
    /* bus becomes active mid-upload: cn_ota ends the session, the web side reports the code, nothing is activated */
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(cn_web_up_start(&U, &io, true, (uint32_t)n, UT), 0);
    size_t used = 0;
    (void)cn_web_up_feed(&U, body, 192 + 1500, &used, UT);
    CN_ASSERT_EQ(U.st, CN_UP_SEND);
    OE.polling = true;                                                          /* the adapter itself starts transmitting */
    cn_ota_tick(&O, &OE, UT + 100u);                                            /* the 100 ms OTA tick sees it */
    CN_ASSERT_EQ(U.st, CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_BUS_ACTIVE);
    CN_ASSERT_EQ(F.activate, 0);
    CN_ASSERT(!O.window_open);
    CN_ASSERT_EQ(cn_web_up_http(&U), 409);
    /* 2026-12-04: ignition on (V12 running, car awake, traffic) does NOT end the upload */
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(cn_web_up_start(&U, &io, true, (uint32_t)n, UT), 0);
    (void)cn_web_up_feed(&U, body, 192 + 1500, &used, UT);
    OE.v12_mv = 13500; OE.car_awake = true; OE.core_asleep = false; OE.bus_rate_1s = 400; OE.bus_quiet_ms = 0;
    cn_ota_tick(&O, &OE, UT + 100u);
    CN_ASSERT_EQ(U.st, CN_UP_SEND);
    CN_ASSERT(O.window_open);
    CN_ASSERT_EQ(F.activate, 0);
    /* V12 sagging below 12.0 V does */
    OE.v12_mv = 11990;
    cn_ota_tick(&O, &OE, UT + 200u);
    CN_ASSERT_EQ(U.st, CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_V12_LOW);
    CN_ASSERT_EQ(F.activate, 0);
    /* the OTA window closes (or expires) */
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(cn_web_up_start(&U, &io, true, (uint32_t)n, UT), 0);
    (void)cn_web_up_feed(&U, body, 192 + 1500, &used, UT);
    cn_ota_close_window(&O, CN_OTA_ERR_WINDOW_CLOSED);
    CN_ASSERT_EQ(U.st, CN_UP_FAIL);
    CN_ASSERT_EQ(F.activate, 0);
    /* the connection drops / stalls: idle 60 s ends it and ABORTs the session in cn_ota */
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(cn_web_up_start(&U, &io, true, (uint32_t)n, UT), 0);
    (void)cn_web_up_feed(&U, body, 192 + 1500, &used, UT);
    CN_ASSERT_EQ(U.st, CN_UP_SEND);
    cn_web_up_tick(&U, UT + CN_WEB_UP_IDLE_MS - 1u);
    CN_ASSERT_EQ(U.st, CN_UP_SEND);
    cn_web_up_tick(&U, UT + CN_WEB_UP_IDLE_MS);
    CN_ASSERT_EQ(U.st, CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_TIMEOUT_IDLE);
    CN_ASSERT(!cn_ota_session_active(&O));
    CN_ASSERT_EQ(F.activate, 0);
    CN_ASSERT_EQ(cn_web_up_http(&U), 408);
    /* total time limit */
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(cn_web_up_start(&U, &io, true, (uint32_t)n, UT), 0);
    (void)cn_web_up_feed(&U, body, 192 + 100, &used, UT);
    for (uint32_t t = UT; t < UT + CN_WEB_UP_TOTAL_MS; t += 30000u) {
        U.last_ms = t;                                                          /* progress keeps arriving, but not forever */
        cn_web_up_tick(&U, t);
    }
    U.last_ms = UT + CN_WEB_UP_TOTAL_MS - 1u;
    cn_web_up_tick(&U, UT + CN_WEB_UP_TOTAL_MS);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_TIMEOUT_TOTAL);
    /* the page aborts (connection closed by the client) */
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(cn_web_up_start(&U, &io, true, (uint32_t)n, UT), 0);
    (void)cn_web_up_feed(&U, body, 192 + 500, &used, UT);
    cn_web_up_abort(&U, CN_OTA_ERR_ABORTED);
    CN_ASSERT(!cn_ota_session_active(&O));
    CN_ASSERT_EQ(F.activate, 0);
    /* FINISH refused by cn_ota's commit interlock (the adapter started polling after the last chunk): never activated, dropped */
    ota_setup(KEYS, 1, 0);
    CN_ASSERT_EQ(cn_web_up_start(&U, &io, true, (uint32_t)n, UT), 0);
    (void)cn_web_up_feed(&U, body, n - 100, &used, UT);                         /* all but the last bytes */
    OE.polling = true;                                                          /* the adapter transmits */
    (void)cn_web_up_feed(&U, &body[n - 100], 100, &used, UT);
    cn_web_up_tick(&U, UT + 1u);
    CN_ASSERT_EQ(U.st, CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_BUS_ACTIVE);
    CN_ASSERT_EQ(F.activate, 0);
}

/* 2026-12-04: the /update upload (the same cn_ota session) is accepted and restarted with the car running: 13..15 V, the core
 * awake, a busy bus; and at 12.06 V (the ID.3 asleep) / exactly 12.0 V; refused below 12.0 V */
static void t_up_accepts_at_running_v12_and_restarts(void)
{
    uint8_t body[MAXPKG];
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    load_keys();
    size_t n = web_body(body);
    static const uint16_t mv[] = { 13000, 13600, 14700, 15000, 12060, 12000 };
    for (size_t k = 0; k < sizeof mv / sizeof mv[0]; k++) {
        ota_setup(KEYS, 1, 0);
        OE.v12_mv = mv[k];
        if (mv[k] >= 13000u) {
            OE.car_awake = true; OE.core_asleep = false; OE.bus_rate_1s = 400; OE.bus_quiet_ms = 0;
        }
        CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_DONE);
        CN_ASSERT_EQ(U.err, 0);
        CN_ASSERT_EQ(F.activate, 1);
        CN_ASSERT_EQ(cn_web_up_http(&U), 200);
        uint8_t op = CN_OTA_OP_REBOOT;
        cn_ota_on_control(&O, &op, 1, &OE, g_mtu, UT);
        CN_ASSERT(O.reboot_due);
        CN_ASSERT(cn_ota_reboot_due(&O, &OE, UT + CN_OTA_REBOOT_DELAY_MS));      /* the restart is executed */
    }
    ota_setup(KEYS, 1, 0);
    OE.v12_mv = 11999;
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_OTA_ERR_V12_LOW);
    CN_ASSERT_EQ(F.activate, 0);
}

static void t_up_session_exclusion(void)
{
    uint8_t body[MAXPKG];
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    load_keys();
    size_t n = web_body(body);
    cn_web_up_io_t io = { NULL, io_ctl, io_data };
    /* a BLE session with ANOTHER package exists: the web BEGIN gets 0x0106 and the BLE session is untouched */
    ota_setup(KEYS, 1, 0);
    uint8_t m[CN_OTA_BEGIN_LEN];
    m[0] = CN_OTA_OP_BEGIN;
    memcpy(&m[1], PK, CN_OTA_HDR_LEN);
    memcpy(&m[1 + CN_OTA_HDR_LEN], &PK[PKN - CN_OTA_SIG_LEN], CN_OTA_SIG_LEN);
    memset(&U, 0, sizeof U);
    cn_ota_on_control(&O, m, sizeof m, &OE, 247, UT);                           /* BLE phone: its notifications also reach U (idle) */
    CN_ASSERT(cn_ota_session_active(&O));
    uint8_t ch[CN_OTA_CHUNK_PREFIX + 100];                                      /* ... and it already sent 100 image bytes */
    memset(ch, 0, 6);
    uint32_t crc = cn_ota_crc32(&PK[CN_OTA_HDR_LEN], 100);
    ch[6] = (uint8_t)crc; ch[7] = (uint8_t)(crc >> 8); ch[8] = (uint8_t)(crc >> 16); ch[9] = (uint8_t)(crc >> 24);
    memcpy(&ch[CN_OTA_CHUNK_PREFIX], &PK[CN_OTA_HDR_LEN], 100);
    cn_ota_on_data(&O, ch, sizeof ch, &OE, UT);
    CN_ASSERT_EQ(O.next_offset, 100);
    uint8_t other[MAXPKG];
    memcpy(other, body, n);
    other[16] ^= 0x01;                                                          /* a different header (version): same 128 bytes else */
    int fl_begin = F.begin;
    CN_ASSERT_EQ(upload(other, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT(U.err == CN_OTA_ERR_BUSY || U.err == CN_OTA_ERR_DOWNGRADE || U.err == CN_OTA_ERR_SIGNATURE || U.err == CN_OTA_ERR_BAD_STATE);
    CN_ASSERT_EQ(F.begin, fl_begin);
    CN_ASSERT(cn_ota_session_active(&O));
    /* the SAME package from the web while a BLE session is paused / running: a resume, never taken over, no ABORT sent */
    int ab = F.abort;
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_FAIL);
    CN_ASSERT_EQ(U.err, CN_UP_E_SESSION);
    CN_ASSERT_EQ(F.abort, ab);
    CN_ASSERT(cn_ota_session_active(&O));
    CN_ASSERT_EQ(cn_web_up_http(&U), 409);
    (void)io;
}

static void t_up_backpressure(void)
{
    uint8_t body[MAXPKG];
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    load_keys();
    size_t n = web_body(body);
    /* the OTA task queue is full for a while: BEGIN, chunks and FINISH are retried, nothing is lost or reordered */
    ota_setup(KEYS, 1, 0);
    g_ctl_refuse = 3;
    g_data_refuse = 50;
    CN_ASSERT_EQ(upload(body, n, 1460, (uint32_t)n), CN_UP_DONE);
    CN_ASSERT_EQ(F.activate, 1);
    CN_ASSERT(memcmp(F.img, &PK[CN_OTA_HDR_LEN], PKN - CN_OTA_HDR_LEN - CN_OTA_SIG_LEN) == 0);
}

/* flow control against a stub that never ACKs: the sender stops at the window and resumes on ACK */
static uint8_t g_stub_chunk_max = 100;
static int g_stub_data;
static cn_web_up_t SU;
static int stub_ctl(void *c, const uint8_t *b, size_t n)
{
    (void)c;
    (void)n;
    if (b[0] == CN_OTA_OP_BEGIN) {
        uint8_t r[CN_OTA_RESP_LEN];
        memset(r, 0, sizeof r);
        r[0] = CN_OTA_N_RESP;
        r[1] = CN_OTA_OP_BEGIN;
        r[4] = CN_OTA_ST_RECEIVING;
        r[12] = g_stub_chunk_max;
        r[14] = (uint8_t)(1000u & 0xFFu);
        r[15] = (uint8_t)(1000u >> 8);
        cn_web_up_on_notify(&SU, r, sizeof r, 0);
    }
    return 0;
}
static int stub_data(void *c, const uint8_t *b, size_t n)
{
    (void)c;
    (void)b;
    (void)n;
    g_stub_data++;
    return 0;
}

static void t_up_window(void)
{
    uint8_t hdr[CN_WEB_UP_PREFIX];
    memset(hdr, 0, sizeof hdr);
    uint32_t il = 5000;
    hdr[20] = (uint8_t)(il & 0xFFu);
    hdr[21] = (uint8_t)(il >> 8);
    static uint8_t img[5000];
    cn_web_up_io_t io = { NULL, stub_ctl, stub_data };
    CN_ASSERT_EQ(cn_web_up_start(&SU, &io, true, CN_WEB_UP_PREFIX + il, 0), 0);
    size_t used = 0;
    (void)cn_web_up_feed(&SU, hdr, sizeof hdr, &used, 0);
    CN_ASSERT_EQ(SU.st, CN_UP_SEND);
    CN_ASSERT_EQ(SU.chunk_max, 100);
    size_t off = 0;
    for (int i = 0; i < 100 && off < sizeof img; i++) {
        (void)cn_web_up_feed(&SU, &img[off], sizeof img - off, &used, 0);
        off += used;
    }
    CN_ASSERT(SU.sent - SU.acked <= 1000u);                                     /* never more than window_bytes unacknowledged */
    CN_ASSERT_EQ(SU.sent, 1000);
    CN_ASSERT(cn_web_up_waiting(&SU));
    uint8_t ack[CN_OTA_ACK_LEN] = { CN_OTA_N_ACK, 2, 0xE8, 0x03, 0, 0, 0, 0 };    /* next_offset 1000 */
    cn_web_up_on_notify(&SU, ack, sizeof ack, 0);
    (void)cn_web_up_feed(&SU, &img[off], sizeof img - off, &used, 0);
    off += used;
    CN_ASSERT_EQ(SU.sent, 2000);
    CN_ASSERT(SU.acked == 1000u);
    /* an ACK beyond what was sent is ignored */
    uint8_t bad[CN_OTA_ACK_LEN] = { CN_OTA_N_ACK, 2, 0xFF, 0xFF, 0, 0, 0, 0 };
    cn_web_up_on_notify(&SU, bad, sizeof bad, 0);
    CN_ASSERT_EQ(SU.acked, 1000);
    /* a NAK from cn_ota ends the upload with its code */
    uint8_t nak[CN_OTA_NAK_LEN] = { CN_OTA_N_NAK, 2, 0x21, 0x01, 0, 0, 0, 0, 0, 0 };
    cn_web_up_on_notify(&SU, nak, sizeof nak, 0);
    CN_ASSERT_EQ(SU.st, CN_UP_FAIL);
    CN_ASSERT_EQ(SU.err, CN_OTA_ERR_CHUNK_CRC);
}

/* ================================================================ permanent mode (CARNAV_WEB_PERMANENT, 2026-12-03) */

#define HOLD_MS (300u * 60u * 1000u)

static cn_ota_env_t env_parked(void)
{
    cn_ota_env_t e = env_quiet();                     /* core asleep, bus quiet 120 s, V12 12.4 V, car seen */
    e.link_connected = false;                         /* the web side has no BLE link */
    e.link_secure = false;
    return e;
}

static cn_ota_env_t env_awake(void)
{
    cn_ota_env_t e = env_parked();
    e.core_asleep = false;
    e.car_awake = true;                               /* the core's car-awake state (silent bus: V12 >= DC/DC level) */
    e.v12_mv = 12700;
    e.bus_quiet_ms = 0;
    return e;
}

static void perm_init(bool held, uint32_t hold_ms)
{
    cn_webwin_init(&W);
    T = 1000;
    cn_webwin_set_permanent(&W, T, hold_ms, held);
}

static void t_perm_park_hold(void)
{
    cn_ota_env_t aw = env_awake(), pk = env_parked();
    /* power-on boot with the car asleep: up at once, the park hold runs from the boot */
    perm_init(true, HOLD_MS);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT(cn_webwin_ap_wanted(&W));
    cn_webwin_tick(&W, T + HOLD_MS - 1u, false, &pk);                    /* gate_open is ignored in the permanent mode */
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT_EQ(cn_webwin_park_left_s(&W, T + HOLD_MS - 1000u), 1);
    cn_webwin_tick(&W, T + HOLD_MS, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_PARKED);
    cn_webwin_tick(&W, T + HOLD_MS + CN_WEB_GRACE_MS, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT(!cn_webwin_ap_wanted(&W));
    cn_webwin_tick(&W, T + HOLD_MS + 60000u, false, &pk);                 /* still asleep: stays off */
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    /* the car wakes: the AP comes back */
    uint32_t t = T + HOLD_MS + 120000u;
    cn_webwin_tick(&W, t, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT_EQ(cn_webwin_park_left_s(&W, t), UINT32_MAX);              /* awake: no countdown */
    /* awake for 10 hours: on all the time (no 10 min limit, no park countdown) */
    for (uint32_t k = 1; k <= 600; k++) {
        cn_webwin_tick(&W, t + k * 60000u, false, &aw);
        CN_ASSERT_EQ(W.st, CN_WEB_ON);
    }
    t += 600u * 60000u;
    /* parked: on for the whole hold measured from the last awake tick, off after it */
    cn_webwin_tick(&W, t + 100u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT_EQ(cn_webwin_park_left_s(&W, t + 100u), HOLD_MS / 1000u);
    cn_webwin_tick(&W, t + 150u * 60000u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT_EQ(cn_webwin_park_left_s(&W, t + 150u * 60000u), 150u * 60u);
    cn_webwin_tick(&W, t + HOLD_MS - 1u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    cn_webwin_tick(&W, t + HOLD_MS, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_PARKED);
    /* a short wake inside the hold restarts it */
    perm_init(true, HOLD_MS);
    cn_webwin_tick(&W, T + 200u * 60000u, false, &pk);
    cn_webwin_tick(&W, T + 200u * 60000u + 100u, false, &aw);
    cn_webwin_tick(&W, T + 200u * 60000u + 200u, false, &pk);
    cn_webwin_tick(&W, T + 200u * 60000u + HOLD_MS - 1000u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* hold 0: on only while the car is awake */
    perm_init(true, 0);
    cn_webwin_tick(&W, T + 1u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
}

static void t_perm_wake_sources(void)
{
    cn_ota_env_t pk = env_parked(), e;
    /* timer-wake boot: off until the car wakes (the periodic voltage-poll wakes never start a park hold) */
    perm_init(false, HOLD_MS);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 100u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    /* every awake signal counts: the core's car-awake, foreign traffic, polling, the gate, and (10r, F3, radio only) the lock gate open = DC/DC on */
    for (int k = 0; k < 5; k++) {
        perm_init(false, HOLD_MS);
        cn_webwin_tick(&W, T + 100u, false, &pk);
        e = pk;
        if (k == 0) e.car_awake = true;
        if (k == 1) e.bus_rate_1s = CN_OTA_BUS_ACTIVE_FPS;
        if (k == 2) e.polling = true;
        if (k == 3) e.gate_open = true;
        if (k == 4) e = env_dcdc_on();                                   /* 10r: for the Wi-Fi window only: it is no request guard */
        CN_ASSERT(cn_web_car_awake_radio(&e));
        CN_ASSERT_EQ(cn_web_car_awake(&e), k != 4);                      /* the request guard (409 car_asleep) never counts the 12 V evidence */
        cn_webwin_tick(&W, T + 200u, false, &e);
        CN_ASSERT_EQ(W.st, CN_WEB_ON);
    }
    e = pk;
    e.bus_rate_1s = CN_OTA_BUS_ACTIVE_FPS - 1u;                          /* a stray frame is not a wake */
    e.v12_mv = CN_OTA_V12_RUNNING_MV - 1u;
    CN_ASSERT(!cn_web_car_awake(&e));
    CN_ASSERT(!cn_web_car_awake_radio(&e));
    e = env_quiet();
    e.v12_mv = CN_OTA_V12_RUNNING_MV;                                    /* 10r: 13.0 V / 13.2 V (the locked plateau) is NOT awake, with the gate closed ... */
    CN_ASSERT(!cn_web_car_awake(&e) && !cn_web_car_awake_radio(&e));
    e.v12_mv = 14500;                                                    /* ... and a gate that is open without a valid reading / without a car seen is not either */
    e.lock_gate = false;
    e.v12_valid = false;
    CN_ASSERT(!cn_web_car_awake_radio(&e));
    e.v12_valid = true;
    e.car_seen = false;
    CN_ASSERT(!cn_web_car_awake_radio(&e));
    CN_ASSERT(!cn_web_car_awake(NULL) && !cn_web_car_awake_radio(NULL));
    /* closed from the page: off until the NEXT wake, even if the car is awake now */
    cn_ota_env_t aw = env_awake();
    perm_init(true, HOLD_MS);
    cn_webwin_tick(&W, T + 100u, false, &aw);
    cn_webwin_close(&W, T + 200u, CN_WEB_CLOSE_USER);
    cn_webwin_tick(&W, T + 200u + CN_WEB_GRACE_MS, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 60000u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 70000u, false, &pk);
    cn_webwin_tick(&W, T + 80000u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* WIFI_ON (BLE) in the permanent mode: refused with 0x0161, nothing changes */
    uint8_t r[CN_WEB_RND_BYTES];
    rnd_fill(r, 5);
    cn_ota_env_t q = env_quiet();
    CN_ASSERT_EQ(cn_webwin_open(&W, T + 90000u, true, &q, 200000u, r), CN_WEB_ERR_PERMANENT);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT_EQ(W.token[0], 0);
    CN_ASSERT_EQ(cn_web_err_http(CN_WEB_ERR_PERMANENT), 409);
}

static void t_perm_v12_low(void)
{
    cn_ota_env_t aw = env_awake(), pk = env_parked(), lo = env_parked();
    lo.v12_mv = CN_OTA_V12_ABORT_MV - 1u;                                /* 11.999 V */
    CN_ASSERT(cn_web_v12_low(&lo));
    /* parked, inside the hold: 3 s of continuous low V12 closes (10r, F2: not one sample) and cancels the hold */
    perm_init(true, HOLD_MS);
    for (uint32_t t = 57000u; t <= 60000u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &lo);
    }
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_V12_LOW);
    cn_webwin_tick(&W, T + 60000u + CN_WEB_GRACE_MS, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 120000u, false, &pk);                         /* V12 back to 12.4 V, car still asleep: stays off */
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 130000u, false, &aw);                         /* the next wake brings it back */
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* low V12 wins even while the car counts as awake, and blocks a wake */
    cn_ota_env_t lo_aw = lo;
    lo_aw.car_awake = true;
    for (uint32_t t = 137000u; t <= 140000u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &lo_aw);
    }
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    perm_init(false, HOLD_MS);                                           /* 10r: a wake with the 12 V low opens (not yet 3 s low), and closes after 3 s of it */
    cn_webwin_tick(&W, T + 100u, false, &lo_aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    for (uint32_t t = 200u; t <= 3100u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &lo_aw);
    }
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    /* a boot on a weak battery: off at the first tick */
    perm_init(true, HOLD_MS);
    for (uint32_t t = 100u; t <= 3100u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &lo);
    }
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    /* no car battery (bench, < 6 V) or no valid reading is not "low" (the core has its own rules for those) */
    cn_ota_env_t b = pk;
    b.v12_mv = 5000;
    CN_ASSERT(!cn_web_v12_low(&b));
    b.v12_valid = false;
    b.v12_mv = 0;
    CN_ASSERT(!cn_web_v12_low(&b));
    b = pk;
    b.v12_mv = CN_OTA_V12_ABORT_MV;
    CN_ASSERT(!cn_web_v12_low(&b));
}

/* 10r (F1): a close by low 12 V (or the park hold) must not swallow the wake edge: the car that is awake again during the 5 s grace, or while the 12 V is
 * still low, brings the AP back at the first OFF tick. Review 2026-12-14: 13:24:02 one 10.98 V sample, awake again at 13:24:04, the AP never came back. */
static void t_perm_wake_edge_is_not_swallowed(void)
{
    cn_ota_env_t aw = env_dcdc_on(), lo = env_parked(), pk = env_parked();
    lo.v12_mv = 11000;                                                   /* below 12.0 V */
    /* low for 3 s closes; the car is awake again (14.5 V) during the grace: OFF at the end of it, ON at the next tick */
    perm_init(true, HOLD_MS);
    cn_webwin_tick(&W, T + 1000u, false, &aw);
    for (uint32_t t = 2000u; t <= 5000u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &lo);
    }
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_V12_LOW);
    cn_webwin_tick(&W, T + 5100u, false, &aw);                           /* awake again, inside the grace */
    cn_webwin_tick(&W, T + 7900u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    cn_webwin_tick(&W, T + 8000u + CN_WEB_GRACE_MS, false, &aw);         /* the grace is over */
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 8100u + CN_WEB_GRACE_MS, false, &aw);         /* the next tick: the wake edge */
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* low for 30 s with the car awake all the time (core state), then the 12 V recovers: ON within one tick */
    perm_init(true, HOLD_MS);
    cn_ota_env_t lo_aw = lo;
    lo_aw.car_awake = true;
    cn_webwin_tick(&W, T + 100u, false, &aw);
    for (uint32_t t = 200u; t <= 30000u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &lo_aw);
    }
    CN_ASSERT(W.st == CN_WEB_OFF);
    cn_webwin_tick(&W, T + 30100u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* the park-hold close is the same: awake again during its grace brings it back */
    perm_init(true, HOLD_MS);
    cn_webwin_tick(&W, T + HOLD_MS, false, &pk);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_PARKED);
    cn_webwin_tick(&W, T + HOLD_MS + 1000u, false, &aw);
    cn_webwin_tick(&W, T + HOLD_MS + CN_WEB_GRACE_MS, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + HOLD_MS + CN_WEB_GRACE_MS + 100u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* a close from the PAGE keeps today's rule: off until the car's NEXT wake, even if it is awake all the time */
    perm_init(true, HOLD_MS);
    cn_webwin_tick(&W, T + 100u, false, &aw);
    cn_webwin_close(&W, T + 200u, CN_WEB_CLOSE_USER);
    cn_webwin_tick(&W, T + 300u, false, &aw);
    cn_webwin_tick(&W, T + 200u + CN_WEB_GRACE_MS, false, &aw);
    cn_webwin_tick(&W, T + 300u + CN_WEB_GRACE_MS, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    /* the owner switch keeps its rule: stored off never comes back by a car wake (low 12 V included) */
    perm_init(true, HOLD_MS);
    cn_webwin_owner_init(&W, true, false);
    cn_webwin_tick(&W, T + 100u, false, &aw);
    for (uint32_t t = 200u; t <= 4000u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &lo);
    }
    cn_webwin_tick(&W, T + 10000u, false, &pk);
    cn_webwin_tick(&W, T + 20000u, false, &aw);
    cn_webwin_tick(&W, T + 20100u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
}

/* 10r (F2): one low sample (outliers of 0.7 .. 1.7 V were seen 3 times in 24 min) must not close the AP; 3 s of continuous low does */
static void t_perm_v12_low_needs_three_seconds(void)
{
    cn_ota_env_t aw = env_dcdc_on(), lo = env_parked();
    lo.v12_mv = 10982;
    perm_init(true, HOLD_MS);
    cn_webwin_tick(&W, T + 100u, false, &aw);
    cn_webwin_tick(&W, T + 200u, false, &lo);                            /* the one outlier */
    cn_webwin_tick(&W, T + 300u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    for (uint32_t t = 1000u; t < 3999u; t += 100u) {                    /* low for 2.9 s, interrupted by nothing */
        cn_webwin_tick(&W, T + t, false, &lo);
        CN_ASSERT_EQ(W.st, CN_WEB_ON);
    }
    cn_webwin_tick(&W, T + 4000u, false, &aw);                           /* back: the timer restarts */
    for (uint32_t t = 5000u; t < 7900u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &lo);
        CN_ASSERT_EQ(W.st, CN_WEB_ON);
    }
    cn_webwin_tick(&W, T + 8000u, false, &lo);                           /* exactly 3.0 s of continuous low */
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_V12_LOW);
    CN_ASSERT_EQ(CN_WEB_V12_LOW_HOLD_MS, 3000u);
}

/* 10r (F3): after a timer-wake boot the AP comes up when the lock gate says "DC/DC on" (the radio-only awake evidence), 0x24 mode 1 too; a closed lock gate
 * (13.2 V locked plateau, no reading) opens nothing */
static void t_perm_radio_awake_evidence_opens_the_ap_after_a_timer_wake(void)
{
    cn_ota_env_t dc = env_dcdc_on(), plateau = env_parked(), nor = env_dcdc_on();
    plateau.v12_mv = 13200;                                              /* lock_gate stays true (closed) */
    nor.v12_valid = false;
    nor.lock_gate = true;
    perm_init(false, HOLD_MS);                                           /* timer-wake boot: off, waits for the car */
    cn_webwin_tick(&W, T + 100u, false, &plateau);
    cn_webwin_tick(&W, T + 200u, false, &nor);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 2300u, false, &dc);                           /* the lock gate opened: DC/DC on */
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* mode 1 after a timer-wake boot (nothing polls): with the gate open it opens, closed it stays off */
    perm_init(false, HOLD_MS);
    cn_webwin_owner_init(&W, false, false);
    cn_webwin_tick(&W, T + 100u, false, &plateau);
    CN_ASSERT(cn_webwin_set_owner(&W, T + 200u, CN_WEB_MODE_ON));
    cn_webwin_tick(&W, T + 300u, false, &plateau);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    perm_init(false, HOLD_MS);
    cn_webwin_owner_init(&W, false, false);
    cn_webwin_tick(&W, T + 100u, false, &dc);
    CN_ASSERT(cn_webwin_set_owner(&W, T + 200u, CN_WEB_MODE_ON));
    cn_webwin_tick(&W, T + 300u, false, &dc);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
}

/* 10u (root cause of the 10t "AP gone while the car is awake", B7 round 2026-12-16): the AP opened only on the rising EDGE of "awake". A close that consumed the
 * edge (the page's Close = "WiFi off until the next wake") left it OFF for as long as the car stayed awake: only a power cycle (boot = AP up) brought it back.
 * LEVEL rule: OFF + radio-awake continuously for 3 s opens it (a missed edge). 10u/10v: after a close from the page the level had to hold 10 min; 10w: a page close is a radio
 * restart (3 s level after the grace, rate limit 30 s from the previous open, t_perm_page_close_is_a_radio_restart_while_awake), LOCKOUT keeps CN_WEB_LOCKOUT_HOLD_MS. */
static void t_perm_level_reopen_while_awake(void)
{
    cn_ota_env_t aw = env_dcdc_on(), pk = env_parked(), lo = env_parked();
    lo.v12_mv = 11000;
    aw.car_awake = true;
    /* (a) closed from the page while the car is awake all the time (1 min after the boot): OFF after the grace, back by the 3 s level, no wake edge needed */
    perm_init(true, HOLD_MS);
    for (uint32_t t = 100u; t <= 60000u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &aw);
    }
    cn_webwin_close(&W, T + 60100u, CN_WEB_CLOSE_USER);
    uint32_t t0 = T + 60100u + CN_WEB_GRACE_MS;
    for (uint32_t t = 60200u; t <= t0 - T + 100u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &aw);
    }
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT_EQ(W.close_n, 1);
    CN_ASSERT_EQ(W.last_close, CN_WEB_CLOSE_USER);
    for (uint32_t t = 200u; t < 100u + CN_WEB_LEVEL_REOPEN_MS; t += 100u) {
        cn_webwin_tick(&W, t0 + t, false, &aw);
        CN_ASSERT_EQ(W.st, CN_WEB_OFF);                                  /* the level needs its 3 s */
    }
    cn_webwin_tick(&W, t0 + 100u + CN_WEB_LEVEL_REOPEN_MS, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT_EQ(W.lvl_open_n, 1);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_NONE);
    CN_ASSERT_EQ(W.last_close, CN_WEB_CLOSE_USER);                       /* the sticky diagnostics survive the reopen */
    /* (b) closed from the page, the car sleeps and wakes: the real wake edge opens it at once (earlier than the maximum) */
    perm_init(true, HOLD_MS);
    cn_webwin_tick(&W, T + 100u, false, &aw);
    cn_webwin_close(&W, T + 200u, CN_WEB_CLOSE_USER);
    cn_webwin_tick(&W, T + 200u + CN_WEB_GRACE_MS, false, &aw);
    cn_webwin_tick(&W, T + 6000u, false, &pk);                           /* asleep: nothing opens, the radio stays off */
    cn_webwin_tick(&W, T + 60000u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 61000u, false, &aw);                          /* the wake edge */
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT_EQ(W.lvl_open_n, 0);
    /* (c) a missed edge (OFF, reason none, awake all the time without an edge): 3 s of the level open it */
    perm_init(false, HOLD_MS);
    W.awake_prev = true;                                                 /* the edge was consumed */
    cn_webwin_tick(&W, T + 100u, false, &aw);
    cn_webwin_tick(&W, T + 2000u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 3100u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT_EQ(W.lvl_open_n, 1);
    /* (d) the level needs CONTINUOUS awake: a gap restarts the 3 s */
    perm_init(false, HOLD_MS);
    W.awake_prev = true;
    cn_webwin_tick(&W, T + 100u, false, &aw);
    cn_webwin_tick(&W, T + 2500u, false, &aw);
    cn_webwin_tick(&W, T + 2600u, false, &pk);
    cn_webwin_tick(&W, T + 2700u, false, &aw);                           /* this one is a real edge (awake after asleep): opens by the edge */
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT_EQ(W.lvl_open_n, 0);
    /* (e) asleep / 12 V low: the radio stays OFF for ever (battery), level or not */
    perm_init(false, HOLD_MS);
    for (uint32_t t = 100u; t <= 3600000u; t += 1000u) {
        cn_webwin_tick(&W, T + t, false, &pk);
    }
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_ota_env_t lo_aw = lo;
    lo_aw.car_awake = true;                                              /* the core still says awake, but the 12 V is below 12.0 V */
    perm_init(false, HOLD_MS);
    W.awake_prev = true;
    for (uint32_t t = 100u; t <= 3600000u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &lo_aw);
        if (W.st != CN_WEB_OFF) {
            break;
        }
    }
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT_EQ(W.lvl_open_n, 0);
    /* (e2) a short low-12 V dip (< 3 s) exactly when the level hold is reached must not open the radio, and it restarts the level clock */
    perm_init(false, HOLD_MS);
    W.awake_prev = true;
    for (uint32_t t = 100u; t <= 3000u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &aw);
    }
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 3100u, false, &lo_aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 3200u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 6300u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* (f) the owner switch (stored off) is never opened by the level, however long the car is awake */
    perm_init(false, HOLD_MS);
    cn_webwin_owner_init(&W, true, false);
    W.awake_prev = true;
    for (uint32_t t = 100u; t <= 3600000u; t += 1000u) {
        cn_webwin_tick(&W, T + t, false, &aw);
    }
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT_EQ(W.lvl_open_n, 0);
    /* (g) 3 wrong tokens (LOCKOUT): AP down at once, its own hold of exactly CN_WEB_LOCKOUT_HOLD_MS (10 min, not shortened by 10w), counted from the first OFF tick */
    perm_init(true, HOLD_MS);
    cn_webwin_tick(&W, T + 100u, false, &aw);
    cn_webwin_close(&W, T + 200u, CN_WEB_CLOSE_LOCKOUT);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT_EQ(CN_WEB_LOCKOUT_HOLD_MS, 600000u);                       /* the security hold is exactly 10 min (10v had 9 min 55 s) */
    for (uint32_t t = 300u; t < 300u + 600000u; t += 100u) {
        cn_webwin_tick(&W, T + t, false, &aw);
        if (W.st != CN_WEB_OFF) {
            break;
        }
    }
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);                                      /* still off 100 ms before the 10 min are over */
    cn_webwin_tick(&W, T + 300u + 600000u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* (h) the close counter and the last reason count every AP close (park hold) */
    perm_init(true, HOLD_MS);
    cn_webwin_tick(&W, T + HOLD_MS, false, &pk);
    CN_ASSERT_EQ(W.close_n, 1);
    CN_ASSERT_EQ(W.last_close, CN_WEB_CLOSE_PARKED);
}

/* 10v (car test 10u B1, both rounds: AP back after 10 min 35 s / 10 min 28 s, reset_raw 8, wake_cause 2, level_opens 0): the page close ended the AP hold, main.c then gives
 * the quiet deep sleep a 10 min grace (cn_fsm_defer_quiet_sleep) that ended at the same moment as the 10 min user hold; the core slept (10 s voltage-poll timer wake) and
 * the AP came back only with the restart. Model of the glue: hold = AP wanted OR cn_webwin_sleep_hold; the core sleeps when the hold has been off for the 10 min grace. */
static void t_perm_page_close_hold_keeps_the_adapter_awake_until_the_ap_is_back(void)
{
    cn_ota_env_t aw = env_dcdc_on(), pk = env_parked(), lo_aw = env_parked();
    aw.car_awake = true;
    lo_aw.v12_mv = 11000;
    lo_aw.car_awake = true;                                                 /* the core says awake, the 12 V is below 12 V (the radio stays off by the 12 V rule) */
    for (unsigned variant = 0; variant < 4u; variant++) {                   /* 0 awake, 1 asleep, 2 12 V low, 3 owner switch off */
        perm_init(true, HOLD_MS);
        const cn_ota_env_t *e = variant == 1u ? &pk : variant == 2u ? &lo_aw : &aw;
        for (uint32_t t = 100u; t <= 60000u; t += 100u) {
            cn_webwin_tick(&W, T + t, false, &aw);                          /* 10w: closed 1 min after the boot (the 30 s reopen rate limit counts from the boot open) */
        }
        cn_webwin_close(&W, T + 60100u, CN_WEB_CLOSE_USER);
        uint32_t off_since = 0, slept_at = 0, ap_back = 0;
        bool prev = true;
        for (uint32_t t = 60200u; t <= 30u * 60000u; t += 100u) {
            if (variant == 3u && t == 62000u) {
                cn_webwin_owner_init(&W, true, false);                       /* the owner switches the web off inside the closing grace */
            }
            cn_webwin_tick(&W, T + t, false, t < 62000u ? &aw : e);       /* the first 2 s of the grace are awake in every variant, then the case (10w: the AP is back 8 s after the close) */
            bool hold = cn_webwin_ap_wanted(&W) || cn_webwin_sleep_hold(&W);
            if (variant == 0u && W.st != CN_WEB_ON) {
                CN_ASSERT(hold);                                             /* the whole off window (grace + user hold) holds the sleep */
            }
            if (prev && !hold) {
                off_since = t;                                               /* main.c: the falling edge of the hold starts the 10 min quiet-sleep grace */
            }
            prev = hold;
            if (!hold && slept_at == 0u && off_since != 0u && t - off_since >= 600000u) {
                slept_at = t;
            }
            if (W.st == CN_WEB_ON && ap_back == 0u) {
                ap_back = t;
            }
        }
        if (variant == 0u) {
            CN_ASSERT_EQ(slept_at, 0);                                       /* the car is awake and charging-level: never a sleep ... */
            CN_ASSERT(ap_back != 0u && ap_back - 60100u <= CN_WEB_GRACE_MS + CN_WEB_LEVEL_REOPEN_MS + 300u);   /* 10w: back 8 s after the close (was 10 min) */
            CN_ASSERT(ap_back - 60100u >= CN_WEB_GRACE_MS + CN_WEB_LEVEL_REOPEN_MS);
            CN_ASSERT_EQ(W.lvl_open_n, 1);
        } else {
            CN_ASSERT(slept_at != 0u);                                       /* asleep / 12 V low / owner off: the sleep rules are unchanged */
            CN_ASSERT_EQ(ap_back, 0);
        }
    }
}

/* 10w (car tests 10v and 17c, B1: AP back 10 min 6 .. 22 s after the page close, level_opens +1, no restart): the page close held the radio off for the full
 * CN_WEB_USER_OFF_MAX_MS while the car stayed awake. Now: car radio-awake, 12 V fine, owner switch on: back by the 3 s level after the 5 s grace (about 8 s);
 * rate limit 30 s between opens after a page close; asleep / 12 V low / owner off: off as before; LOCKOUT keeps its own 10 min (t_perm_level_reopen_while_awake g). */
static uint32_t close_and_wait_open(uint32_t t_close, const cn_ota_env_t *e, uint32_t limit_ms)
{
    cn_webwin_close(&W, T + t_close, CN_WEB_CLOSE_USER);
    for (uint32_t t = t_close + 100u; t <= t_close + limit_ms; t += 100u) {
        cn_webwin_tick(&W, T + t, false, e);
        CN_ASSERT(cn_webwin_ap_wanted(&W) || cn_webwin_sleep_hold(&W));   /* car awake: the deep sleep never gets a gap (10v hold kept) */
        if (W.st == CN_WEB_ON) {
            return t;
        }
    }
    return 0;
}

static void t_perm_page_close_is_a_radio_restart_while_awake(void)
{
    cn_ota_env_t aw = env_dcdc_on(), pk = env_parked(), lo_aw = env_parked();
    aw.car_awake = true;
    lo_aw.v12_mv = 11000;
    lo_aw.car_awake = true;                                                   /* the core says awake, the 12 V is below 12 V */
    for (unsigned variant = 0; variant < 8u; variant++) {
        /* 0 awake: about 8 s; 1 close loop (closed at every reopen): every 30 s; 2 second close 40 s / 10 s after a reopen; 3 asleep inside the park hold:
         * off until the next wake, then the wake opens; 4 12 V low: off; 5 owner switch off: off; 6 a wake edge inside the 30 s gap; 7 closed 1 s after the boot */
        perm_init(true, HOLD_MS);
        if (variant == 7u) {
            /* the boot open counts: a page close 1 s after the boot brings the AP back 30 s after the boot, not 8 s after the close */
            cn_webwin_tick(&W, T + 100u, false, &aw);
            uint32_t back = close_and_wait_open(1000u, &aw, 60000u);
            CN_ASSERT(back >= 30000u && back <= 30100u);
            continue;
        }
        for (uint32_t t = 100u; t <= 60000u; t += 100u) {
            cn_webwin_tick(&W, T + t, false, variant == 3u && t > 1000u ? &pk : &aw);
        }
        if (variant == 0u) {
            uint32_t back = close_and_wait_open(60100u, &aw, 3600000u);
            CN_ASSERT(back != 0u);
            CN_ASSERT(back - 60100u >= CN_WEB_GRACE_MS + CN_WEB_LEVEL_REOPEN_MS);
            CN_ASSERT(back - 60100u <= CN_WEB_GRACE_MS + CN_WEB_LEVEL_REOPEN_MS + 200u);   /* firmware side 8.0 .. 8.2 s (+ the AP start): inside the wanted 10 .. 15 s */
            CN_ASSERT_EQ(W.lvl_open_n, 1);
            CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_NONE);
            CN_ASSERT_EQ(W.last_close, CN_WEB_CLOSE_USER);
            CN_ASSERT(W.reopen_ms == back - 60100u);                                       /* diagnostics: close request -> open decision */
        } else if (variant == 1u) {
            uint32_t t = 60100u, prev_open = 0;
            for (unsigned k = 0; k < 6u; k++) {
                uint32_t back = close_and_wait_open(t, &aw, 120000u);
                CN_ASSERT(back != 0u);
                if (k == 0u) {
                    CN_ASSERT(back - t <= CN_WEB_GRACE_MS + CN_WEB_LEVEL_REOPEN_MS + 200u);
                } else {
                    CN_ASSERT(back - prev_open >= 30000u);                                 /* the loop is never faster than every 30 s ... */
                    CN_ASSERT(back - prev_open <= CN_WEB_USER_REOPEN_GAP_MS + 100u);       /* ... and the AP is back at the end of the gap */
                }
                prev_open = back;
                t = back;                                                                  /* closed again in the tick of the reopen */
            }
            CN_ASSERT_EQ(W.lvl_open_n, 6);
            CN_ASSERT_EQ(W.close_n, 6);
        } else if (variant == 2u) {
            uint32_t back = close_and_wait_open(60100u, &aw, 60000u);
            CN_ASSERT(back != 0u);
            for (uint32_t t = back + 100u; t <= back + 40000u; t += 100u) {
                cn_webwin_tick(&W, T + t, false, &aw);
            }
            uint32_t back2 = close_and_wait_open(back + 40000u, &aw, 60000u);              /* within 60 s of the reopen, but the 30 s gap is over: 8 s */
            CN_ASSERT(back2 != 0u && back2 - (back + 40000u) <= CN_WEB_GRACE_MS + CN_WEB_LEVEL_REOPEN_MS + 200u);
            uint32_t back3 = close_and_wait_open(back2 + 100u, &aw, 60000u);              /* at once after a reopen: back 30 s after that open */
            CN_ASSERT(back3 != 0u && back3 - back2 >= CN_WEB_USER_REOPEN_GAP_MS && back3 - back2 <= CN_WEB_USER_REOPEN_GAP_MS + 100u);
        } else if (variant == 3u || variant == 4u || variant == 5u) {
            uint32_t t_start = 60200u;
            if (variant == 5u) {
                cn_webwin_owner_init(&W, true, false);                                     /* stored off: the ON window closes by the owner rule */
                for (uint32_t t = 60100u; t <= 60100u + CN_WEB_GRACE_MS + 100u; t += 100u) {
                    cn_webwin_tick(&W, T + t, false, &aw);
                }
                CN_ASSERT_EQ(W.st, CN_WEB_OFF);
                t_start = 60100u + CN_WEB_GRACE_MS + 200u;
            } else {
                CN_ASSERT_EQ(W.st, CN_WEB_ON);                                            /* 3: AP on inside the park hold although the car sleeps */
                cn_webwin_close(&W, T + 60100u, CN_WEB_CLOSE_USER);
            }
            const cn_ota_env_t *e = variant == 3u ? &pk : variant == 4u ? &lo_aw : &aw;
            for (uint32_t t = t_start; t <= 60000u + 3600000u; t += 100u) {
                cn_webwin_tick(&W, T + t, false, e);
                CN_ASSERT(W.st != CN_WEB_ON);                                            /* 1 h: the radio stays off */
                if (W.st == CN_WEB_OFF) {
                    CN_ASSERT(!cn_webwin_sleep_hold(&W));                                  /* and the adapter may sleep as before */
                }
            }
            CN_ASSERT_EQ(W.lvl_open_n, 0);
            if (variant == 3u) {
                cn_webwin_tick(&W, T + 60000u + 3600100u, false, &aw);                    /* "off until the next wake": the wake opens it at once */
                CN_ASSERT_EQ(W.st, CN_WEB_ON);
                CN_ASSERT_EQ(W.lvl_open_n, 0);
            }
        } else {
            /* 6: page close right after a reopen, the car sleeps 1 s and wakes (a real edge) 9 s after that open: the rate limit holds it until 30 s after the open */
            uint32_t back = close_and_wait_open(60100u, &aw, 60000u);
            CN_ASSERT(back != 0u);
            cn_webwin_close(&W, T + back + 100u, CN_WEB_CLOSE_USER);
            for (uint32_t t = back + 200u; t <= back + 9000u; t += 100u) {
                cn_webwin_tick(&W, T + t, false, t < back + 8000u ? &aw : &pk);
            }
            CN_ASSERT_EQ(W.st, CN_WEB_OFF);
            uint32_t opened = 0;
            for (uint32_t t = back + 9100u; t <= back + 60000u; t += 100u) {
                cn_webwin_tick(&W, T + t, false, &aw);
                if (W.st == CN_WEB_ON && opened == 0u) {
                    opened = t;
                }
            }
            CN_ASSERT(opened - back >= CN_WEB_USER_REOPEN_GAP_MS && opened - back <= CN_WEB_USER_REOPEN_GAP_MS + 100u);
        }
    }
    /* the diagnostics reach /api/status */
    web_open();
    WEB.win.reopen_ms = 8100u;
    WEB.win.ap_start_ms = 640u;
    call("GET", "/api/status", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"level_opens\":0,\"start_fails\":0,\"reopen_ms\":8100,\"ap_start_ms\":640") != NULL);
}

static void t_status_json_restart_and_refusal_diagnostics(void)
{
    web_open();
    WEB.in.reset_raw = 8;
    WEB.in.wake_cause = 2;
    WEB.in.sleep_why = 0x38AB1405u;                                          /* T5, quiet grace, timer wake, 14507 mV (the 10u car test) */
    call("GET", "/api/status", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"wake_reason_text\":\"deep sleep, woke by the timer\",\"sleep_reason\":\"T5 quiet bus, quiet grace was set, timer wake armed, 12 V 14507 mV\"},") != NULL);
    WEB.in.reset_raw = 4;
    WEB.in.sleep_why = 0;
    call("GET", "/api/status", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"wake_reason_text\":\"panic (crash)\",\"sleep_reason\":\"none (no deep sleep before this boot)\"") != NULL);
    WEB.in.ble_valid = true;
    WEB.in.ble_ctl_n84 = 5;
    WEB.in.ble_ctl_n83 = 3;
    strcpy(WEB.in.ble_ctl_last, "op 0x04 st 1 stop 11 age 3900 ms job 0 lock 0");
    call("GET", "/api/status", NULL, true);
    CN_ASSERT(strstr(RS.body, "\"ctl\":{\"n84\":5,\"n83\":3,\"last84\":\"op 0x04 st 1 stop 11 age 3900 ms job 0 lock 0\"},\"link\":{") != NULL);
}

static void t_perm_psk_valid(void)
{
    char s[80];
    CN_ASSERT(cn_web_psk_valid("", 0));                                  /* empty: open AP */
    CN_ASSERT(cn_web_psk_valid(NULL, 0));
    CN_ASSERT(cn_web_psk_valid("12345678", 8));
    CN_ASSERT(cn_web_psk_valid("pass word ~!", 12));                     /* space and symbols are printable */
    memset(s, 'a', sizeof s);
    CN_ASSERT(cn_web_psk_valid(s, 63));
    CN_ASSERT(!cn_web_psk_valid(s, 64));
    CN_ASSERT(!cn_web_psk_valid(s, 7));
    CN_ASSERT(!cn_web_psk_valid(s, 1));
    CN_ASSERT(!cn_web_psk_valid(NULL, 8));
    memcpy(s, "abcd\x01" "efg", 8);
    CN_ASSERT(!cn_web_psk_valid(s, 8));                                  /* control character */
    memcpy(s, "abcdefg\x7f", 8);
    CN_ASSERT(!cn_web_psk_valid(s, 8));                                  /* DEL */
    memcpy(s, "abc\0defg", 8);
    CN_ASSERT(!cn_web_psk_valid(s, 8));                                  /* NUL inside */
    memcpy(s, "caf\xc3\xa9" "123", 8);
    CN_ASSERT(!cn_web_psk_valid(s, 8));                                  /* UTF-8 */
}

static void t_perm_raw_interlock(void)
{
    cn_ota_env_t e = env_parked();
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), 0);                     /* parked: allowed */
    /* 2026-12-04: the car awake, foreign traffic, a non-quiet bus, an awake core, V12 >= 13 V do not refuse; polling / gate do */
    e.car_awake = true;
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), 0);
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, false), 0);
    e = env_parked();
    e.bus_rate_1s = CN_OTA_BUS_ACTIVE_FPS;
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), 0);
    e = env_parked();
    e.polling = true;
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), CN_OTA_ERR_BUS_ACTIVE);
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, false), CN_OTA_ERR_BUS_ACTIVE);
    e = env_parked();
    e.gate_open = true;
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), CN_OTA_ERR_BUS_ACTIVE);
    e = env_parked();
    e.bus_quiet_ms = CN_OTA_BUS_QUIET_MS - 1u;
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), 0);
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, false), 0);
    e = env_parked();
    e.core_asleep = false;
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), 0);
    for (uint16_t mv = 13000u; mv <= 15000u; mv = (uint16_t)(mv + 500u)) {   /* the ID.3 running */
        e = env_awake();
        e.v12_mv = mv;
        e.bus_rate_1s = 400;
        CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), 0);
        CN_ASSERT_EQ(cn_web_raw_interlock(&e, false), 0);
    }
    e = env_parked();
    e.v12_mv = 12060;                                                    /* the ID.3 asleep */
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), 0);
    e.v12_mv = CN_OTA_V12_MIN_MV;
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), 0);
    e = env_parked();
    e.v12_mv = CN_OTA_V12_MIN_MV - 1u;                                   /* too low to switch images */
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), CN_OTA_ERR_V12_LOW);
    e = env_parked();
    e.car_seen = false;                                                  /* bench, no car battery */
    e.v12_valid = false;
    CN_ASSERT_EQ(cn_web_raw_interlock(&e, true), 0);
}

static int g_psk_calls;
static char g_psk[80];
static size_t g_psk_len;
static int on_psk(void *c, const char *p, size_t n)
{
    (void)c;
    g_psk_calls++;
    memcpy(g_psk, p, n);
    g_psk_len = n;
    WEB.win.ap_protected = n != 0u;
    return 0;
}

static void perm_web(void)
{
    cn_web_init(&WEB);
    WEB.on_level = on_level;
    WEB.ota_ctl = ota_ctl;
    WEB.on_poll = on_poll;
    g_poll_n = g_poll_start_n = g_poll_stop_n = g_poll_chg_n = 0;
    WEB.on_job = on_job;
    g_job_n = g_job_cells_n = g_job_dtc_n = g_job_rc = 0;
    WEB.env = env_car_awake();                                            /* 2026-12-10h: the car is awake unless a test says otherwise */
    WEB.have_env = true;
    WEB.on_psk = on_psk;
    in_init(false);
    WEB.in = IN;
    WEB.have_in = true;
    cn_webwin_set_permanent(&WEB.win, 1000, HOLD_MS, true);
    strcpy(WEB.win.ssid, "CarNav-1A2B");
    T = 2000;
    g_psk_calls = 0;
}

static int g_rel_calls;
static int on_release_bond_t(void *c)
{
    (void)c;
    g_rel_calls++;
    return 0;
}

static void call_body(const char *m, const char *path, const char *body)
{
    cn_web_req_t r = rq(m, path);
    r.body = body;
    r.body_len = body != NULL ? strlen(body) : 0u;
    cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
}

/* The bond release from the web page: open or protected AP (policy 2026-12-09), with the confirmation word, permanent mode only */
static void t_perm_release_bond(void)
{
    perm_web();
    WEB.on_release_bond = on_release_bond_t;
    g_rel_calls = 0;
    CN_ASSERT(!WEB.win.ap_protected);                                   /* an OPEN network: the release works too, but only with the exact word */
    call_body("POST", "/api/bond/release", NULL);
    CN_ASSERT_EQ(RS.status, 400);
    call_body("POST", "/api/bond/release", "Release");
    CN_ASSERT_EQ(RS.status, 400);
    call_body("POST", "/api/bond/release", "release now");
    CN_ASSERT_EQ(RS.status, 400);
    CN_ASSERT_EQ(g_rel_calls, 0);
    cn_web_req_t g = rq("GET", "/api/bond/release");                    /* a GET never releases */
    cn_web_handle(&WEB, &g, RB, sizeof RB, T, &RS);
    CN_ASSERT_EQ(RS.status, 405);
    cn_web_req_t x = rq("POST", "/api/bond/release");                   /* the Host / Origin rules still apply */
    x.body = "release";
    x.body_len = 7;
    x.origin = "http://evil.example";
    cn_web_handle(&WEB, &x, RB, sizeof RB, T, &RS);
    CN_ASSERT_EQ(RS.status, 403);
    CN_ASSERT_EQ(g_rel_calls, 0);
    call_body("POST", "/api/bond/release", "release");
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_rel_calls, 1);
    WEB.win.ap_protected = true;                                        /* and a protected network works as before */
    call_body("POST", "/api/bond/release", "release");
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_rel_calls, 2);
    WEB.on_release_bond = NULL;
    call_body("POST", "/api/bond/release", "release");
    CN_ASSERT_EQ(RS.status, 500);
    cn_web_init(&WEB);                                                  /* the windowed mode has no such route */
    cn_webwin_set_permanent(&WEB.win, 1000, HOLD_MS, true);
    WEB.win.permanent = false;
    WEB.win.ap_protected = true;
    WEB.on_release_bond = on_release_bond_t;
    call_body("POST", "/api/bond/release", "release");
    CN_ASSERT(RS.status != 200);
    CN_ASSERT_EQ(g_rel_calls, 2);
}

/* 2026-12-10q (card-height review 2026-12-14): every tile has the same fixed height. Three always-present single-line rows (label, value + unit, note) in a fixed-height
 * card; the height depends on the grid only; no min-height in the tile rules; the value steps down 100 / 85 / 70 % before an ellipsis; no tile is left out; 'no data' is never
 * drawn as the number. Replaces the 10l pins of ".ag{min-height:16px}" (the note wrapped on purpose) and ".vl{min-height:1.2em}" (review W2, W4). */
static void tile_css_pins(void)
{
    static const struct { const char *lit; int th, pv, lh, vh; } grid[] = {
        { ":root{--th:96px;--pv:10px;--lh:22px;--vh:36px;--vs:30px}", 96, 10, 22, 36 },                                  /* phone, all tabs */
        { "--th:82px;--pv:8px;--lh:20px;--vh:28px;--vs:22px}", 82, 8, 20, 28 },                                           /* small tiles: More values, Battery pack and 12 V */
        { "--th:86px;--pv:7px;--vh:32px;--vs:28px}", 86, 7, 22, 32 },                                                    /* Car, wide (lh stays 22) */
        { "#ctl,#bh{--th:112px;--pv:8px;--vh:56px}", 112, 8, 22, 56 },                                                   /* Charge and the Battery heroes, wide */
    };
    for (size_t i = 0; i < sizeof grid / sizeof grid[0]; i++) {
        CN_ASSERT(strstr(cn_web_css, grid[i].lit) != NULL);
        CN_ASSERT_EQ(grid[i].th, 2 * grid[i].pv + grid[i].lh + grid[i].vh + 18);                                         /* label + value + note + both paddings */
    }
    CN_ASSERT(strstr(cn_web_css, "grid-auto-rows:var(--th)") != NULL);                                                    /* rows of the grid have the tile height, not their content's */
    CN_ASSERT(strstr(cn_web_css, ".tl{box-sizing:border-box;height:var(--th);min-width:0;overflow:hidden;padding:var(--pv) 14px;") != NULL);   /* a height, not a minimum */
    CN_ASSERT(strstr(cn_web_css, "grid-template-rows:var(--lh) var(--vh) 18px}") != NULL);                                /* three rows, always */
    CN_ASSERT(strstr(cn_web_css, ".lb,.vl,.ag{min-width:0;white-space:nowrap;overflow:hidden;text-overflow:ellipsis}") != NULL);   /* one line, ellipsis at the end, never a wrap */
    CN_ASSERT(strstr(cn_web_css, ".vl{line-height:var(--vh)}") != NULL && strstr(cn_web_css, ".ag{color:var(--mut);font-size:13px;line-height:18px}") != NULL);
    CN_ASSERT(strstr(cn_web_css, ".k1{--k:.85}.k2{--k:.7}") != NULL && strstr(cn_web_css, ".n{font-size:calc(var(--vs)*var(--k,1));") != NULL);   /* 100 / 85 / 70 % */
    {
        const char *a = strstr(cn_web_css, ":root{--th:"), *b = strstr(cn_web_css, "h3{margin:16px 0 0");
        CN_ASSERT(a != NULL && b != NULL && a < b);
        for (const char *m = strstr(a, "min-height"); m != NULL; m = strstr(m + 1, "min-height")) CN_ASSERT(m > b);       /* the tile rules have none */
    }
    CN_ASSERT(strstr(cn_web_css, ".n.m{") == NULL && strstr(cn_web_css, "font-size:46px") == NULL && strstr(cn_web_css, "font-size:34px") == NULL);   /* the size no longer depends on the data shape */
    CN_ASSERT(strstr(cn_web_css, "@media(min-width:600px){#tiles{grid-template-columns:repeat(3,minmax(0,1fr))") != NULL);   /* the app's wide breakpoint */
    CN_ASSERT(strstr(cn_web_css, "@media(max-width:480px){.n") == NULL && strstr(cn_web_css, "@media(max-width:480px){h2{font-size:18px}}") != NULL);
    CN_ASSERT(strstr(cn_web_css, "#ctl .tl.h,#bh .tl{--vs:48px}") != NULL);                                               /* hero values 48 px on a wide page */
    CN_ASSERT(strstr(cn_web_css, "@media(max-width:599px){.lb{font-size:14px}.tl.x{grid-column:1/-1}}") != NULL);        /* Spread spans the row on a phone only */
    CN_ASSERT(strstr(cn_web_css, ".g3{grid-template-columns:repeat(2,minmax(0,1fr))}") == NULL && strstr(cn_web_css, ".g,.g3{display:grid;grid-template-columns:repeat(2,minmax(0,1fr));") != NULL);
    /* the script: the dash with a reason instead of 'no data'; every tile always; the age first on the note line; the same press-Start wording as the app */
    CN_ASSERT(strstr(cn_web_js, "'no data'") == NULL && strstr(cn_web_js, "'n m'") == NULL && strstr(cn_web_js, "'n':'n m'") == NULL);
    CN_ASSERT(strstr(cn_web_js, "function kf(b){['vl','vl k1','vl k2'].some(function(c){b.className=c;return !(b.scrollWidth>b.clientWidth)})}") != NULL);
    CN_ASSERT(strstr(cn_web_js, "'\\u2014'") != NULL && strstr(cn_web_js, "[sa!==null?agt(sa):'',nt].filter(Boolean).join(' \\u00b7 ')") != NULL);
    CN_ASSERT(strstr(cn_web_js, ".filter(function(x){return x})") == NULL && strstr(cn_web_js, "if(ps.length)tile(") == NULL && strstr(cn_web_js, "if(by[n])tile(") == NULL);   /* no tile is left out */
    CN_ASSERT(strstr(cn_web_js, "'press Start'") != NULL && strstr(cn_web_js, "'press Start to read'") == NULL);
    CN_ASSERT(strstr(cn_web_js, "ML=['HV voltage','HV current','12 V at the adapter']") != NULL);   /* the label of a missing More-values tile */
}

/* 2026-12-09: the Bluetooth pairing state in /api/status (appended after "web"), and the page's answers to the release */
static void t_ble_status_and_release_page(void)
{
    char b[4096];
    in_init(false);
    open_ok();
    cn_webwin_t w = W;
    size_t n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(n > 0 && strstr(b, "\"ble\":null") != NULL);                      /* not filled: null, still valid JSON */
    IN.ble_valid = true;
    IN.ble_bonded = true;
    IN.ble_gen = 7;
    IN.ble_connected = true;
    IN.ble_secure = true;
    IN.ble_refused = 4;
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(n > 0);
    const char *e = strstr(b, ",\"ble\":{");
    CN_ASSERT(e != NULL && strstr(b, "\"web\":{") != NULL && strstr(b, "\"web\":{") < e);          /* appended after "web" */
    CN_ASSERT(strstr(e, "\"bonded\":true,\"window_open\":false,\"window_left_s\":0,\"fails\":0,\"blocked\":false,\"gen\":7,") != NULL);
    CN_ASSERT(strstr(e, "\"advertising\":false,\"connected\":true,\"secure\":true,\"refused\":4,\"release\":\"none\",\"replace_open\":false,\"replace_left_s\":0,\"replaced\":0,\"ctl\":{") != NULL);
    IN.ble_bonded = false;
    IN.ble_window_open = true;
    IN.ble_window_left_s = 512;
    IN.ble_fails = 3;
    IN.ble_blocked = true;
    IN.ble_advertising = true;
    IN.ble_release = 1;
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    e = strstr(b, ",\"ble\":{");
    CN_ASSERT(e != NULL && strstr(e, "\"bonded\":false,\"window_open\":true,\"window_left_s\":512,\"fails\":3,\"blocked\":true,\"gen\":7,") != NULL);
    CN_ASSERT(strstr(e, "\"release\":\"pending\",") != NULL);
    IN.ble_release = 3;
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(strstr(b, "\"release\":\"failed\",") != NULL);
    IN.ble_release = 2;
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(strstr(b, "\"release\":\"done\",") != NULL);
    IN.ble_release = 200;                                                      /* a corrupt value never indexes out of range */
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(n > 0 && strstr(b, "\"release\":\"none\",") != NULL);
    /* 2026-12-09d: the replace window (R2) */
    IN.ble_bonded = true;
    IN.ble_window_open = false;
    IN.ble_replace_open = true;
    IN.ble_replace_left_s = 177;
    IN.ble_replaced = 2;
    IN.ble_release = 0;
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);
    CN_ASSERT(n > 0 && strstr(b, "\"release\":\"none\",\"replace_open\":true,\"replace_left_s\":177,\"replaced\":2,\"ctl\":{") != NULL);
    IN.ble_connects = 7; IN.ble_conn_failed = 1; IN.ble_disconnects = 6; IN.ble_short_links = 5; IN.ble_last_disc_reason = 62; IN.ble_last_conn_status = 0;
    IN.ble_last_link_ms = 245; IN.ble_conn_itvl = 24; IN.ble_conn_latency = 0; IN.ble_conn_timeout = 500; IN.ble_adv_age_s = 33;
    n = cn_web_status_json(&w, &IN, T + 1000u, b, sizeof b);                    /* 2026-12-10i: the BLE link diagnostics */
    CN_ASSERT(n > 0 && strstr(b, "\"link\":{\"connects\":7,\"failed\":1,\"disconnects\":6,\"short\":5,\"last_reason\":62,\"last_fail_status\":0,\"last_ms\":245,\"itvl\":24,\"latency\":0,\"timeout\":500,\"adv_age_s\":33}}") != NULL);
    CN_ASSERT_EQ(cn_web_status_json(&w, &IN, T + 1000u, b, 600), 0);             /* too small: an error, never a cut-off document */
    CN_ASSERT(b[0] != '\0');

    /* the HTTP answers: 200 (open or protected AP) only says "pending" */
    perm_web();
    WEB.on_release_bond = on_release_bond_t;
    g_rel_calls = 0;
    call_body("POST", "/api/bond/release", "release");
    CN_ASSERT_EQ(RS.status, 200);                                              /* policy 2026-12-09: an open AP releases too */
    CN_ASSERT_EQ(g_rel_calls, 1);
    WEB.win.ap_protected = true;
    call_body("POST", "/api/bond/release", "release");
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "pending") != NULL && strstr(RS.body, "released:") == NULL);   /* not "released" before the wipe ran */

    /* the page: Bluetooth line, large 409 banner with what to do, polls the result after the POST */
    CN_ASSERT(strstr(cn_web_html, "id='bl'") != NULL && strstr(cn_web_html, "id='rbn' class='ban'") != NULL);
    CN_ASSERT(strstr(cn_web_css, ".ban{") != NULL && strstr(cn_web_css, "font-size:20px") != NULL);
    CN_ASSERT(strstr(cn_web_js, "r.status==409") == NULL && strstr(cn_web_js, "set a WiFi passphrase first") == NULL);
    CN_ASSERT(strstr(cn_web_html, "Only works while the network is protected") == NULL);
    /* 2026-12-09: the tile age line and the value line keep a fixed height (no jumping on small screens) */
    tile_css_pins();                                                                                                     /* 2026-12-10q: fixed-height tiles (replaces the 10l "note wraps" / "min-height" pins) */
    CN_ASSERT(strstr(cn_web_js, "function bt(") != NULL && strstr(cn_web_js, "paired (gen ") != NULL && strstr(cn_web_js, "pairing open, ") != NULL);
    CN_ASSERT(strstr(cn_web_js, "function rel(") != NULL && strstr(cn_web_js, "'Release FAILED") != NULL && strstr(cn_web_js, "release=='pending'") != NULL);
}

/* 2026-12-09e S6: the park hold is tracked while the owner switch is off, so 0x24 mode 1 / 2 inside the hold brings the AP up (spec B.1, WIRE 3.1)
 * and outside it does not. (Old code: park_ref was false at an owner-off boot and never updated in the owner-off branch: mode 1 / 2 did nothing.) */
static void t_perm_owner_off_park_hold(void)
{
    cn_ota_env_t aw = env_awake(), pk = env_parked();
    /* boot with the switch off (power-on / CAN wake): AP down, the hold runs from the boot */
    cn_webwin_init(&W);
    cn_webwin_owner_init(&W, true, false);
    cn_webwin_set_permanent(&W, T, HOLD_MS, true);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 1000u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT(cn_webwin_set_owner(&W, T + 60000u, CN_WEB_MODE_ON));      /* inside the hold: up */
    cn_webwin_tick(&W, T + 60100u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* the same with "on once" */
    cn_webwin_init(&W);
    cn_webwin_owner_init(&W, true, false);
    cn_webwin_set_permanent(&W, T, HOLD_MS, true);
    CN_ASSERT(cn_webwin_set_owner(&W, T + 60000u, CN_WEB_MODE_ONCE));
    cn_webwin_tick(&W, T + 60100u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* past the hold: nothing opens, the request is spent */
    cn_webwin_init(&W);
    cn_webwin_owner_init(&W, true, false);
    cn_webwin_set_permanent(&W, T, HOLD_MS, true);
    cn_webwin_tick(&W, T + 1000u, false, &pk);
    cn_webwin_tick(&W, T + HOLD_MS + 5000u, false, &pk);
    CN_ASSERT(cn_webwin_set_owner(&W, T + HOLD_MS + 6000u, CN_WEB_MODE_ON));
    cn_webwin_tick(&W, T + HOLD_MS + 6100u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    /* switch off while the car runs, the car parks: the hold counts from the last awake tick, also with the switch off */
    cn_webwin_init(&W);
    cn_webwin_owner_init(&W, true, false);
    cn_webwin_set_permanent(&W, T, HOLD_MS, false);                     /* timer-wake boot: no hold from the boot */
    cn_webwin_tick(&W, T + 1000u, false, &aw);                          /* the car is awake (a wake rise does not open it: switch off) */
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 100000u, false, &aw);
    cn_webwin_tick(&W, T + 101000u, false, &pk);                        /* parked */
    CN_ASSERT(cn_webwin_set_owner(&W, T + 160000u, CN_WEB_MODE_ONCE));
    cn_webwin_tick(&W, T + 160100u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);                                      /* inside the hold of 100 s + 300 min */
    cn_webwin_init(&W);
    cn_webwin_owner_init(&W, true, false);
    cn_webwin_set_permanent(&W, T, HOLD_MS, false);
    cn_webwin_tick(&W, T + 100000u, false, &aw);
    cn_webwin_tick(&W, T + 101000u, false, &pk);
    cn_webwin_tick(&W, T + 100000u + HOLD_MS + 5000u, false, &pk);
    CN_ASSERT(cn_webwin_set_owner(&W, T + 100000u + HOLD_MS + 6000u, CN_WEB_MODE_ON));
    cn_webwin_tick(&W, T + 100000u + HOLD_MS + 6100u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);                                     /* past the hold: stays off */
    /* mode 2 with the car asleep and past the hold: nothing opens now; "once" stays armed for the next car wake (not a restart: documented in WIRE 3.1) */
    CN_ASSERT(W.once == false);
    CN_ASSERT(cn_webwin_set_owner(&W, T + 100000u + HOLD_MS + 7000u, CN_WEB_MODE_ONCE));
    cn_webwin_tick(&W, T + 100000u + HOLD_MS + 7100u, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, T + 100000u + HOLD_MS + 8000u, false, &aw);      /* the car wakes: it opens */
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
}

/* ---------------------------------------------------------------- owner switch (BLE Control 0x24, 2026-12-09d) */
static void t_perm_owner_switch(void)
{
    cn_ota_env_t aw = env_awake(), pk = env_parked(), low = env_awake();
    low.v12_mv = 11500;
    /* mode 1 (normal rules) is exactly the old behaviour: the park hold tests above run with owner_off = false */
    perm_init(true, HOLD_MS);
    CN_ASSERT(!W.owner_off && !W.once);
    CN_ASSERT(strcmp(cn_webwin_owner_name(&W), "on") == 0);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* OFF while ON: closes with reason OWNER and the normal grace, then OFF */
    CN_ASSERT(cn_webwin_set_owner(&W, T + 10u, CN_WEB_MODE_OFF));
    CN_ASSERT(strcmp(cn_webwin_owner_name(&W), "off") == 0);
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_OWNER);
    CN_ASSERT(cn_webwin_ap_wanted(&W));                                  /* the grace period: the page can still be told */
    cn_webwin_tick(&W, T + 10u + CN_WEB_GRACE_MS, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT(!cn_webwin_ap_wanted(&W));
    /* a car wake rise does not reopen it, also not after a park and a new wake */
    uint32_t t = T + 100000u;
    cn_webwin_tick(&W, t, false, &pk);
    cn_webwin_tick(&W, t + 1000u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, t + 2000u, false, &pk);
    cn_webwin_tick(&W, t + 3000u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    /* mode 1 while the car is awake: opens at the next tick */
    CN_ASSERT(cn_webwin_set_owner(&W, t + 4000u, CN_WEB_MODE_ON));
    CN_ASSERT(strcmp(cn_webwin_owner_name(&W), "on") == 0);
    cn_webwin_tick(&W, t + 4100u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT(!W.want_open);
    /* OFF, then "once" (mode 2) while the car is parked past the hold: nothing opens, the once flag waits for the next wake */
    CN_ASSERT(cn_webwin_set_owner(&W, t + 5000u, CN_WEB_MODE_OFF));
    cn_webwin_tick(&W, t + 5000u + CN_WEB_GRACE_MS, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_tick(&W, t + 6000u, false, &pk);
    cn_webwin_tick(&W, t + 6000u + HOLD_MS + 1000u, false, &pk);
    CN_ASSERT(cn_webwin_set_owner(&W, t + 7000u + HOLD_MS, CN_WEB_MODE_ONCE));
    CN_ASSERT(strcmp(cn_webwin_owner_name(&W), "once") == 0);
    CN_ASSERT(W.owner_off && W.once);                                     /* the stored setting stays off */
    cn_webwin_tick(&W, t + 7100u + HOLD_MS, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT(!W.want_open);                                              /* the park rules did not want it */
    uint32_t t2 = t + 8000u + HOLD_MS;
    cn_webwin_tick(&W, t2, false, &aw);                                   /* the car wakes: "once" opens it */
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* it runs under the normal park rules, and when it closes by its own rules the once flag is gone */
    cn_webwin_tick(&W, t2 + 1000u, false, &pk);
    cn_webwin_tick(&W, t2 + 1000u + HOLD_MS, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_PARKED);
    cn_webwin_tick(&W, t2 + 1000u + HOLD_MS + CN_WEB_GRACE_MS, false, &pk);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT(!W.once);
    CN_ASSERT(strcmp(cn_webwin_owner_name(&W), "off") == 0);
    cn_webwin_tick(&W, t2 + 2000u + HOLD_MS + CN_WEB_GRACE_MS, false, &aw);   /* next wake: stays off again */
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    /* "once" while the car is awake right now: opens at once, V12 low still wins over it */
    CN_ASSERT(cn_webwin_set_owner(&W, t2 + 99000u, CN_WEB_MODE_ONCE));
    cn_webwin_tick(&W, t2 + 99100u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    for (uint32_t tl = 99200u; tl <= 102200u; tl += 100u) {              /* 10r (F2): 3 s of continuous low */
        cn_webwin_tick(&W, t2 + tl, false, &low);
    }
    CN_ASSERT_EQ(W.st, CN_WEB_CLOSING);
    CN_ASSERT_EQ(W.reason, CN_WEB_CLOSE_V12_LOW);
    cn_webwin_tick(&W, t2 + 102200u + CN_WEB_GRACE_MS, false, &low);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT(!W.once);                                                   /* closed by its own rules: the once flag is spent */
    /* mode 2 while low V12 holds: not opened */
    CN_ASSERT(cn_webwin_set_owner(&W, t2 + 103000u, CN_WEB_MODE_ONCE));
    cn_webwin_tick(&W, t2 + 103100u, false, &low);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT(!W.want_open);
    /* an invalid mode changes nothing */
    CN_ASSERT(!cn_webwin_set_owner(&W, t2 + 103200u, 3u));
    /* OFF, then "once" again before the grace ended: not lost, it opens after the grace */
    perm_init(true, HOLD_MS);
    cn_webwin_tick(&W, T + 100u, false, &aw);
    CN_ASSERT(cn_webwin_set_owner(&W, T + 200u, CN_WEB_MODE_OFF));
    CN_ASSERT(cn_webwin_set_owner(&W, T + 300u, CN_WEB_MODE_ONCE));
    cn_webwin_tick(&W, T + 200u + CN_WEB_GRACE_MS, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT(W.once);
    cn_webwin_tick(&W, T + 300u + CN_WEB_GRACE_MS, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* boot: stored off -> starts OFF (also after a power-on boot), once (2-power-cycle gesture) -> starts ON */
    cn_webwin_init(&W);
    cn_webwin_owner_init(&W, true, false);
    cn_webwin_set_permanent(&W, 1000u, HOLD_MS, true);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    CN_ASSERT(!cn_webwin_ap_wanted(&W));
    cn_webwin_tick(&W, 2000u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
    cn_webwin_init(&W);
    cn_webwin_owner_init(&W, true, true);
    cn_webwin_set_permanent(&W, 1000u, HOLD_MS, true);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    CN_ASSERT(strcmp(cn_webwin_owner_name(&W), "once") == 0);
    cn_webwin_init(&W);
    cn_webwin_owner_init(&W, false, false);                               /* gesture 3 (woff erased) or default: as before */
    cn_webwin_set_permanent(&W, 1000u, HOLD_MS, false);
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);                                       /* timer wake: waits for the car */
    cn_webwin_tick(&W, 2000u, false, &pk);
    cn_webwin_tick(&W, 3000u, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
    /* the windowed mode has no owner switch effect on the window */
    cn_webwin_init(&W);
    CN_ASSERT(cn_webwin_set_owner(&W, 1000u, CN_WEB_MODE_OFF));
    CN_ASSERT_EQ(W.st, CN_WEB_OFF);
}

/* /api/status: web.owner, and no endpoint switches the AP off (a visitor of the open AP must not lock the owner out) */
static void t_perm_owner_status_and_no_http_switch(void)
{
    perm_web();
    call("GET", "/api/status", NULL, false);
    CN_ASSERT(strstr(RS.body, "\"owner\":\"on\"") != NULL && strstr(RS.body, "\"mode\":\"permanent\"") != NULL);
    (void)cn_webwin_set_owner(&WEB.win, 2000u, CN_WEB_MODE_OFF);
    call("GET", "/api/status", NULL, false);
    CN_ASSERT(strstr(RS.body, "\"owner\":\"off\"") != NULL && strstr(RS.body, "\"state\":\"closing\"") != NULL);
    (void)cn_webwin_set_owner(&WEB.win, 2100u, CN_WEB_MODE_ONCE);
    call("GET", "/api/status", NULL, false);
    CN_ASSERT(strstr(RS.body, "\"owner\":\"once\"") != NULL);
    /* the candidates a client could try are 404 / 405 and change nothing */
    perm_web();
    static const char *const paths[] = { "/api/web", "/api/web/off", "/api/wifi/off", "/api/ap", "/api/ap/off", "/api/owner", "/api/bt", "/api/switch" };
    for (size_t i = 0; i < sizeof paths / sizeof paths[0]; i++) {
        call("POST", paths[i], "mode=0", false);
        CN_ASSERT(RS.status == 404 || RS.status == 405);
        call("POST", paths[i], NULL, false);
        CN_ASSERT(RS.status == 404 || RS.status == 405);
        CN_ASSERT(!WEB.win.owner_off && !WEB.win.once);
        CN_ASSERT_EQ(WEB.win.st, CN_WEB_ON);
    }
    CN_ASSERT(strstr(cn_web_js, "api/web") == NULL && strstr(cn_web_js, "owner") == NULL);   /* the page has no switch either */
}

/* the pure decisions behind main/ota_web.c: boot (stored setting, 2 / 3 power cycles) and the request from BLE Control 0x24 */
static void t_perm_owner_boot_and_apply(void)
{
    cn_web_owner_boot_t b = cn_web_owner_boot(false, false, false);
    CN_ASSERT(!b.owner_off && !b.once && !b.erase_stored);                /* default: on */
    b = cn_web_owner_boot(true, false, false);
    CN_ASSERT(b.owner_off && !b.once && !b.erase_stored);                 /* stored off survives the reboot */
    b = cn_web_owner_boot(true, true, false);
    CN_ASSERT(b.owner_off && b.once && !b.erase_stored);                  /* 2 power cycles: on once for this boot, the stored value stays */
    b = cn_web_owner_boot(false, true, false);
    CN_ASSERT(!b.owner_off && !b.once && !b.erase_stored);                /* gesture with the web on: nothing to do */
    b = cn_web_owner_boot(true, false, true);
    CN_ASSERT(!b.owner_off && !b.once && b.erase_stored);                 /* 3 power cycles: woff erased, web on */
    b = cn_web_owner_boot(true, true, true);
    CN_ASSERT(!b.owner_off && !b.once && b.erase_stored);
    b = cn_web_owner_boot(false, false, true);
    CN_ASSERT(!b.owner_off && !b.once && !b.erase_stored);                /* nothing stored: nothing to erase */

    cn_ota_env_t aw = env_awake();
    perm_init(true, HOLD_MS);
    cn_web_owner_result_t r = cn_web_owner_apply(&W, T, 0u, true);        /* OFF during an upload / OTA session: refused, nothing changes */
    CN_ASSERT_EQ(r.res, CN_WEB_OWN_BUSY);
    CN_ASSERT(!r.store && !r.cancel_poll);
    CN_ASSERT(!W.owner_off && W.st == CN_WEB_ON);
    r = cn_web_owner_apply(&W, T, 1u, true);                              /* ON / ONCE stay allowed while busy */
    CN_ASSERT_EQ(r.res, CN_WEB_OWN_APPLIED);
    CN_ASSERT(r.store && !r.stored_off && !r.cancel_poll);
    r = cn_web_owner_apply(&W, T, 3u, false);
    CN_ASSERT_EQ(r.res, CN_WEB_OWN_BAD);
    CN_ASSERT(!r.store && !W.owner_off);
    r = cn_web_owner_apply(&W, T + 10u, 0u, false);                       /* OFF: stored, the page batch is cancelled, the window closes */
    CN_ASSERT_EQ(r.res, CN_WEB_OWN_APPLIED);
    CN_ASSERT(r.store && r.stored_off && r.cancel_poll);
    CN_ASSERT(W.owner_off && W.st == CN_WEB_CLOSING && W.reason == CN_WEB_CLOSE_OWNER);
    r = cn_web_owner_apply(&W, T + 20u, 2u, false);                       /* ONCE: not stored, no poll cancel */
    CN_ASSERT_EQ(r.res, CN_WEB_OWN_APPLIED);
    CN_ASSERT(!r.store && !r.cancel_poll && W.once && W.owner_off);
    cn_webwin_tick(&W, T + 10u + CN_WEB_GRACE_MS, false, &aw);
    cn_webwin_tick(&W, T + 20u + CN_WEB_GRACE_MS, false, &aw);
    CN_ASSERT_EQ(W.st, CN_WEB_ON);
}

static void t_perm_dispatch(void)
{
    perm_web();
    call("GET", "/api/status", NULL, false);                             /* no token in the permanent mode */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(strstr(RS.body, "\"mode\":\"permanent\"") != NULL && strstr(RS.body, "\"ap\":\"open\"") != NULL);
    CN_ASSERT(strstr(RS.body, "\"ssid\":\"CarNav-1A2B\"") != NULL && strstr(RS.body, "\"park_hold_min\":300") != NULL);
    call("GET", "/api/values", NULL, false);
    CN_ASSERT_EQ(RS.status, 200);
    call("POST", "/api/poll", NULL, false);                              /* permanent mode: no token, the same rate limit */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_poll_start_n, 1);
    call("POST", "/api/poll", NULL, false);
    CN_ASSERT(strstr(RS.body, "\"busy\":true") != NULL);
    CN_ASSERT_EQ(g_poll_n, 1);
    call("GET", "/api/poll", NULL, false);
    CN_ASSERT_EQ(RS.status, 405);
    call("POST", "/api/log/set", "level=debug", false);                  /* the log switches work without a token */
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(WEB.log.level, CN_WL_DEBUG);
    /* the Host / Origin / Referer rules are unchanged (DNS rebinding, cross-site requests) */
    cn_web_req_t r = rq("GET", "/api/status");
    r.host = "evil.example";
    cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
    CN_ASSERT_EQ(RS.status, 403);
    r = rq("POST", "/api/log/clear");
    r.origin = "http://evil.example";
    cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
    CN_ASSERT_EQ(RS.status, 403);
    r = rq("POST", "/api/log/clear");
    r.referer = "http://evil.example/";
    cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
    CN_ASSERT_EQ(RS.status, 403);
    /* wrong tokens are ignored: no lockout in the permanent mode */
    for (int i = 0; i < 5; i++) {
        r = rq("GET", "/api/status");
        r.token = "nope";
        cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
        CN_ASSERT_EQ(RS.status, 200);
    }
    CN_ASSERT_EQ(WEB.win.st, CN_WEB_ON);
    /* the owner passphrase: validated, stored through the glue, never echoed */
    r = rq("POST", "/api/wifi/psk");
    r.body = "short";
    r.body_len = 5;
    cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
    CN_ASSERT_EQ(RS.status, 400);
    CN_ASSERT_EQ(g_psk_calls, 0);
    r.body = "S3cret pass";
    r.body_len = 11;
    cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_psk_calls, 1);
    CN_ASSERT(g_psk_len == 11 && memcmp(g_psk, "S3cret pass", 11) == 0);
    CN_ASSERT(strstr(RS.body, "S3cret") == NULL);
    call("GET", "/api/status", NULL, false);
    CN_ASSERT(strstr(RS.body, "\"ap\":\"protected\"") != NULL && strstr(RS.body, "S3cret") == NULL);
    r.body = NULL;
    r.body_len = 0;                                                      /* empty: back to the open AP */
    cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(g_psk_calls == 2 && g_psk_len == 0 && !WEB.win.ap_protected);
    r = rq("POST", "/api/wifi/psk");
    r.origin = "http://evil.example";                                   /* cross-site: refused before the body is looked at */
    r.body = "12345678";
    r.body_len = 8;
    cn_web_handle(&WEB, &r, RB, sizeof RB, T, &RS);
    CN_ASSERT_EQ(RS.status, 403);
    CN_ASSERT_EQ(g_psk_calls, 2);
    call("GET", "/api/wifi/psk", NULL, false);
    CN_ASSERT_EQ(RS.status, 405);
    /* AP off (park hold over): nothing is served */
    cn_ota_env_t pk = env_parked();
    cn_webwin_tick(&WEB.win, 1000u + HOLD_MS, false, &pk);
    cn_webwin_tick(&WEB.win, 1000u + HOLD_MS + CN_WEB_GRACE_MS, false, &pk);
    call("GET", "/api/status", NULL, false);
    CN_ASSERT_EQ(RS.status, 423);
}

static cn_web_req_t raw_rq(uint32_t clen)
{
    cn_web_req_t r = rq("POST", "/update");
    r.ctype = "application/octet-stream";
    r.has_clen = true;
    r.clen = clen;
    return r;
}

static void t_perm_raw_update_check(void)
{
    uint16_t why = 0;
    cn_ota_env_t pk = env_parked(), e;
    perm_web();
    cn_web_req_t r = raw_rq(900000u);
    CN_ASSERT(cn_web_is_raw_update(&r));
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 0);    /* parked: allowed, no token */
    CN_ASSERT_EQ(why, 0);
    /* 2026-12-04: accepted while the car is awake / the bus is busy / V12 is 13..15 V; refused (409 + reason) only while the
     * adapter itself transmits or V12 is below 12.0 V */
    static const uint16_t run_mv[] = { 12700, 13000, 13600, 14700, 15000 };
    for (size_t i = 0; i < sizeof run_mv / sizeof run_mv[0]; i++) {
        e = env_awake();
        e.v12_mv = run_mv[i];
        e.bus_rate_1s = 10;
        why = 0;
        CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &e, T, &why), 0);
        CN_ASSERT_EQ(why, 0);
    }
    e = pk;
    e.polling = true;
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &e, T, &why), 409);
    CN_ASSERT_EQ(why, CN_OTA_ERR_BUS_ACTIVE);
    e = env_awake();
    e.gate_open = true;
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &e, T, &why), 409);
    CN_ASSERT_EQ(why, CN_OTA_ERR_BUS_ACTIVE);
    e = pk;
    e.v12_mv = 11900;
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &e, T, &why), 409);
    CN_ASSERT_EQ(why, CN_OTA_ERR_V12_LOW);
    /* size / type / method / Host / Origin limits */
    r = raw_rq(CN_WEB_RAW_MAX_IMAGE + 1u);
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 413);
    r = raw_rq(CN_WEB_RAW_MIN_IMAGE - 1u);
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 400);
    r = raw_rq(CN_WEB_RAW_MAX_IMAGE);
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 0);
    r = raw_rq(900000u);
    r.has_clen = false;
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 411);
    r = raw_rq(900000u);
    r.ctype = "application/x-www-form-urlencoded";                       /* a cross-site form post */
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 415);
    r = raw_rq(900000u);
    r.method = "GET";
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 405);
    r = raw_rq(900000u);
    r.host = "evil.example";
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 403);
    r = raw_rq(900000u);
    r.origin = "http://evil.example";
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 403);
    /* AP not on: 423 */
    cn_webwin_close(&WEB.win, T, CN_WEB_CLOSE_USER);
    r = raw_rq(900000u);
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 423);
    /* the windowed mode has no raw update at all (signed packages only), whatever the token */
    web_open();
    r = raw_rq(900000u);
    r.token = WEB.win.token;
    CN_ASSERT_EQ(cn_web_raw_update_check(&WEB, &r, &pk, T, &why), 404);
}

static void t_perm_status_json(void)
{
    char b[4096];
    cn_ota_env_t aw = env_awake(), pk = env_parked();
    in_init(false);
    perm_init(true, HOLD_MS);
    strcpy(W.ssid, "CarNav-1A2B");
    cn_webwin_tick(&W, T + 100u, false, &aw);
    size_t n = cn_web_status_json(&W, &IN, T + 100u, b, sizeof b);
    CN_ASSERT(n > 0 && strstr(b, "\"car_awake\":true") != NULL && strstr(b, "\"park_left_s\":null") != NULL);
    cn_webwin_tick(&W, T + 200u, false, &pk);
    n = cn_web_status_json(&W, &IN, T + 200u + 60000u, b, sizeof b);
    CN_ASSERT(n > 0 && strstr(b, "\"car_awake\":false") != NULL && strstr(b, "\"park_left_s\":17940") != NULL);
    W.ap_protected = true;
    n = cn_web_status_json(&W, &IN, T + 300u, b, sizeof b);
    CN_ASSERT(n > 0 && strstr(b, "\"ap\":\"protected\"") != NULL && strstr(b, "\"mode\":\"permanent\"") != NULL);
    /* the windowed mode says so */
    open_ok();
    n = cn_web_status_json(&W, &IN, T, b, sizeof b);
    CN_ASSERT(n > 0 && strstr(b, "\"mode\":\"window\"") != NULL && strstr(b, "park_") == NULL);
}

static void t_wifi_opcode_contract(void)
{
    /* CONTRACT v4: opcode 0x06 is well-formed with exactly 1 byte (ATT 0x80 otherwise); 0x07 and 0x00 stay malformed */
    uint8_t b[2] = { CN_OTA_OP_WIFI_ON, 0 };
    CN_ASSERT_EQ(cn_ota_ctl_wellformed(b, 1), 0);
    CN_ASSERT_EQ(cn_ota_ctl_wellformed(b, 2), CN_OTA_ATT_MALFORMED);
    b[0] = 0x07;
    CN_ASSERT_EQ(cn_ota_ctl_wellformed(b, 1), CN_OTA_ATT_MALFORMED);
    b[0] = 0x00;
    CN_ASSERT_EQ(cn_ota_ctl_wellformed(b, 1), CN_OTA_ATT_MALFORMED);
    CN_ASSERT_EQ(CN_WEB_OP_WIFI_ON, 6);
    /* the OTA core itself never executes it: a build without the web UI answers 0x0150 and changes no state */
    CN_ASSERT(load_pkg("big_k2_v7.hex"));
    load_keys();
    ota_setup(KEYS, 1, 0);
    uint8_t op = CN_OTA_OP_WIFI_ON;
    cn_ota_on_control(&O, &op, 1, &OE, 247, UT);
    CN_ASSERT_EQ(O.state, CN_OTA_ST_IDLE);
    CN_ASSERT_EQ(F.begin, 0);
    CN_ASSERT_EQ(n_resp, 1);
}

/* ================================================================ main */

/* ---- 2026-12-10l (screenshot review 2026-12-10, firmware tests T7..T10) ---- */

/* T7: worst-case size of /api/values: all 34 signals with the biggest in-range value, the biggest age */
static void fill_all(bool max)
{
    in_init(true);
    IN.now_ms = 4294967000u;
    for (unsigned id = 1; id < 0x30u; id++) {
        const cn_sigdef_t *d = cn_sig_find((uint8_t)id);
        if (d == NULL) {
            continue;
        }
        (void)cn_sigstore_update(&IN.sig, (uint8_t)id, max ? d->max_raw : d->min_raw, CN_SRC_UDS, 1u);
    }
}

static void t_worst_case_sizes(void)
{
    char b[CN_WEB_RESP_MAX];
    for (unsigned m = 0; m < 2u; m++) {
        fill_all(m != 0u);
        size_t n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
        CN_ASSERT(n > 0 && n < CN_WEB_RESP_MAX - 1024u);                         /* at least 1 KB of spare room in the response buffer */
        CN_ASSERT_EQ(count_sub(b, "\"id\":"), 34);
    }
    web_open();
    T = 100000;
    cn_web_cells_t *c = &WEB.in.cells;
    c->state = 2;
    c->count = 108;
    c->attempted = 108;
    c->complete = true;
    c->have = true;
    c->t_ms = 90000;
    for (unsigned i = 0; i < 108u; i++) {
        c->mv[i] = (uint16_t)(4299u - i % 3u);                                   /* 4 digits each: the longest case */
    }
    WEB.in.now_ms = 94200;
    call("GET", "/api/cells", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT(RS.len < CN_WEB_RESP_MAX - 1024u);
}

/* T8: the "text" of every listed signal at its minimum and maximum equals an independently computed string, is shorter than 32 and equals "v" */
static void t_text_matches_raw_over_the_full_range(void)
{
    char b[CN_WEB_RESP_MAX];
    unsigned checked = 0;
    for (unsigned m = 0; m < 2u; m++) {
        fill_all(m != 0u);
        CN_ASSERT(cn_web_values_json(&IN, IN.now_ms, b, sizeof b) > 0);
        for (unsigned id = 1; id < 0x30u; id++) {
            const cn_sigdef_t *d = cn_sig_find((uint8_t)id);
            const cn_sigentry_t *e = &IN.sig.e[id];
            if (d == NULL || !e->seen || e->state != CN_Q_VALID) {
                continue;
            }
            char key[64];
            (void)snprintf(key, sizeof key, "\"name\":\"%s\"", d->name);
            const char *o = strstr(b, key);
            if (o == NULL) {
                continue;                                                        /* reserved ids (no DID on the car) are not listed */
            }
            int64_t raw = m != 0u ? d->max_raw : d->min_raw;
            int64_t a = raw < 0 ? -raw : raw;
            int64_t div = d->raw_per_unit == 0u ? 1 : d->raw_per_unit;
            unsigned dec = div == 10 ? 1u : div == 100 ? 2u : div == 1000 ? 3u : 0u;
            char want[64];
            if (dec == 0u) {
                (void)snprintf(want, sizeof want, "%s%lld", raw < 0 ? "-" : "", (long long)(a / div));
            } else {
                (void)snprintf(want, sizeof want, "%s%lld.%0*lld", raw < 0 ? "-" : "", (long long)(a / div), (int)dec, (long long)(a % div));
            }
            char full[160];
            (void)snprintf(full, sizeof full, "\"text\":\"%s\",\"v\":%s", want, want);
            const char *end = strstr(o + 1, "\"name\":");
            const char *f = strstr(o, full);
            CN_ASSERT(f != NULL && (end == NULL || f < end));
            CN_ASSERT(strlen(want) < 32u);
            checked++;
        }
    }
    CN_ASSERT(checked >= 60u);                                                   /* about 34 signals x 2, a few skipped when the extreme is the "not available" marker */
}

/* T9: every listed signal has a real label (never "?"), at most 27 characters, complete in the document, and the expected unit for the main ones */
static void t_labels_and_units_are_complete(void)
{
    char b[CN_WEB_RESP_MAX];
    fill_all(false);
    CN_ASSERT(cn_web_values_json(&IN, IN.now_ms, b, sizeof b) > 0);
    int labels = 0;
    for (const char *p = strstr(b, "\"label\":\""); p != NULL; p = strstr(p + 1, "\"label\":\"")) {
        const char *q = p + 9;
        const char *e = strchr(q, '"');
        CN_ASSERT(e != NULL);
        size_t n = (size_t)(e - q);
        CN_ASSERT(n >= 2u && n <= 27u);
        CN_ASSERT(!(n == 1u && q[0] == '?'));
        CN_ASSERT(e[1] == ',' && strncmp(e + 2, "\"unit\":\"", 8) == 0);          /* the label is followed by its unit: nothing was cut */
        labels++;
    }
    CN_ASSERT_EQ(labels, 34);
    static const struct { const char *name, *unit; } u[] = {
        { "SOC_DISPLAY", "%" }, { "HV_POWER", "kW" }, { "CHARGE_POWER", "kW" }, { "V12_CAR", "V" }, { "ODOMETER", "km" }, { "SPEED", "km/h" }, { "HV_CURRENT", "A" },
    };
    for (unsigned i = 0; i < sizeof u / sizeof u[0]; i++) {
        char key[96];
        (void)snprintf(key, sizeof key, "\"name\":\"%s\"", u[i].name);
        const char *o = strstr(b, key);
        CN_ASSERT(o != NULL);
        char want[32];
        (void)snprintf(want, sizeof want, "\"unit\":\"%s\"", u[i].unit);
        const char *w = strstr(o, want);
        const char *nx = strstr(o + 1, "\"name\":");
        CN_ASSERT(w != NULL && (nx == NULL || w < nx));
    }
}

/* T10: the page rules of the screenshot review as string checks on the page script and style */
static void t_page_display_rules(void)
{
    CN_ASSERT(strstr(cn_web_js, "['HV power',['HV_POWER'],0,1]") != NULL && strstr(cn_web_js, "['12 V battery',['V12_CAR'],0,2]") != NULL);
    CN_ASSERT(strstr(cn_web_js, "['Speed',['SPEED'],0,0]") != NULL && strstr(cn_web_js, "['Odometer',['ODOMETER'],0,0,1]") != NULL);    /* odometer: 0 decimals, floor */
    CN_ASSERT(strstr(cn_web_js, "['Charge (displayed)',['SOC_DISPLAY'],0,1]") != NULL && strstr(cn_web_js, "['12 V charge (est.)',['V12_SOC_EST'],0,0]") != NULL);
    CN_ASSERT(strstr(cn_web_js, "MD={HV_VOLTAGE:0,HV_CURRENT:1,V12_ADAPTER:2}") != NULL);
    CN_ASSERT(strstr(cn_web_js, "Math.floor(nv(ei)/1000)") != NULL && strstr(cn_web_js, "Math.floor(nv(eo)/1000)") != NULL);        /* energy totals floor */
    CN_ASSERT(strstr(cn_web_js, "Math.round(sa") == NULL && strstr(cn_web_js, "Math.round(a/") == NULL);   /* ages are floored */
    CN_ASSERT(strstr(cn_web_js, "agt(sa)") != NULL && strstr(cn_web_js, "function agt(a){return a<60000?Math.floor(a/1000)+' s ago':Math.floor(a/60000)+' min ago'}") != NULL);
    CN_ASSERT(strstr(cn_web_js, "\\u2013") != NULL && strstr(cn_web_js, "t0.text+' - '") == NULL && strstr(cn_web_js, "join(' / ')") == NULL);   /* range: en dash, no spaces */
    CN_ASSERT(strstr(cn_web_js, "toFixed(3)") != NULL && strstr(cn_web_js, "f1(nv(ei)") == NULL);
    tile_css_pins();                                                                                                      /* 10q: the note is ONE line, cut with an ellipsis (the age comes first), never wrapped */
    CN_ASSERT(strstr(cn_web_css, "overflow-wrap:anywhere") == NULL);               /* a number never breaks between digits */
    CN_ASSERT(strstr(cn_web_css, ".tl.x{grid-column:1/-1}") != NULL);                                                                /* Spread on a phone (2 columns; 10q: the 600 px breakpoint) */
    CN_ASSERT(strstr(cn_web_js, "{x:1,c:d!==null") != NULL);
    CN_ASSERT(strstr(cn_web_js, "' A':'Not charging'") != NULL && strstr(cn_web_js, "into the pack") == NULL);                           /* short note: the age stays visible */
    CN_ASSERT(strstr(cn_web_js, "a:on?'estimating':'not charging'") != NULL);                                                            /* review C6 */
    CN_ASSERT(strstr(cn_web_js, "'press Start'") != NULL && strstr(cn_web_js, "'no valid reading'") != NULL);                           /* a dash always has a reason (10q: "press Start", the app's wording) */
    CN_ASSERT(strstr(cn_web_html, "Press Start to read the charging values") != NULL);
}

/* 2026-12-10l: POST /api/job/cancel: no input, always allowed (car asleep included), only the cancel hook, forgets the rate limit of the start routes */
static void t_job_cancel_route(void)
{
    web_open();
    call("GET", "/api/job/cancel", NULL, true);
    CN_ASSERT_EQ(RS.status, 405);
    call("POST", "/api/job/cancel", NULL, false);
    CN_ASSERT(RS.status == 401 || RS.status == 403);                         /* the token / window rules apply like to every request */
    CN_ASSERT_EQ(g_cancel_n, 0);
    call("POST", "/api/job/cancel", "ecu=2&kind=1&x=%00", true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_cancel_n, 1);
    CN_ASSERT_EQ(g_job_n, 0);                                                /* it starts nothing */
    CN_ASSERT_EQ(g_poll_n, 0);
    WEB.env = env_dcdc_on();                                                 /* the car is not awake: the start routes refuse, the cancel does not */
    call("POST", "/api/dtc", "ecu=1", true);
    CN_ASSERT_EQ(RS.status, 409);
    call("POST", "/api/job/cancel", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_cancel_n, 2);
    WEB.env = env_car_awake();
    T += 100;
    call("POST", "/api/dtc", "ecu=1", true);                                 /* a read, then the user switches: the cancel forgets the 5 s limit */
    CN_ASSERT_EQ(RS.status, 200);
    T += 100;
    call("POST", "/api/dtc", "ecu=2", true);
    CN_ASSERT_EQ(RS.status, 429);
    call("POST", "/api/job/cancel", NULL, true);
    T += 100;
    call("POST", "/api/dtc", "ecu=2", true);
    CN_ASSERT_EQ(RS.status, 200);
    CN_ASSERT_EQ(g_job_dtc_n, 2);
    WEB.on_cancel = NULL;                                                    /* no hook (a build without the poller): still answers */
    call("POST", "/api/job/cancel", NULL, true);
    CN_ASSERT_EQ(RS.status, 200);
}

/* 2026-12-10m: a silent bus with a recent UDS answer: the car is awake (car_state 2), the note says so; without evidence it is asleep and the note is the old one */
static void t_values_note_follows_the_car_evidence(void)
{
    char b[CN_WEB_RESP_MAX];
    in_init(false);
    IN.can_link = 1u;
    IN.car_state = 1u;
    CN_ASSERT(cn_web_values_json(&IN, IN.now_ms, b, sizeof b) > 0);
    CN_ASSERT(strstr(b, "\"car\":\"asleep\"") != NULL);
    CN_ASSERT(strstr(b, "no traffic on the CAN bus: nothing is being read") != NULL);
    IN.car_state = 2u;
    CN_ASSERT(cn_web_values_json(&IN, IN.now_ms, b, sizeof b) > 0);
    CN_ASSERT(strstr(b, "\"car\":\"awake, parked\"") != NULL);
    CN_ASSERT(strstr(b, "the car answered the adapter a moment ago (awake)") != NULL);
    CN_ASSERT(strstr(b, "nothing is being read") == NULL);
}

static const cn_test_case_t suite[] = {
    { "web_open_rules", t_open_rules },
    { "web_values_note_follows_the_car_evidence", t_values_note_follows_the_car_evidence },
    { "web_credentials", t_credentials },
    { "web_close_rules", t_close_rules },
    { "web_token_lockout", t_token_lockout },
    { "web_authorize", t_authorize },
    { "web_log_quiet_default", t_log_quiet_default },
    { "web_log_levels_cats", t_log_levels_cats },
    { "web_log_ring_tail_clear", t_log_ring_tail_clear },
    { "web_log_scrub", t_log_scrub },
    { "web_log_dlog", t_log_dlog },
    { "web_values_no_data", t_values_no_data },
    { "web_values_old_snapshot", t_values_old_snapshot },
    { "web_values_live", t_values_live },
    { "web_never_says_invalid", t_never_says_invalid },
    { "web_job_cancel_route", t_job_cancel_route },
    { "web_worst_case_sizes", t_worst_case_sizes },
    { "web_text_matches_raw_over_the_full_range", t_text_matches_raw_over_the_full_range },
    { "web_labels_and_units_are_complete", t_labels_and_units_are_complete },
    { "web_page_display_rules", t_page_display_rules },
    { "web_status_json", t_status_json },
    { "web_dispatch", t_dispatch },
    { "web_page_no_external", t_page_no_external },
    { "web_poll_endpoints", t_poll_endpoints },
    { "web_ev_poll_profile_is_an_enum", t_ev_poll_profile_is_an_enum },
    { "web_ev_poll_chg_needs_the_car_awake", t_ev_poll_chg_needs_the_car_awake },
    { "web_lock_gate_409_on_every_request_route", t_lock_gate_409_on_every_request_route },
    { "web_lock_gate_status_text", t_lock_gate_status_text },
    { "web_refusals_are_explicit_and_shown", t_refusals_are_explicit_and_shown },
    { "web_ev_cells_check_route", t_ev_cells_check_route },
    { "web_ev_dtc_route_takes_only_the_three_ecus", t_ev_dtc_route_takes_only_the_three_ecus },
    { "web_ev_bodies_are_ignored_and_the_window_closed_forwards_nothing", t_ev_bodies_are_ignored_and_the_window_closed_forwards_nothing },
    { "web_ev_fuzz_hooks_only_see_enum_values", t_ev_fuzz_hooks_only_see_enum_values },
    { "web_ev_cells_json", t_ev_cells_json },
    { "web_ev_dtc_json", t_ev_dtc_json },
    { "web_ev_dtc_more_and_status_restart_diagnosis", t_ev_dtc_more_and_status_restart_diagnosis },
    { "web_ev_dtc_status_decoded_active_first", t_ev_dtc_status_decoded_active_first },
    { "web_page_has_no_dead_tiles", t_page_has_no_dead_tiles },
    { "web_values_ids_are_the_contract_list", t_values_ids_are_the_contract_list },
    { "web_ev_values_has_profile_and_batch", t_ev_values_has_profile_and_batch },
    { "web_page_poll_buttons", t_page_poll_buttons },
    { "web_up_signed_ok", t_up_signed_ok },
    { "web_up_refusals", t_up_refusals },
    { "web_up_limits", t_up_limits },
    { "web_up_midway_aborts", t_up_midway_aborts },
    { "web_up_accepts_at_running_v12_and_restarts", t_up_accepts_at_running_v12_and_restarts },
    { "web_up_session_exclusion", t_up_session_exclusion },
    { "web_up_backpressure", t_up_backpressure },
    { "web_up_window", t_up_window },
    { "web_wifi_opcode_contract", t_wifi_opcode_contract },
    { "web_perm_park_hold", t_perm_park_hold },
    { "web_perm_wake_sources", t_perm_wake_sources },
    { "web_perm_v12_low", t_perm_v12_low },
    { "web_perm_wake_edge_is_not_swallowed", t_perm_wake_edge_is_not_swallowed },
    { "web_perm_v12_low_needs_three_seconds", t_perm_v12_low_needs_three_seconds },
    { "web_perm_radio_awake_evidence_opens_the_ap_after_a_timer_wake", t_perm_radio_awake_evidence_opens_the_ap_after_a_timer_wake },
    { "web_perm_level_reopen_while_awake", t_perm_level_reopen_while_awake },
    { "web_perm_page_close_hold_keeps_the_adapter_awake_until_the_ap_is_back", t_perm_page_close_hold_keeps_the_adapter_awake_until_the_ap_is_back },
    { "web_perm_page_close_is_a_radio_restart_while_awake", t_perm_page_close_is_a_radio_restart_while_awake },
    { "web_status_json_restart_and_refusal_diagnostics", t_status_json_restart_and_refusal_diagnostics },
    { "web_perm_psk_valid", t_perm_psk_valid },
    { "web_perm_raw_interlock", t_perm_raw_interlock },
    { "web_perm_release_bond", t_perm_release_bond },
    { "web_ble_status_and_release_page", t_ble_status_and_release_page },
    { "web_perm_dispatch", t_perm_dispatch },
    { "web_perm_raw_update_check", t_perm_raw_update_check },
    { "web_perm_status_json", t_perm_status_json },
    { "web_perm_owner_switch", t_perm_owner_switch },
    { "web_perm_owner_off_park_hold", t_perm_owner_off_park_hold },
    { "web_perm_owner_boot_and_apply", t_perm_owner_boot_and_apply },
    { "web_perm_owner_status_and_no_http_switch", t_perm_owner_status_and_no_http_switch },
};

static void out(const char *s)
{
    fputs(s, stdout);
}

static int dump(const char *dir)
{
    char b[CN_WEB_RESP_MAX], p[600];
    in_init(true);
    put("SOC_DISPLAY", 814, 98000);
    put("HV_CURRENT", -125, 99000);
    put("ODOMETER", 123456, 99000);
    cn_web_t w;
    cn_web_init(&w);
    w.in = IN;
    w.have_in = true;
    for (int k = 0; k < 3; k++) {
        size_t n = 0;
        if (k == 0) {
            n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
        } else if (k == 1) {
            IN.bus_read = false;
            IN.can_link = 4;
            n = cn_web_values_json(&IN, IN.now_ms, b, sizeof b);
        } else {
            n = cn_web_status_json(&w.win, &IN, IN.now_ms, b, sizeof b);
        }
        (void)snprintf(p, sizeof p, "%s/%s.json", dir, k == 0 ? "values_live" : k == 1 ? "values_nodata" : "status");
        FILE *f = fopen(p, "w");
        if (f == NULL || n == 0u) {
            return 2;
        }
        (void)fwrite(b, 1, n, f);
        (void)fclose(f);
    }
    /* permanent mode status + the served page files (test_web.sh: JSON validity, node --check app.js) */
    cn_webwin_set_permanent(&w.win, IN.now_ms, HOLD_MS, true);
    strcpy(w.win.ssid, "CarNav-1A2B");
    size_t n = cn_web_status_json(&w.win, &IN, IN.now_ms + 1000u, b, sizeof b);
    const char *files[4][2] = { { "status_perm.json", b }, { "app.js", cn_web_js }, { "index.html", cn_web_html }, { "app.css", cn_web_css } };
    for (int k = 0; k < 4; k++) {
        (void)snprintf(p, sizeof p, "%s/%s", dir, files[k][0]);
        FILE *f = fopen(p, "w");
        if (f == NULL || (k == 0 && n == 0u)) {
            return 2;
        }
        (void)fwrite(files[k][1], 1, k == 0 ? n : strlen(files[k][1]), f);
        (void)fclose(f);
    }
    return 0;
}

int main(int argc, char **argv)
{
    if (argc == 3 && strcmp(argv[1], "--dump") == 0) {
        return dump(argv[2]);
    }
    const cn_test_case_t *suites[] = { suite };
    size_t counts[] = { sizeof suite / sizeof suite[0] };
    cn_test_set_out(out);
    return cn_test_run(suites, counts, 1, argc > 1 ? argv[1] : NULL) == 0 ? 0 : 1;
}
