/* SPDX-License-Identifier: Apache-2.0
 * Web UI debug log: a small RAM ring with a level switch and per-category switches, a scrubber that removes secrets from every
 * line, and the pull of the core debug log (cn_dlog, RTC ring). RAM only: the switches default to quiet (OFF) after every boot,
 * never reach the bus (this module sees no CAN symbol), and the RTC ring is only read, never cleared or written.
 * Portable C, no ESP-IDF. */
#include <stdio.h>
#include <string.h>

#include "cn_web.h"

static bool isalpha_c(char c) { return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'); }
static bool isdigit_c(char c) { return c >= '0' && c <= '9'; }
static bool ishex_c(char c) { return isdigit_c(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F'); }
static char lower_c(char c) { return (c >= 'A' && c <= 'Z') ? (char)(c - 'A' + 'a') : c; }
static size_t slen_max(const char *s, size_t max)
{
    size_t n = 0;
    while (n < max && s[n] != '\0') {
        n++;
    }
    return n;
}

void cn_weblog_init(cn_weblog_t *l)
{
    memset(l, 0, sizeof *l);
    l->level = CN_WL_OFF;
    l->cats = (uint8_t)((1u << CN_WL_CATS) - 1u);
    l->next_seq = 1;
    l->first_seq = 1;
}

void cn_weblog_set_level(cn_weblog_t *l, uint8_t level)
{
    l->level = level > CN_WL_DEBUG ? CN_WL_DEBUG : level;
}

void cn_weblog_set_cat(cn_weblog_t *l, uint8_t cat, bool on)
{
    if (cat >= CN_WL_CATS) {
        return;
    }
    if (on) {
        l->cats = (uint8_t)(l->cats | (1u << cat));
    } else {
        l->cats = (uint8_t)(l->cats & ~(1u << cat));
    }
}

void cn_weblog_set_secret(cn_weblog_t *l, uint8_t idx, const char *s)
{
    if (idx >= CN_WL_SECRETS) {
        return;
    }
    memset(l->secret[idx], 0, sizeof l->secret[idx]);
    if (s != NULL) {
        strncpy(l->secret[idx], s, sizeof l->secret[idx] - 1u);
    }
}

/* ---------------------------------------------------------------- scrubber */

static const char *const k_kw[] = { "token", "passkey", "password", "passwd", "pwd", "psk", "secret", "key", "pin", "irk", "ltk" };

/* length of the keyword at s (case-insensitive), 0 if none; the previous char must not be a letter */
static size_t kw_at(const char *s, size_t i)
{
    if (i > 0 && isalpha_c(s[i - 1u])) {
        return 0;
    }
    for (size_t k = 0; k < sizeof k_kw / sizeof k_kw[0]; k++) {
        size_t n = strlen(k_kw[k]);
        size_t j = 0;
        while (j < n && lower_c(s[i + j]) == k_kw[k][j]) {
            j++;
        }
        if (j == n && !isalpha_c(s[i + n])) {
            return n;
        }
    }
    return 0;
}

size_t cn_weblog_scrub(const cn_weblog_t *l, char *s, size_t cap)
{
    char tmp[256];
    if (cap == 0u || cap > sizeof tmp) {
        return 0;
    }
    size_t n = slen_max(s, cap - 1u);
    size_t o = 0;
    size_t i = 0;
#define PUT(ch) do { if (o < cap - 1u) { tmp[o++] = (ch); } } while (0)
#define PUTS(str) do { for (const char *q_ = (str); *q_ != '\0'; q_++) { PUT(*q_); } } while (0)
    while (i < n) {
        bool done = false;
        if (l != NULL) {                                       /* 1. the registered secrets, anywhere in the line */
            for (size_t k = 0; k < CN_WL_SECRETS && !done; k++) {
                size_t sl = strlen(l->secret[k]);
                if (sl >= 4u && i + sl <= n && memcmp(&s[i], l->secret[k], sl) == 0) {
                    PUTS("[redacted]");
                    i += sl;
                    done = true;
                }
            }
        }
        if (!done && ishex_c(s[i]) && (i == 0u || !ishex_c(s[i - 1u]))) {        /* 2. runs of 16+ hex digits: keys, tokens, hashes */
            size_t r = 0;
            while (i + r < n && ishex_c(s[i + r])) {
                r++;
            }
            if (r >= 16u) {
                PUTS("[hex]");
                i += r;
                done = true;
            }
        }
        if (!done) {                                           /* 3. the value after key / token / passkey / password / pin ... */
            size_t kl = kw_at(s, i);
            if (kl > 0u) {
                size_t j = i + kl;
                size_t sp = j;
                while (sp < n && s[sp] == ' ') {
                    sp++;
                }
                bool sep = sp < n && (s[sp] == '=' || s[sp] == ':');
                bool digits = (kl == 7u || kl == 3u) && sp > j && sp < n && isdigit_c(s[sp]);   /* "passkey 123456", "pin 1234" */
                if (sep || digits) {
                    size_t v = sp + (sep ? 1u : 0u);
                    while (v < n && s[v] == ' ') {
                        v++;
                    }
                    for (size_t c = i; c < (sep ? sp + 1u : sp); c++) {
                        PUT(s[c]);
                    }
                    PUT(' ');
                    PUTS("[redacted]");
                    while (v < n && s[v] != ' ' && s[v] != ',' && s[v] != ';' && s[v] != ')') {
                        v++;
                    }
                    i = v;
                    done = true;
                }
            }
        }
        if (!done) {
            PUT(s[i]);
            i++;
        }
    }
#undef PUT
#undef PUTS
    tmp[o] = '\0';
    memcpy(s, tmp, o + 1u);
    return o;
}

/* ---------------------------------------------------------------- ring */

static void push(cn_weblog_t *l, uint32_t ms, uint8_t level, uint8_t cat, const char *text)
{
    cn_wl_slot_t *x = &l->s[l->next_seq % CN_WL_SLOTS];
    char buf[CN_WL_TEXT * 2];
    size_t n = slen_max(text, sizeof buf - 1u);
    memcpy(buf, text, n);
    buf[n] = '\0';
    while (n > 0u && (buf[n - 1u] == '\n' || buf[n - 1u] == '\r')) {
        buf[--n] = '\0';
    }
    (void)cn_weblog_scrub(l, buf, sizeof buf);
    buf[CN_WL_TEXT - 1u] = '\0';
    for (size_t i = 0; buf[i] != '\0'; i++) {                  /* one line, printable ASCII only */
        if ((uint8_t)buf[i] < 0x20u || (uint8_t)buf[i] > 0x7Eu) {
            buf[i] = '?';
        }
    }
    x->seq = l->next_seq;
    x->ms = ms;
    x->level = level;
    x->cat = cat;
    memcpy(x->text, buf, CN_WL_TEXT);
    l->next_seq++;
}

static bool passes(const cn_weblog_t *l, uint8_t level, uint8_t cat)
{
    return l->level != CN_WL_OFF && level != CN_WL_OFF && level <= l->level && cat < CN_WL_CATS && (l->cats & (1u << cat)) != 0u;
}

bool cn_weblog_add(cn_weblog_t *l, uint32_t ms, uint8_t level, uint8_t cat, const char *text)
{
    if (text == NULL || !passes(l, level, cat)) {
        l->dropped++;
        return false;
    }
    push(l, ms, level, cat, text);
    return true;
}

const char *cn_weblog_cat_name(uint8_t cat)
{
    static const char *const k[CN_WL_CATS] = { "core", "ble", "ota", "web", "hal", "can", "other" };
    return cat < CN_WL_CATS ? k[cat] : "?";
}

const char *cn_weblog_level_name(uint8_t level)
{
    static const char *const k[] = { "off", "error", "warn", "info", "debug" };
    return level <= CN_WL_DEBUG ? k[level] : "?";
}

int cn_weblog_level_from_name(const char *name)
{
    for (uint8_t i = 0; i <= CN_WL_DEBUG; i++) {
        if (name != NULL && strcmp(name, cn_weblog_level_name(i)) == 0) {
            return i;
        }
    }
    return -1;
}

int cn_weblog_cat_from_name(const char *name)
{
    for (uint8_t i = 0; i < CN_WL_CATS; i++) {
        if (name != NULL && strcmp(name, cn_weblog_cat_name(i)) == 0) {
            return i;
        }
    }
    return -1;
}

static bool has(const char *t, const char *sub)
{
    size_t n = strlen(sub);
    for (size_t i = 0; t[i] != '\0'; i++) {
        size_t j = 0;
        while (j < n && t[i + j] != '\0' && lower_c(t[i + j]) == sub[j]) {
            j++;
        }
        if (j == n) {
            return true;
        }
    }
    return false;
}

uint8_t cn_weblog_cat_from_tag(const char *tag)
{
    if (tag == NULL) {
        return CN_WL_CAT_OTHER;
    }
    if (has(tag, "ble") || has(tag, "nimble")) { return CN_WL_CAT_BLE; }
    if (has(tag, "ota")) { return CN_WL_CAT_OTA; }
    if (has(tag, "web") || has(tag, "httpd") || has(tag, "wifi") || has(tag, "netif") || has(tag, "phy_init") || has(tag, "lwip")) {
        return CN_WL_CAT_WEB;
    }
    if (has(tag, "hal") || has(tag, "adc") || has(tag, "nvs")) { return CN_WL_CAT_HAL; }
    if (has(tag, "twai") || has(tag, "can")) { return CN_WL_CAT_CAN; }
    if (has(tag, "carnav") || has(tag, "core") || has(tag, "fsm")) { return CN_WL_CAT_CORE; }
    return CN_WL_CAT_OTHER;
}

bool cn_weblog_add_esp(cn_weblog_t *l, uint32_t ms, const char *line)
{
    if (line == NULL || l->level == CN_WL_OFF) {
        return false;
    }
    const char *p = line;
    while (p[0] == '\033' && p[1] == '[') {                    /* colour prefix */
        while (*p != '\0' && *p != 'm') {
            p++;
        }
        if (*p == 'm') {
            p++;
        }
    }
    uint8_t level = CN_WL_INFO;
    uint8_t cat = CN_WL_CAT_OTHER;
    const char *text = p;
    char tag[24] = "";
    if ((p[0] == 'E' || p[0] == 'W' || p[0] == 'I' || p[0] == 'D' || p[0] == 'V') && p[1] == ' ' && p[2] == '(') {
        level = p[0] == 'E' ? CN_WL_ERROR : p[0] == 'W' ? CN_WL_WARN : p[0] == 'I' ? CN_WL_INFO : CN_WL_DEBUG;
        const char *q = p + 3;
        while (isdigit_c(*q)) {
            q++;
        }
        if (q[0] == ')' && q[1] == ' ') {
            q += 2;
            size_t t = 0;
            while (*q != '\0' && *q != ':' && t + 1u < sizeof tag) {
                tag[t++] = *q++;
            }
            tag[t] = '\0';
            if (*q == ':') {
                q++;
                while (*q == ' ') {
                    q++;
                }
                text = q;
                cat = cn_weblog_cat_from_tag(tag);
            }
        }
    }
    char buf[CN_WL_TEXT * 2];
    size_t n = 0;
    for (const char *q = text; *q != '\0' && n + 1u < sizeof buf; q++) {      /* drop the trailing colour reset */
        if (q[0] == '\033') {
            break;
        }
        buf[n++] = *q;
    }
    buf[n] = '\0';
    if (!passes(l, level, cat)) {
        l->dropped++;
        return false;
    }
    push(l, ms, level, cat, buf);
    return true;
}

void cn_weblog_clear(cn_weblog_t *l)
{
    memset(l->s, 0, sizeof l->s);
    l->first_seq = l->next_seq;
}

/* ---------------------------------------------------------------- core debug log (cn_dlog) */

static uint8_t dlog_level(const char *name)
{
    static const char *const err[] = { "fault", "error", "mode_fault", "nvs_fault_latch", "adc_fault", "sleep_fail" };
    static const char *const warn[] = { "stop", "gate_reject", "uv_latch", "tx_disabled", "owner_violation" };
    for (size_t i = 0; i < sizeof err / sizeof err[0]; i++) {
        if (strcmp(name, err[i]) == 0) { return CN_WL_ERROR; }
    }
    for (size_t i = 0; i < sizeof warn / sizeof warn[0]; i++) {
        if (strcmp(name, warn[i]) == 0) { return CN_WL_WARN; }
    }
    return CN_WL_INFO;
}

void cn_weblog_pull_dlog(cn_weblog_t *l, const cn_web_dlog_src_t *src)
{
    if (src == NULL || src->written == NULL || src->get == NULL) {
        return;
    }
    uint32_t w = src->written(src->ctx);
    uint32_t from = l->dlog_next;
    if (w < from) {
        from = 0;                                              /* the ring was reset */
    }
    if (w - from > CN_WL_SLOTS) {
        from = w - CN_WL_SLOTS;
    }
    for (uint32_t i = from; i != w; i++) {
        cn_web_dlogent_t e;
        if (!src->get(src->ctx, i, &e)) {
            continue;
        }
        e.name[sizeof e.name - 1u] = '\0';
        char t[CN_WL_TEXT];
        (void)snprintf(t, sizeof t, "dlog boot %u %s 0x%x", (unsigned)e.boot, e.name, (unsigned)e.arg);
        push(l, e.ms, dlog_level(e.name), CN_WL_CAT_CORE, t);
    }
    l->dlog_next = w;
}

size_t cn_weblog_read(const cn_weblog_t *l, uint32_t since, char *out, size_t cap, uint32_t *next)
{
    size_t o = 0;
    uint32_t seq = since;
    uint32_t oldest = l->next_seq > CN_WL_SLOTS ? l->next_seq - CN_WL_SLOTS : 1u;
    if (seq < oldest) {
        seq = oldest;
    }
    if (seq < l->first_seq) {
        seq = l->first_seq;
    }
    if (cap == 0u) {
        return 0;
    }
    out[0] = '\0';
    for (; (int32_t)(seq - l->next_seq) < 0; seq++) {
        const cn_wl_slot_t *x = &l->s[seq % CN_WL_SLOTS];
        if (x->seq != seq || !passes(l, x->level, x->cat)) {
            continue;
        }
        char line[CN_WL_TEXT + 48u];
        int n = snprintf(line, sizeof line, "%u %u %c %s %s\n", (unsigned)x->seq, (unsigned)x->ms,
                         "-EWID"[x->level <= CN_WL_DEBUG ? x->level : 0u], cn_weblog_cat_name(x->cat), x->text);
        if (n < 0 || (size_t)n >= sizeof line || o + (size_t)n >= cap) {
            break;                                             /* does not fit: ask again from this line */
        }
        memcpy(&out[o], line, (size_t)n + 1u);
        o += (size_t)n;
    }
    if (next != NULL) {
        *next = seq;
    }
    return o;
}
