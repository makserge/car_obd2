/* SPDX-License-Identifier: Apache-2.0
 * Web UI request dispatcher: routes, authorisation (Host / Origin / token), log switches, JSON. No sockets, no ESP-IDF: the
 * glue (main/ota_web.c) parses the HTTP request into cn_web_req_t and sends cn_web_resp_t. Read-only except: log switches and
 * clear (RAM only), close window, REBOOT of an already activated image (cn_ota decides), and the streamed upload (cn_web_up);
 * in the permanent mode also the owner WPA2 passphrase (POST /api/wifi/psk), the gate of the raw update (POST /update) and the
 * bond release (POST /api/bond/release, body exactly "release"). Policy 2026-12-09: the bond release also works on an open AP, so
 * anyone who joins the open AP can release the bond and then pair within 10 minutes; the CAN gate and the read-only rules are
 * unaffected. */
#include <stdio.h>
#include <string.h>

#include "cn_web.h"

void cn_web_init(cn_web_t *w)
{
    memset(w, 0, sizeof *w);
    cn_webwin_init(&w->win);
    cn_weblog_init(&w->log);
    w->log_max = CN_WL_DEBUG;
}

bool cn_web_is_upload(const cn_web_req_t *rq)
{
    return rq != NULL && rq->method != NULL && rq->path != NULL && strcmp(rq->method, "PUT") == 0 &&
           strcmp(rq->path, "/api/ota/upload") == 0;
}

int cn_web_upload_check(cn_web_t *w, const cn_web_req_t *rq, uint32_t now)
{
    int st = cn_web_authorize(&w->win, rq, true, now);
    if (st != 0) {
        return st;
    }
    if (!cn_web_is_upload(rq)) {
        return 405;
    }
    if (rq->ctype == NULL || strcmp(rq->ctype, "application/octet-stream") != 0) {
        return 415;
    }
    if (!rq->has_clen) {
        return 411;
    }
    if (rq->clen > CN_WEB_UP_MAX) {
        return 413;
    }
    if (rq->clen < CN_WEB_UP_PREFIX + CN_OTA_IMAGE_MIN) {
        return 400;
    }
    return 0;
}

bool cn_web_is_raw_update(const cn_web_req_t *rq)
{
    return rq != NULL && rq->method != NULL && rq->path != NULL && strcmp(rq->method, "POST") == 0 && strcmp(rq->path, "/update") == 0;
}

int cn_web_raw_update_check(cn_web_t *w, const cn_web_req_t *rq, const cn_ota_env_t *env, uint32_t now, uint16_t *why)
{
    if (why != NULL) {
        *why = 0;
    }
    if (!w->win.permanent) {
        return 404;                                              /* the windowed mode has no raw update: signed packages only */
    }
    int st = cn_web_authorize(&w->win, rq, false, now);          /* Host / Origin / Referer, AP ON */
    if (st != 0) {
        return st;
    }
    if (!cn_web_is_raw_update(rq)) {
        return 405;
    }
    if (rq->ctype == NULL || strcmp(rq->ctype, "application/octet-stream") != 0) {
        return 415;                                              /* also keeps a cross-site form post out (needs a preflight) */
    }
    if (!rq->has_clen) {
        return 411;
    }
    if (rq->clen > CN_WEB_RAW_MAX_IMAGE) {
        return 413;
    }
    if (rq->clen < CN_WEB_RAW_MIN_IMAGE) {
        return 400;
    }
    uint16_t il = cn_web_raw_interlock(env, true);               /* never while the car is awake / the bus active / V12 running */
    if (il != CN_OTA_OK) {
        if (why != NULL) {
            *why = il;
        }
        return 409;
    }
    return 0;
}

/* value of key in "a=b&c=d"; false if absent or longer than cap - 1 */
static bool qget(const char *q, const char *key, char *out, size_t cap)
{
    size_t kl = strlen(key);
    while (q != NULL && *q != '\0') {
        const char *e = strchr(q, '&');
        size_t n = e != NULL ? (size_t)(e - q) : strlen(q);
        if (n > kl && strncmp(q, key, kl) == 0 && q[kl] == '=') {
            size_t vl = n - kl - 1u;
            if (vl >= cap) {
                return false;
            }
            memcpy(out, &q[kl + 1u], vl);
            out[vl] = '\0';
            return true;
        }
        q = e != NULL ? e + 1 : NULL;
    }
    return false;
}

static void set_json(cn_web_resp_t *rs, int status, char *buf, size_t len)
{
    rs->status = status;
    rs->ctype = "application/json; charset=utf-8";
    rs->body = buf;
    rs->len = len;
}

/* 2026-12-10h: a choice from a fixed list in the query. 0 = the key is absent; 1..n = the (1-based) index of the word; -1 = the key is there but its value
 * is not exactly one of the words (empty, longer, another word, a number the list does not have). The value is compared whole, never parsed. */
static int qenum(const char *q, const char *key, const char *const *words, size_t nw)
{
    size_t kl = strlen(key);
    while (q != NULL && *q != '\0') {
        const char *e = strchr(q, '&');
        size_t n = e != NULL ? (size_t)(e - q) : strlen(q);
        if (n >= kl + 1u && strncmp(q, key, kl) == 0 && q[kl] == '=') {
            size_t vl = n - kl - 1u;
            for (size_t i = 0; i < nw; i++) {
                if (strlen(words[i]) == vl && strncmp(&q[kl + 1u], words[i], vl) == 0) {
                    return (int)i + 1;
                }
            }
            return -1;
        }
        q = e != NULL ? e + 1 : NULL;
    }
    return 0;
}

static void why_json(cn_web_resp_t *rs, int status, char *buf, size_t cap, const char *why)
{
    int n = snprintf(buf, cap, "{\"ok\":false,\"why\":\"%s\"}", why);
    set_json(rs, status, buf, n > 0 && (size_t)n < cap ? (size_t)n : 0u);
}

/* the car must be awake for the new endpoints (owner decision 2026-12-10): the glue refreshes w->env before every request */
static bool web_car_awake(const cn_web_t *w)
{
    return w->have_env && cn_web_car_awake(&w->env);
}

/* 2026-12-14 (10r): the car_locked_or_sleeping gate of the core (12 V rule) as the glue refreshed it before this request. The core refuses by itself
 * too (stop mask); this is the answer the page / app gets. Start, Start Charge, cell check and fault codes are refused; Stop and Cancel never. */
static bool web_locked(const cn_web_t *w)
{
    return w->have_env && w->env.lock_gate;
}

static void err_json(cn_web_resp_t *rs, int status, char *buf, size_t cap, const char *msg)
{
    int n = snprintf(buf, cap, "{\"%s\":\"%s\"}", status >= 400 ? "error" : "msg", msg);
    set_json(rs, status, buf, n > 0 && (size_t)n < cap ? (size_t)n : 0u);
}

static size_t cfg_json(const cn_web_t *w, char *buf, size_t cap)
{
    int n = snprintf(buf, cap, "{\"level\":\"%s\",\"max\":\"%s\",\"cats\":{", cn_weblog_level_name(w->log.level),
                     cn_weblog_level_name(w->log_max));
    size_t o = n > 0 ? (size_t)n : 0u;
    for (uint8_t c = 0; c < CN_WL_CATS && o < cap; c++) {
        n = snprintf(&buf[o], cap - o, "%s\"%s\":%s", c == 0u ? "" : ",", cn_weblog_cat_name(c),
                     (w->log.cats & (1u << c)) != 0u ? "true" : "false");
        o += n > 0 ? (size_t)n : 0u;
    }
    if (o < cap) {
        n = snprintf(&buf[o], cap - o, "},\"first\":%u,\"next\":%u}", (unsigned)w->log.first_seq, (unsigned)w->log.next_seq);
        o += n > 0 ? (size_t)n : 0u;
    }
    return o < cap ? o : 0u;
}

void cn_web_handle(cn_web_t *w, const cn_web_req_t *rq, char *buf, size_t cap, uint32_t now, cn_web_resp_t *rs)
{
    memset(rs, 0, sizeof *rs);
    rs->body = "";
    const char *m = rq != NULL && rq->method != NULL ? rq->method : "";
    const char *p = rq != NULL && rq->path != NULL ? rq->path : "";
    bool get = strcmp(m, "GET") == 0;
    bool post = strcmp(m, "POST") == 0;
    bool is_static = strcmp(p, "/") == 0 || strcmp(p, "/index.html") == 0 || strcmp(p, "/app.js") == 0 || strcmp(p, "/app.css") == 0;
    bool psk_post = w->win.permanent && strcmp(p, "/api/wifi/psk") == 0;   /* the owner passphrase exists only in the permanent mode */
    bool bond_post = w->win.permanent && strcmp(p, "/api/bond/release") == 0;   /* release the BLE bond: permanent mode only (open AP allowed, policy 2026-12-09) */
    bool dtc_path = strcmp(p, "/api/dtc") == 0;                          /* GET = the last result, POST = read the fault codes of one ECU */
    bool post_dtc = dtc_path && post;
    bool api_get = strcmp(p, "/api/status") == 0 || strcmp(p, "/api/values") == 0 || strcmp(p, "/api/cells") == 0 || (dtc_path && !post) ||
                   strcmp(p, "/api/log") == 0 ||
                   strcmp(p, "/api/log/download") == 0 || strcmp(p, "/api/log/cfg") == 0;
    bool api_post = strcmp(p, "/api/log/set") == 0 || strcmp(p, "/api/log/clear") == 0 || strcmp(p, "/api/close") == 0 ||
                    strcmp(p, "/api/poll") == 0 || strcmp(p, "/api/poll/stop") == 0 || strcmp(p, "/api/cells/check") == 0 || post_dtc ||
                    strcmp(p, "/api/job/cancel") == 0 || strcmp(p, "/api/ota/reboot") == 0 || psk_post || bond_post;
    if (cap < CN_WEB_RESP_MAX) {
        err_json(rs, 500, buf, cap, "buffer");
        return;
    }
    if (rq == NULL || (!is_static && !api_get && !api_post)) {
        int st = rq != NULL ? cn_web_authorize(&w->win, rq, false, now) : 400;   /* Host / Origin / window first: no route probing */
        err_json(rs, st != 0 ? st : 404, buf, cap, st != 0 ? "refused" : "not found");
        return;
    }
    if ((is_static || api_get) && !get) {
        err_json(rs, 405, buf, cap, "method not allowed");
        return;
    }
    if (api_post && !post) {
        err_json(rs, 405, buf, cap, "method not allowed");
        return;
    }
    int st = cn_web_authorize(&w->win, rq, !is_static, now);
    if (st != 0) {
        err_json(rs, st, buf, cap, st == 401 ? "token required" : st == 423 ? "web UI closed or locked" : "refused");
        return;
    }
    if (is_static) {                                             /* the page itself carries no data: no token needed to load it */
        rs->status = 200;
        if (strcmp(p, "/app.js") == 0) {
            rs->ctype = "text/javascript; charset=utf-8";
            rs->body = cn_web_js;
        } else if (strcmp(p, "/app.css") == 0) {
            rs->ctype = "text/css; charset=utf-8";
            rs->body = cn_web_css;
        } else {
            rs->ctype = "text/html; charset=utf-8";
            rs->body = cn_web_html;
        }
        rs->len = strlen(rs->body);
        return;
    }
    if (psk_post) {
        /* the body is the passphrase itself (0 .. 63 bytes); it is never echoed, logged or put into any response */
        size_t n = rq->body != NULL ? rq->body_len : 0u;
        if (!cn_web_psk_valid(rq->body, n)) {
            err_json(rs, 400, buf, cap, "passphrase: empty (open) or 8 to 63 printable ASCII characters");
            return;
        }
        if (w->on_psk == NULL || w->on_psk(w->ctx, rq->body != NULL ? rq->body : "", n) != 0) {
            err_json(rs, 500, buf, cap, "could not store the passphrase");
            return;
        }
        err_json(rs, 200, buf, cap, n == 0u ? "open network: the AP restarts" : "protected (WPA2): the AP restarts, join again with the new passphrase");
        return;
    }
    if (bond_post) {
        /* policy 2026-12-09 (owner decision): the release also works on an OPEN AP. Exposure: anyone who joins the open AP can
         * release the bonding and pair within 10 minutes. Kept: permanent mode only, body exactly "release", the honest result. */
        if (rq->body == NULL || rq->body_len != 7u || memcmp(rq->body, "release", 7) != 0) {
            err_json(rs, 400, buf, cap, "confirmation missing");
            return;
        }
        if (w->on_release_bond == NULL || w->on_release_bond(w->ctx) != 0) {
            err_json(rs, 500, buf, cap, "could not release the bonding");
            return;
        }
        err_json(rs, 200, buf, cap, "release requested (pending): the adapter forgets its paired device in a moment, then any device can pair for 10 minutes; the Bluetooth status shows the result");
        return;
    }
    if (strcmp(p, "/api/status") == 0 || strcmp(p, "/api/values") == 0 || strcmp(p, "/api/cells") == 0 || (dtc_path && get)) {
        if (!w->have_in) {
            err_json(rs, 503, buf, cap, "no snapshot yet");
            return;
        }
        size_t n = strcmp(p, "/api/status") == 0 ? cn_web_status_json(&w->win, &w->in, now, buf, cap)
                 : strcmp(p, "/api/cells") == 0 ? cn_web_cells_json(&w->in, now, buf, cap)
                 : dtc_path ? cn_web_dtc_json(&w->in, now, buf, cap)
                 : cn_web_values_json(&w->in, now, buf, cap);
        if (n == 0u) {
            err_json(rs, 500, buf, cap, "response too large");
        } else {
            set_json(rs, 200, buf, n);
        }
        return;
    }
    if (strcmp(p, "/api/log") == 0 || strcmp(p, "/api/log/download") == 0) {
        bool dl = strcmp(p, "/api/log/download") == 0;
        char v[16];
        uint32_t since = 0;
        if (!dl && qget(rq->query, "since", v, sizeof v)) {
            for (const char *c = v; *c >= '0' && *c <= '9'; c++) {
                since = since * 10u + (uint32_t)(*c - '0');
            }
        }
        cn_weblog_pull_dlog(&w->log, w->dlog);
        uint32_t next = 0;
        size_t n = cn_weblog_read(&w->log, since, buf, dl ? cap : (cap < 6144u ? cap : 6144u), &next);
        rs->status = 200;
        rs->ctype = "text/plain; charset=utf-8";
        rs->body = buf;
        rs->len = n;
        rs->attachment = dl;
        (void)snprintf(rs->x_next, sizeof rs->x_next, "%u", (unsigned)next);
        return;
    }
    if (strcmp(p, "/api/log/cfg") == 0) {
        size_t n = cfg_json(w, buf, cap);
        set_json(rs, n != 0u ? 200 : 500, buf, n);
        return;
    }
    if (strcmp(p, "/api/log/set") == 0) {
        char v[16];
        bool bad = false;
        if (qget(rq->query, "level", v, sizeof v)) {
            int lv = cn_weblog_level_from_name(v);
            if (lv < 0) {
                bad = true;
            } else {
                cn_weblog_set_level(&w->log, (uint8_t)lv);
                if (w->on_level != NULL) {
                    w->on_level(w->ctx, (uint8_t)lv);
                }
            }
        }
        char c[16];
        if (!bad && qget(rq->query, "cat", c, sizeof c)) {
            int ci = cn_weblog_cat_from_name(c);
            bool on = qget(rq->query, "on", v, sizeof v) && (strcmp(v, "1") == 0 || strcmp(v, "true") == 0);
            bool off = qget(rq->query, "on", v, sizeof v) && (strcmp(v, "0") == 0 || strcmp(v, "false") == 0);
            if (ci < 0 || (!on && !off)) {
                bad = true;
            } else {
                cn_weblog_set_cat(&w->log, (uint8_t)ci, on);
            }
        }
        if (bad) {
            err_json(rs, 400, buf, cap, "bad level / category");
            return;
        }
        size_t n = cfg_json(w, buf, cap);
        set_json(rs, n != 0u ? 200 : 500, buf, n);
        return;
    }
    if (strcmp(p, "/api/log/clear") == 0) {
        cn_weblog_clear(&w->log);                                /* RAM ring only; the RTC debug log is read-only */
        err_json(rs, 200, buf, cap, "cleared");
        return;
    }
    if (strcmp(p, "/api/poll") == 0 || strcmp(p, "/api/poll/stop") == 0) {
        /* the only way the web asks for CAN reads: a callback into the core mailbox (one read-only batch; the core's gates apply) */
        bool start = strcmp(p, "/api/poll") == 0;
        uint8_t mode = start ? CN_WEB_POLL_DASH : CN_WEB_POLL_STOP;
        if (start) {
            /* 2026-12-10h: ?p=dash (the default) or ?p=chg, nothing else: the profile is a choice from this list, never a number. A stop ignores it. */
            static const char *const pw[2] = { "dash", "chg" };
            int pc = qenum(rq->query, "p", pw, 2u);
            if (pc < 0) {
                err_json(rs, 400, buf, cap, "bad profile: dash or chg");
                return;
            }
            if (web_locked(w)) {
                why_json(rs, 409, buf, cap, "car_locked_or_sleeping");   /* plain Start included (10r) */
                return;
            }
            if (pc == 2) {
                mode = CN_WEB_POLL_CHG;
                if (!web_car_awake(w)) {                         /* owner decision 2026-12-10: the Charge batch needs the car awake (plain Start unchanged) */
                    why_json(rs, 409, buf, cap, "car_asleep");
                    return;
                }
            }
        }
        const char *ans = "{\"ok\":true,\"busy\":false}";
        if (start && w->have_poll && (uint32_t)(now - w->last_poll_ms) < CN_WEB_POLL_MIN_MS) {
            ans = "{\"ok\":true,\"busy\":true}";                 /* too soon after the previous batch request: not forwarded */
        } else if (w->on_poll == NULL) {
            err_json(rs, 503, buf, cap, "polling not available");
            return;
        } else {
            if (start) {
                w->last_poll_ms = now;
                w->have_poll = true;
            }
            w->on_poll(w->ctx, mode);
        }
        set_json(rs, 200, buf, (size_t)snprintf(buf, cap, "%s", ans));
        return;
    }
    if (strcmp(p, "/api/cells/check") == 0 || post_dtc) {
        /* 2026-12-10h: one chunk of the cell check / one fault-code read. No body is read. The only input is ecu = 0, 1 or 2 (a word of the list, anything else is
         * 400 and nothing is forwarded); the glue leaves a flag for the owner task, which starts the same gated poller job the BLE requests 0x03 / 0x04 start. */
        bool cells = !post_dtc;
        uint8_t ecu = 0;
        if (!cells) {
            static const char *const ew[3] = { "0", "1", "2" };
            int ei = qenum(rq->query, "ecu", ew, 3u);
            if (ei <= 0) {
                err_json(rs, 400, buf, cap, "ecu: 0 (battery), 1 (cluster) or 2 (gateway)");
                return;
            }
            ecu = (uint8_t)(ei - 1);
        }
        if (web_locked(w)) {
            why_json(rs, 409, buf, cap, "car_locked_or_sleeping");
            return;
        }
        if (!web_car_awake(w)) {
            why_json(rs, 409, buf, cap, "car_asleep");           /* owner decision 2026-12-10: nothing is asked of a car that is not awake */
            return;
        }
        bool have = cells ? w->have_cells : w->have_dtc;
        uint32_t last = cells ? w->last_cells_ms : w->last_dtc_ms;
        if (have && (uint32_t)(now - last) < (cells ? CN_WEB_CELLS_MIN_MS : CN_WEB_DTC_MIN_MS)) {
            why_json(rs, 429, buf, cap, "rate");                 /* too soon after the previous request: not forwarded */
            return;
        }
        if (w->on_job == NULL) {
            why_json(rs, 409, buf, cap, "no_poller");
            return;
        }
        int jr = w->on_job(w->ctx, cells ? CN_WEB_JOB_CELLS : CN_WEB_JOB_DTC, ecu);
        if (jr != 0) {
            why_json(rs, 409, buf, cap, jr == CN_WEB_JOB_BUSY ? "busy" : jr == CN_WEB_JOB_OTA ? "ota" : "no_poller");
            return;
        }
        if (cells) {
            w->last_cells_ms = now;
            w->have_cells = true;
        } else {
            w->last_dtc_ms = now;
            w->have_dtc = true;
        }
        set_json(rs, 200, buf, (size_t)snprintf(buf, cap, "{\"ok\":true}"));
        return;
    }
    if (strcmp(p, "/api/job/cancel") == 0) {
        /* 2026-12-10l: stop the web job. No input, no car-state rule (it only stops work), no rate limit; nothing is sent to the bus: the glue leaves a flag
         * for the owner task. The rate limits of the start routes are forgotten, so the next read can follow at once (ECU switch). */
        if (w->on_cancel != NULL) {
            w->on_cancel(w->ctx);
        }
        w->have_cells = false;
        w->have_dtc = false;
        set_json(rs, 200, buf, (size_t)snprintf(buf, cap, "{\"ok\":true}"));
        return;
    }
    if (strcmp(p, "/api/close") == 0) {
        cn_webwin_close(&w->win, now, CN_WEB_CLOSE_USER);
        err_json(rs, 200, buf, cap, "closing");
        return;
    }
    /* /api/ota/reboot: only REBOOT of an image cn_ota already activated; cn_ota re-checks window and interlocks */
    if (w->ota_ctl == NULL || w->ota_ctl(w->ctx, CN_OTA_OP_REBOOT) != 0) {
        err_json(rs, 503, buf, cap, "OTA task busy");
    } else {
        err_json(rs, 200, buf, cap, "restart requested");
    }
}
