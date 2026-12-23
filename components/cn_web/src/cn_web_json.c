/* SPDX-License-Identifier: Apache-2.0
 * Web UI JSON: the car values (the same signal list and presentation rules as the Android app) and the status.
 * Portable C, no ESP-IDF. */
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

#include "cn_web.h"

typedef struct { char *p; size_t cap, n; bool ov; } jb_t;

static void jf(jb_t *j, const char *fmt, ...)
{
    if (j->ov) {
        return;
    }
    va_list ap;
    va_start(ap, fmt);
    int r = vsnprintf(&j->p[j->n], j->cap - j->n, fmt, ap);
    va_end(ap);
    if (r < 0 || (size_t)r >= j->cap - j->n) {
        j->ov = true;
        return;
    }
    j->n += (size_t)r;
}

static void js(jb_t *j, const char *s)                         /* a JSON string, escaped */
{
    jf(j, "\"");
    for (; s != NULL && *s != '\0'; s++) {
        unsigned char c = (unsigned char)*s;
        if (c == '"' || c == '\\') {
            jf(j, "\\%c", (char)c);
        } else if (c < 0x20u) {
            jf(j, "\\u%04x", (unsigned)c);
        } else {
            jf(j, "%c", (char)c);
        }
    }
    jf(j, "\"");
}

const char *cn_web_can_link_name(uint8_t v)
{
    static const char *const k[] = { "off", "listening, no traffic", "listening, traffic", "polling", "error passive", "bus off",
                                     "bitrate unconfirmed" };
    return v < sizeof k / sizeof k[0] ? k[v] : "?";
}

const char *cn_web_adapter_state_name(uint8_t v)
{
    static const char *const k[] = { "boot", "listen only, asleep", "car awake (passive)", "active polling", "charging polling",
                                     "adapter sleep", "fault" };
    return v < sizeof k / sizeof k[0] ? k[v] : "?";
}

const char *cn_web_car_state_name(uint8_t v)
{
    static const char *const k[] = { "unknown", "asleep", "awake, parked", "ready / driving", "charging AC", "charging DC",
                                     "going to sleep" };
    return v < sizeof k / sizeof k[0] ? k[v] : "?";
}

/* 2026-12-14 (10r): the text of adapter.car / bus.car: the lock gate wins over the car state (a closed gate refuses every request) */
static const char *car_text(const cn_web_in_t *in)
{
    return in->lock_gate == 3u ? "no 12 V reading" : in->lock_gate != 0u ? "locked/asleep (12 V low)" : cn_web_car_state_name(in->car_state);
}

/* ---------------------------------------------------------------- values */

/* the order of the Android dashboard tiles (VehicleScreen.kt Dashboard), then the rest of the catalogue */
static const uint8_t k_order[] = {
    0x01, 0x02, 0x05, 0x14, 0x06, 0x07, 0x0D, 0x0E, 0x11, 0x12, 0x10, 0x15,           /* the Car tab, tile order of the app (2026-12-10k) */
    0x08, 0x09, 0x0A, 0x03, 0x04, 0x0F, 0x16, 0x17, 0x19,
    0x1A, 0x1B, 0x1C, 0x1D, 0x1E, 0x1F, 0x20, 0x21, 0x22, 0x23, 0x24, 0x25, 0x26,       /* 2026-12-08: BMS / OBC / gateway values */
};
/* 2026-12-10k: 0x0B / 0x0C (cell temperature), 0x13 (charge state) and 0x18 (drive state) are no longer listed: the real car has no DID for them (tab audit 2026-12-10); the ids stay in the catalogue. */
#define N_DASH 12u

static const char *label_of(uint8_t id)
{
    switch (id) {
    case 0x01: return "Charge (displayed)";
    case 0x02: return "Charge (real)";
    case 0x03: return "HV voltage";
    case 0x04: return "HV current";
    case 0x05: return "HV power";
    case 0x06: return "Battery temperature min";
    case 0x07: return "Battery temperature max";
    case 0x08: return "Cell voltage min";
    case 0x09: return "Cell voltage max";
    case 0x0A: return "Cell voltage delta";
    case 0x0D: return "12 V battery";
    case 0x0E: return "12 V charge (estimate)";
    case 0x0F: return "12 V at the adapter";
    case 0x10: return "Odometer";
    case 0x11: return "Speed";
    case 0x12: return "Outside temperature";
    case 0x14: return "Charging power";
    case 0x15: return "Remaining range";
    case 0x16: return "Energy in (total)";
    case 0x17: return "Energy out (total)";
    case 0x19: return "Cell count";
    case 0x1A: return "Energy content";
    case 0x1B: return "Charge current limit";
    case 0x1C: return "12 V battery current";
    case 0x1D: return "Cell charge (highest)";
    case 0x1E: return "Cell charge (lowest)";
    case 0x1F: return "Energy content (maximum)";
    case 0x20: return "12 V battery temperature";
    case 0x21: return "Lowest cell number";
    case 0x22: return "Highest cell number";
    case 0x23: return "Charging socket temperature";
    case 0x24: return "Cable proximity";
    case 0x25: return "Charger output current";
    case 0x26: return "Charger output voltage";
    default: return "?";
    }
}

static const char *unit_of(uint8_t id)
{
    switch (id) {
    case 0x01: case 0x02: case 0x0E: case 0x1D: case 0x1E: return "%";
    case 0x03: case 0x0D: case 0x0F: case 0x26: return "V";
    case 0x04: case 0x1B: case 0x1C: case 0x25: return "A";
    case 0x1A: case 0x1F: return "kWh";
    case 0x05: case 0x14: return "kW";
    case 0x06: case 0x07: case 0x12: case 0x20: case 0x23: return "\xc2\xb0" "C";
    case 0x08: case 0x09: case 0x0A: case 0x24: return "mV";
    case 0x10: case 0x15: return "km";
    case 0x11: return "km/h";
    case 0x16: case 0x17: return "Wh";
    default: return "";
    }
}

static const char *enum_label(uint8_t id, int64_t raw)
{
    if (id == 0x13) {
        static const char *const k[] = { "Unplugged", "Plugged in, idle", "AC charging", "DC fast charging", "Complete", "Charging fault" };
        return raw >= 0 && raw < 6 ? k[raw] : "unknown";
    }
    if (id == 0x18) {
        static const char *const k[] = { "Off", "Accessory", "Ready" };
        return raw >= 0 && raw < 3 ? k[raw] : "unknown";
    }
    return NULL;
}

static int64_t raw_of(const cn_sigdef_t *d, const cn_sigentry_t *e)
{
    switch (d->type) {
    case CN_TY_U8: return e->val[0];
    case CN_TY_U16: return cn_get_u16(e->val);
    case CN_TY_S16: return (int16_t)cn_get_u16(e->val);
    default: return cn_get_u32(e->val);
    }
}

static unsigned decimals_of(uint16_t div)
{
    return div == 10u ? 1u : div == 100u ? 2u : div == 1000u ? 3u : 0u;
}

/* raw / divisor as fixed decimals (integer arithmetic: 814 / 10 = 81.4, never 81.40000000000001) */
static void fmt_value(char *out, size_t cap, int64_t raw, uint16_t div, bool is_enum)
{
    unsigned dec = is_enum ? 0u : decimals_of(div);
    int64_t a = raw < 0 ? -raw : raw;
    int64_t d = is_enum ? 1 : div;
    if (dec == 0u) {
        (void)snprintf(out, cap, "%s%lld", raw < 0 ? "-" : "", (long long)(a / d));
    } else {
        (void)snprintf(out, cap, "%s%lld.%0*lld", raw < 0 ? "-" : "", (long long)(a / d), (int)dec, (long long)(a % d));
    }
}

static const char *src_name(uint8_t s)
{
    static const char *const k[] = { "passive", "uds", "derived", "mock" };
    return s < 4u ? k[s] : "?";
}

size_t cn_web_values_json(const cn_web_in_t *in, uint32_t now_ms, char *out, size_t cap)
{
    jb_t j = { out, cap, 0, false };
    if (cap == 0u) {
        return 0;
    }
    bool mock = in->mock;
    for (size_t i = 0; i < sizeof k_order; i++) {
        const cn_sigentry_t *e = &in->sig.e[k_order[i]];
        if (e->seen && e->source == CN_SRC_MOCK) {
            mock = true;
        }
    }
    /* the owner task posts the snapshot every 500 ms: one older than 3 s (owner task stalled, lock never free) says nothing about the
     * bus any more, so the values fall back to "no data" instead of showing a state that may be long gone */
    bool bus_read = in->bus_read && (int32_t)(now_ms - in->now_ms) <= 3000;
    const char *why = "";
    if (in->bus_read && !bus_read) {
        why = "adapter snapshot is too old: nothing is shown as live";
    } else if (!bus_read) {
        switch (in->can_link) {
        case 4: why = "CAN bus error passive: the adapter does not read the bus"; break;
        case 5: why = "CAN bus off: the adapter does not read the bus"; break;
        case 0: why = "CAN link off (adapter sleeping)"; break;
        case 6: why = "CAN bitrate unconfirmed: frames are not decoded"; break;
        default: why = in->car_state >= 2u && in->car_state <= 5u ? "no traffic on the CAN bus, but the car answered the adapter a moment ago (awake)" : "no traffic on the CAN bus: nothing is being read"; break;
        }
    }
    jf(&j, "{\"api\":1,\"now_ms\":%u,\"mock\":%s,\"profile\":%u,\"profile_name\":\"%s\",\"batch\":{\"running\":%s,\"left_ms\":%u},\"bus\":{\"read\":%s,\"link\":", (unsigned)now_ms,
       mock ? "true" : "false", (unsigned)in->poll_profile, in->poll_profile == 1u ? "dashboard" : in->poll_profile == 2u ? "driving" : in->poll_profile == 3u ? "charging" : "off",
       in->batch_running ? "true" : "false", (unsigned)in->batch_left_ms, bus_read ? "true" : "false");
    js(&j, cn_web_can_link_name(in->can_link));
    jf(&j, ",\"link_code\":%u,\"car\":", (unsigned)in->can_link);
    js(&j, car_text(in));
    jf(&j, ",\"note\":");
    js(&j, why);
    jf(&j, "},\"signals\":[");
    for (size_t i = 0; i < sizeof k_order; i++) {
        uint8_t id = k_order[i];
        const cn_sigdef_t *d = cn_sig_find(id);
        if (d == NULL) {
            continue;
        }
        const cn_sigentry_t *e = &in->sig.e[id];
        const char *state = "unavailable";
        bool show = false;
        bool age_known = false;
        uint32_t age = 0;
        int64_t raw = 0;
        bool bus_ok = bus_read || id == 0x0Fu;                 /* V12_ADAPTER is measured by the adapter itself, not read from the bus */
        if (!bus_ok && !e->seen) {
            state = "no_data";                                  /* never received: nothing to show */
        } else if (e->seen) {
            /* 2026-12-09: with the bus not read the last stored value stays on screen, but only ever as STALE with its real age
             * (never as live), so the page does not blank between two batches. not available stays as judged; INVALID is mapped to "stale" without a value (2026-12-10l). */
            raw = raw_of(d, e);
            age_known = (int32_t)(now_ms - e->rx_ms) >= 0;
            age = age_known ? now_ms - e->rx_ms : 0u;
            if (e->state == CN_Q_NA) {
                state = "unavailable";
            } else if (e->state == CN_Q_INVALID) {
                /* 2026-12-10l (owner rule): the word "invalid" is never shown. The poller no longer stores an impossible reading; if one is still
                 * in the store (any other writer) it is shown as a stale entry without a value: "-" and "no valid reading" on the page. */
                state = "stale";
                age_known = false;
            } else {
                uint32_t limit = (d->flags & CN_SIGF_ONCE) != 0u ? 600000u : cn_sig_stale_after_ms(d);   /* same rule as the wire: max(3 x interval, 12 s) */
                bool stale = !bus_ok || !age_known || e->state == CN_Q_STALE || (limit != 0u && age > limit);
                state = stale ? "stale" : "fresh";
                show = true;
            }
        }
        bool is_enum = id == 0x13 || id == 0x18;
        char txt[32];
        txt[0] = '\0';
        if (show) {
            fmt_value(txt, sizeof txt, raw, d->raw_per_unit, is_enum);
        }
        jf(&j, "%s{\"id\":%u,\"name\":", i == 0u ? "" : ",", (unsigned)id);
        js(&j, d->name);
        jf(&j, ",\"label\":");
        js(&j, label_of(id));
        jf(&j, ",\"unit\":");
        js(&j, unit_of(id));
        jf(&j, ",\"dash\":%s,\"state\":\"%s\"", i < N_DASH ? "true" : "false", state);
        if (show) {
            jf(&j, ",\"text\":\"%s\",\"v\":%s", txt, txt);
            const char *lab = enum_label(id, raw);
            if (lab != NULL) {
                jf(&j, ",\"enum\":");
                js(&j, lab);
            }
        } else {
            jf(&j, ",\"text\":null,\"v\":null");
        }
        if (e->seen && age_known) {
            jf(&j, ",\"age_ms\":%u,\"src\":\"%s\"", (unsigned)age, src_name(e->source));
        } else {
            jf(&j, ",\"age_ms\":null,\"src\":null");
        }
        jf(&j, "}");
    }
    jf(&j, "]}");
    return j.ov ? 0u : j.n;
}

/* ---------------------------------------------------------------- cells / fault codes (2026-12-10h) */

static const char *state_word(uint8_t s)
{
    static const char *const k[] = { "idle", "running", "done", "failed", "stopped" };
    return s < 5u ? k[s] : "idle";
}

static const char *src_word(uint8_t s)
{
    return s == 1u ? "web" : s == 2u ? "ble" : "none";
}

size_t cn_web_cells_json(const cn_web_in_t *in, uint32_t now_ms, char *out, size_t cap)
{
    jb_t j = { out, cap, 0, false };
    if (cap == 0u) {
        return 0;
    }
    const cn_web_cells_t *c = &in->cells;
    unsigned count = c->count > CN_WEB_CELLS_MAX ? CN_WEB_CELLS_MAX : c->count;
    bool age_known = c->have && (int32_t)(now_ms - c->t_ms) >= 0;
    jf(&j, "{\"state\":\"%s\",\"count\":%u,\"attempted\":%u,\"complete\":%s,\"t_ms\":", state_word(c->state), count,
       c->have ? (unsigned)c->attempted : 0u, c->have && c->complete ? "true" : "false");
    if (c->have) {
        jf(&j, "%u,\"age_ms\":", (unsigned)c->t_ms);
    } else {
        jf(&j, "null,\"age_ms\":");
    }
    if (age_known) {
        jf(&j, "%u", (unsigned)(now_ms - c->t_ms));
    } else {
        jf(&j, "null");
    }
    jf(&j, ",\"source\":\"%s\",\"mv\":[", src_word(c->source));
    for (unsigned i = 0; i < count; i++) {                      /* always `count` entries; null = not read (0xFFFF) */
        if (!c->have || c->mv[i] == 0xFFFFu) {
            jf(&j, "%snull", i == 0u ? "" : ",");
        } else {
            jf(&j, "%s%u", i == 0u ? "" : ",", (unsigned)c->mv[i]);
        }
    }
    jf(&j, "]}");
    return j.ov ? 0u : j.n;
}

static const char *ecu_word(uint8_t e)
{
    return e == 0u ? "Battery" : e == 1u ? "Cluster" : e == 2u ? "Gateway" : "ECU";
}

/* the SAE letter of the first two bits of a DTC (ISO 14229 / SAE J2012): P powertrain, C chassis, B body, U network */
size_t cn_web_dtc_json(const cn_web_in_t *in, uint32_t now_ms, char *out, size_t cap)
{
    jb_t j = { out, cap, 0, false };
    if (cap == 0u) {
        return 0;
    }
    const cn_web_dtc_t *d = &in->dtc;
    bool have = d->state >= 2u;                                   /* a read ended (done / failed) */
    bool age_known = have && (int32_t)(now_ms - d->t_ms) >= 0;
    jf(&j, "{\"state\":\"%s\",\"ecu\":%u,\"ecu_name\":\"%s\",\"source\":\"%s\",\"age_ms\":", state_word(d->state), (unsigned)d->ecu,
       ecu_word(d->ecu), src_word(d->source));
    if (age_known) {
        jf(&j, "%u", (unsigned)(now_ms - d->t_ms));
    } else {
        jf(&j, "null");
    }
    jf(&j, ",\"nrc\":%u,\"codes\":[", (unsigned)d->nrc);
    unsigned n = d->state == 2u ? (d->n > CN_WEB_DTC_MAX ? CN_WEB_DTC_MAX : d->n) : 0u;
    /* 2026-12-10j: ISO 14229-1 DTC status byte decoded per record: bit0 testFailed (active now), bit2 pending, bit3 confirmed, bit5 testFailedSinceLastClear,
     * bit7 warningIndicatorRequested. Active codes first, stable inside both groups (pass 0 = active, pass 1 = the rest). */
    unsigned active_n = 0, emitted = 0;
    for (unsigned pass = 0; pass < 2u; pass++) {
        for (unsigned i = 0; i < n; i++) {
            const uint8_t *r = &d->rec[4u * i];
            static const char L[4] = { 'P', 'C', 'B', 'U' };
            unsigned st = r[3];
            bool act = (st & 0x01u) != 0u;
            if (act != (pass == 0u)) {
                continue;
            }
            active_n += act ? 1u : 0u;
            jf(&j, "%s{\"code\":\"%c%X%X%02X%02X\",\"raw\":\"%02X%02X%02X\",\"status\":%u,\"active\":%s,\"pending\":%s,\"confirmed\":%s,\"warning\":%s,\"since_clear\":%s}",
               emitted == 0u ? "" : ",", L[(r[0] >> 6) & 3u], (unsigned)((r[0] >> 4) & 3u), (unsigned)(r[0] & 0x0Fu), (unsigned)r[1], (unsigned)r[2],
               (unsigned)r[0], (unsigned)r[1], (unsigned)r[2], st, act ? "true" : "false", (st & 0x04u) != 0u ? "true" : "false",
               (st & 0x08u) != 0u ? "true" : "false", (st & 0x80u) != 0u ? "true" : "false", (st & 0x20u) != 0u ? "true" : "false");
            emitted++;
        }
    }
    jf(&j, "],\"count\":%u,\"total\":%u,\"more\":%s", n, d->state == 2u ? (unsigned)(d->total > n ? d->total : n) : 0u, d->state == 2u && d->more ? "true" : "false");
    jf(&j, ",\"active_count\":%u}", active_n);
    return j.ov ? 0u : j.n;
}

/* ---------------------------------------------------------------- status */

/* 10v: the last restart in words, for the next car test (WIRE.md 0s). wake_reason_text: how this boot started (esp_reset_reason + wake cause); sleep_reason: why the deep sleep
 * before this boot was entered (hal_note_sleep_why bits, kept in RTC memory across the sleep; "none" after a power-on / crash). */
static void wake_text(const cn_web_in_t *in, char *b, size_t n)
{
    const char *s;
    switch (in->reset_raw) {
    case 1: s = "power-on"; break;
    case 3: s = "software restart"; break;
    case 4: s = "panic (crash)"; break;
    case 5: s = "interrupt watchdog"; break;
    case 6: s = "task watchdog"; break;
    case 7: s = "other watchdog"; break;
    case 9: s = "brownout"; break;
    case 8: s = in->wake_cause == 2u ? "deep sleep, woke by the timer" : in->wake_cause == 1u ? "deep sleep, woke by CAN / voltage" : "deep sleep wake"; break;
    case 0: s = "unknown (mock or no data)"; break;
    default: s = "other reset"; break;
    }
    (void)snprintf(b, n, "%s", s);
}

static void sleep_text(const cn_web_in_t *in, char *b, size_t n)
{
    uint32_t v = in->sleep_why;
    if (v == 0u) {
        (void)snprintf(b, n, "none (no deep sleep before this boot)");
        return;
    }
    unsigned tid = (unsigned)(v & 0xFFu);
    const char *why = (v & 0x800u) != 0u ? "undervoltage" : (v & 0x100u) != 0u ? "requested" : tid == 3u ? "boot check" : tid == 13u ? "fault" : "quiet bus";
    (void)snprintf(b, n, "T%u %s%s%s%s%s, 12 V %u mV", tid, why, (v & 0x200u) != 0u ? ", hold" : "", (v & 0x400u) != 0u ? ", quiet grace was set" : "",
                   (v & 0x1000u) != 0u ? ", timer wake armed" : ", CAN wake only", (v & 0x800u) != 0u ? ", uv guard" : "", (unsigned)(v >> 16));
}

size_t cn_web_status_json(const cn_webwin_t *w, const cn_web_in_t *in, uint32_t now_ms, char *out, size_t cap)
{
    jb_t j = { out, cap, 0, false };
    if (cap == 0u) {
        return 0;
    }
    jf(&j, "{\"api\":1,\"fw\":{\"version\":%u,\"str\":", (unsigned)in->fw_version);
    js(&j, in->fw_str);
    jf(&j, ",\"slot\":");
    js(&j, in->slot);
    jf(&j, ",\"pending_verify\":%s,\"min_version\":%u,\"board\":%u},\"tx_built\":%s,", in->pending_verify ? "true" : "false",
       (unsigned)in->min_version, (unsigned)in->board_id, in->tx_built ? "true" : "false");
    jf(&j, "\"adapter\":{\"state\":");
    js(&j, cn_web_adapter_state_name(in->adapter_state));
    jf(&j, ",\"can_link\":");
    js(&j, cn_web_can_link_name(in->can_link));
    jf(&j, ",\"car\":");
    js(&j, car_text(in));
    jf(&j, ",\"lock_gate\":%s", in->lock_gate != 0u ? "true" : "false");
    if (in->v12_valid) {
        jf(&j, ",\"v12_mv\":%u", (unsigned)in->v12_mv);
    } else {
        jf(&j, ",\"v12_mv\":null");
    }
    jf(&j, ",\"bus_fps\":%u,\"bus_quiet_ms\":%u,\"uptime_s\":%u,\"last_error\":%u,\"reset_reason\":%u,\"wake_cause\":%u,\"reset_raw\":%u,\"sleep_why\":%u,\"mock\":%s",
       (unsigned)in->bus_fps, (unsigned)in->bus_quiet_ms, (unsigned)in->uptime_s, (unsigned)in->last_error,
       (unsigned)in->reset_reason, (unsigned)in->wake_cause, (unsigned)in->reset_raw, (unsigned)in->sleep_why, in->mock ? "true" : "false");
    {
        char tb[96];
        wake_text(in, tb, sizeof tb);
        jf(&j, ",\"wake_reason_text\":");
        js(&j, tb);
        sleep_text(in, tb, sizeof tb);
        jf(&j, ",\"sleep_reason\":");
        js(&j, tb);
        jf(&j, "},");
    }
    jf(&j, "\"ota\":{\"allowed\":%s,\"window_open\":%s,\"window_left_s\":%u,\"state\":%u,\"last_err\":%u,\"last_err_name\":",
       in->ota_allowed ? "true" : "false", in->ota_window_open ? "true" : "false", (unsigned)in->ota_window_left_s,
       (unsigned)in->ota_state, (unsigned)in->ota_last_err);
    js(&j, cn_web_err_name(in->ota_last_err));
    jf(&j, "},\"web\":{\"state\":\"%s\",\"left_s\":%u,\"close_reason\":", w->st == CN_WEB_ON ? "on" : w->st == CN_WEB_CLOSING ? "closing" : "off",
       (unsigned)cn_webwin_left_s(w, now_ms));
    js(&j, cn_web_close_name(w->reason));
    jf(&j, ",\"bad_tries\":%u,\"max_tries\":%u", (unsigned)w->bad_tries, (unsigned)CN_WEB_MAX_BAD_TOKENS);
    jf(&j, ",\"ap_closes\":%u,\"last_close\":", (unsigned)w->close_n);       /* 10u diagnostics since boot */
    js(&j, cn_web_close_name(w->last_close));
    jf(&j, ",\"level_opens\":%u,\"start_fails\":%u", (unsigned)w->lvl_open_n, (unsigned)w->start_fail_n);
    jf(&j, ",\"reopen_ms\":%u,\"ap_start_ms\":%u", (unsigned)w->reopen_ms, (unsigned)w->ap_start_ms);   /* 10w: close request -> open decision; AP start time (firmware side of a reopen) */
    if (w->permanent) {
        /* permanent mode: AP security mode (never the passphrase), SSID, park hold; null = no countdown (car awake / AP off) */
        uint32_t left = cn_webwin_park_left_s(w, now_ms);
        jf(&j, ",\"mode\":\"permanent\",\"owner\":\"%s\",\"ap\":\"%s\",\"ssid\":", cn_webwin_owner_name(w), w->ap_protected ? "protected" : "open");
        js(&j, w->ssid);
        jf(&j, ",\"car_awake\":%s,\"park_hold_min\":%u,\"park_left_s\":", w->awake_prev ? "true" : "false",
           (unsigned)(w->hold_ms / 60000u));
        if (left == UINT32_MAX || w->st != CN_WEB_ON) {
            jf(&j, "null");
        } else {
            jf(&j, "%u", (unsigned)left);
        }
    } else {
        jf(&j, ",\"mode\":\"window\"");
    }
    jf(&j, "}");
    /* appended after "web" (nothing before it moves): Bluetooth pairing state */
    if (in->ble_valid) {
        static const char *const rel[] = { "none", "pending", "done", "failed" };
        jf(&j, ",\"ble\":{\"bonded\":%s,\"window_open\":%s,\"window_left_s\":%u,\"fails\":%u,\"blocked\":%s,\"gen\":%u,"
               "\"advertising\":%s,\"connected\":%s,\"secure\":%s,\"refused\":%u,\"release\":\"%s\","
               "\"replace_open\":%s,\"replace_left_s\":%u,\"replaced\":%u,",
           in->ble_bonded ? "true" : "false", in->ble_window_open ? "true" : "false", (unsigned)in->ble_window_left_s,
           (unsigned)in->ble_fails, in->ble_blocked ? "true" : "false", (unsigned)in->ble_gen,
           in->ble_advertising ? "true" : "false", in->ble_connected ? "true" : "false", in->ble_secure ? "true" : "false",
           (unsigned)in->ble_refused, rel[in->ble_release > 3u ? 0u : in->ble_release],
           in->ble_replace_open ? "true" : "false", (unsigned)in->ble_replace_left_s, (unsigned)in->ble_replaced);
        jf(&j, "\"ctl\":{\"n84\":%u,\"n83\":%u,\"last84\":", (unsigned)in->ble_ctl_n84, (unsigned)in->ble_ctl_n83);      /* 10v: Control writes refused by the parser, the last 0x84 in words */
        js(&j, in->ble_ctl_last);
        jf(&j, "},\"link\":{\"connects\":%u,\"failed\":%u,\"disconnects\":%u,\"short\":%u,\"last_reason\":%u,\"last_fail_status\":%u,\"last_ms\":%u,"
               "\"itvl\":%u,\"latency\":%u,\"timeout\":%u,\"adv_age_s\":%u}}",
           (unsigned)in->ble_connects, (unsigned)in->ble_conn_failed, (unsigned)in->ble_disconnects, (unsigned)in->ble_short_links,
           (unsigned)in->ble_last_disc_reason, (unsigned)in->ble_last_conn_status, (unsigned)in->ble_last_link_ms, (unsigned)in->ble_conn_itvl,
           (unsigned)in->ble_conn_latency, (unsigned)in->ble_conn_timeout, (unsigned)in->ble_adv_age_s);
    } else {
        jf(&j, ",\"ble\":null");
    }
    jf(&j, "}");
    return j.ov ? 0u : j.n;
}
