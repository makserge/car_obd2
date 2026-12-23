/* SPDX-License-Identifier: Apache-2.0
 * Scenario CSV parser (spec 5.1). Pure C, no libc parsing helpers, no floats, bounded storage.
 *
 * File layout:
 *   # carnav-scenario proto=1.0          <- first non-blank line: protocol version (newer major refused)
 *   t_s,mode,bus_fps,v12_mV,...,expect_state   <- column header; any order; unknown names = signal columns
 *   0,step,0,12450,...,LISTEN_ONLY_ASLEEP
 * Lines starting with '#' after the version line are comments. Required columns: t_s, bus_fps,
 * v12_mV. Optional: mode (step), bus_err (0), uds (ok), ble (up), expect_state (none). */
#include "cn_mock_can.h"

#include <string.h>

#define MAX_COLS 32u

typedef enum { K_T, K_MODE, K_FPS, K_V12, K_ERR, K_UDS, K_BLE, K_EXPECT, K_SIG } kind_t;

typedef struct {
    kind_t kind;
    uint8_t sig;
} col_t;

static const char *const k_state_names[CN_ST_COUNT] = {
    "BOOT", "LISTEN_ONLY_ASLEEP", "CAR_AWAKE_PASSIVE", "ACTIVE_POLLING",
    "CHARGING_POLLING", "ADAPTER_SLEEP", "FAULT"
};

const char *cn_scn_state_name(int state)
{
    return (state >= 0 && state < (int)CN_ST_COUNT) ? k_state_names[state] : "?";
}

static cn_scn_result_t res(cn_scn_err_t e, uint32_t line)
{
    cn_scn_result_t r;
    r.err = e;
    r.line = line;
    return r;
}

static bool eq(const char *s, size_t n, const char *lit)
{
    size_t l = strlen(lit);
    return n == l && memcmp(s, lit, n) == 0;
}

static void trim(const char **s, size_t *n)
{
    while (*n > 0u && (**s == ' ' || **s == '\t' || **s == '\r')) {
        (*s)++;
        (*n)--;
    }
    while (*n > 0u && ((*s)[*n - 1u] == ' ' || (*s)[*n - 1u] == '\t' || (*s)[*n - 1u] == '\r')) {
        (*n)--;
    }
}

/* unsigned integer without sign or decimals, <= max */
static bool parse_uint(const char *s, size_t n, uint32_t max, uint32_t *out)
{
    if (n == 0u || n > 9u) {
        return false;
    }
    uint32_t v = 0;
    for (size_t i = 0; i < n; i++) {
        if (s[i] < '0' || s[i] > '9') {
            return false;
        }
        v = v * 10u + (uint32_t)(s[i] - '0');
    }
    if (v > max) {
        return false;
    }
    *out = v;
    return true;
}

/* [-]digits[.digits(<=3)] -> value x 1000, |value| <= 2,000,000 */
static bool parse_fixed3(const char *s, size_t n, int32_t *out)
{
    if (n == 0u) {
        return false;
    }
    bool neg = false;
    size_t i = 0;
    if (s[0] == '-') {
        neg = true;
        i = 1;
    }
    if (i >= n) {
        return false;
    }
    int64_t ip = 0;
    size_t nd = 0;
    while (i < n && s[i] >= '0' && s[i] <= '9') {
        ip = ip * 10 + (s[i] - '0');
        if (ip > 2000000) {
            return false;
        }
        i++;
        nd++;
    }
    if (nd == 0u) {
        return false;
    }
    int64_t frac = 0;
    if (i < n) {
        if (s[i] != '.') {
            return false;
        }
        i++;
        size_t fd = 0;
        while (i < n && s[i] >= '0' && s[i] <= '9') {
            if (fd >= 3u) {
                return false;
            }
            frac = frac * 10 + (s[i] - '0');
            fd++;
            i++;
        }
        if (fd == 0u || i != n) {
            return false;
        }
        for (; fd < 3u; fd++) {
            frac *= 10;
        }
    }
    int64_t v = ip * 1000 + frac;
    *out = (int32_t)(neg ? -v : v);
    return true;
}

static bool valid_name(const char *s, size_t n)
{
    if (n == 0u || n >= CN_SCN_SIG_NAME_LEN) {
        return false;
    }
    for (size_t i = 0; i < n; i++) {
        char c = s[i];
        if (!((c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '_')) {
            return false;
        }
    }
    return true;
}

/* splits at ',' : returns false when no more fields */
static bool next_field(const char *line, size_t len, size_t *pos, const char **fs, size_t *fl)
{
    if (*pos > len) {
        return false;
    }
    size_t start = *pos;
    size_t i = start;
    while (i < len && line[i] != ',') {
        i++;
    }
    *fs = &line[start];
    *fl = i - start;
    *pos = i + 1u;
    trim(fs, fl);
    return true;
}

static cn_scn_result_t parse_header(const char *line, size_t len, cn_scenario_t *out)
{
    static const char pre[] = "# carnav-scenario proto=";
    size_t pl = sizeof pre - 1u;
    if (len < pl || memcmp(line, pre, pl) != 0) {
        return res(CN_SCN_ERR_HEADER, 0);
    }
    size_t i = pl;
    uint32_t major = 0, minor = 0;
    size_t j = i;
    while (j < len && line[j] != '.') {
        j++;
    }
    if (j >= len || !parse_uint(&line[i], j - i, 255u, &major)) {
        return res(CN_SCN_ERR_HEADER, 0);
    }
    const char *ms = &line[j + 1u];
    size_t ml = len - (j + 1u);
    trim(&ms, &ml);
    if (!parse_uint(ms, ml, 255u, &minor)) {
        return res(CN_SCN_ERR_HEADER, 0);
    }
    if (major > CN_SCN_PROTO_MAJOR) {
        return res(CN_SCN_ERR_VERSION, 0);
    }
    out->proto_major = (uint8_t)major;
    out->proto_minor = (uint8_t)minor;
    return res(CN_SCN_OK, 0);
}

static cn_scn_result_t parse_columns(const char *line, size_t len, cn_scenario_t *out, col_t *cols, size_t *ncols, uint32_t ln)
{
    bool have_t = false, have_fps = false, have_v12 = false;
    bool seen[K_SIG] = { false };
    size_t pos = 0, n = 0;
    const char *fs;
    size_t fl;
    while (next_field(line, len, &pos, &fs, &fl)) {
        if (n >= MAX_COLS || fl == 0u) {
            return res(CN_SCN_ERR_COLUMNS, ln);
        }
        kind_t k = K_SIG;
        if (eq(fs, fl, "t_s")) { k = K_T; have_t = true; }
        else if (eq(fs, fl, "mode")) { k = K_MODE; }
        else if (eq(fs, fl, "bus_fps")) { k = K_FPS; have_fps = true; }
        else if (eq(fs, fl, "v12_mV")) { k = K_V12; have_v12 = true; }
        else if (eq(fs, fl, "bus_err")) { k = K_ERR; }
        else if (eq(fs, fl, "uds")) { k = K_UDS; }
        else if (eq(fs, fl, "ble")) { k = K_BLE; }
        else if (eq(fs, fl, "expect_state")) { k = K_EXPECT; }
        if (k != K_SIG) {
            if (seen[k]) {
                return res(CN_SCN_ERR_COLUMNS, ln);
            }
            seen[k] = true;
            cols[n].kind = k;
            cols[n].sig = 0;
        } else {
            if (!valid_name(fs, fl) || out->n_sig >= CN_SCN_MAX_SIG) {
                return res(CN_SCN_ERR_COLUMNS, ln);
            }
            for (uint8_t s = 0; s < out->n_sig; s++) {
                if (eq(fs, fl, out->sig_name[s])) {
                    return res(CN_SCN_ERR_COLUMNS, ln);     /* duplicate */
                }
            }
            memcpy(out->sig_name[out->n_sig], fs, fl);
            out->sig_name[out->n_sig][fl] = '\0';
            cols[n].kind = K_SIG;
            cols[n].sig = out->n_sig;
            out->n_sig++;
        }
        n++;
    }
    if (!have_t || !have_fps || !have_v12) {
        return res(CN_SCN_ERR_COLUMNS, ln);
    }
    *ncols = n;
    return res(CN_SCN_OK, 0);
}

static cn_scn_result_t parse_row(const char *line, size_t len, cn_scenario_t *out, const col_t *cols, size_t ncols, uint32_t ln)
{
    cn_scn_row_t row;
    memset(&row, 0, sizeof row);
    row.ble_up = true;
    row.expect_state = -1;
    if (out->n_rows > 0u) {
        memcpy(row.sig, out->rows[out->n_rows - 1u].sig, sizeof row.sig);   /* empty signal cell = hold */
    }
    bool got_t = false, got_fps = false, got_v12 = false;
    size_t pos = 0, c = 0;
    const char *fs;
    size_t fl;
    while (next_field(line, len, &pos, &fs, &fl)) {
        if (c >= ncols) {
            return res(CN_SCN_ERR_FIELD, ln);
        }
        uint32_t u = 0;
        int32_t fx = 0;
        switch (cols[c].kind) {
        case K_T:
            if (!parse_fixed3(fs, fl, &fx) || fx < 0) {
                return res(CN_SCN_ERR_FIELD, ln);
            }
            row.t_ms = (uint32_t)fx;
            got_t = true;
            break;
        case K_MODE:
            if (fl == 0u || eq(fs, fl, "step")) {
                row.ramp = false;
            } else if (eq(fs, fl, "ramp")) {
                row.ramp = true;
            } else {
                return res(CN_SCN_ERR_FIELD, ln);
            }
            break;
        case K_FPS:
            if (!parse_uint(fs, fl, CN_SCN_MAX_BUS_FPS, &u)) {
                return res(CN_SCN_ERR_FIELD, ln);
            }
            row.bus_fps = (uint16_t)u;
            got_fps = true;
            break;
        case K_V12:
            if (!parse_uint(fs, fl, CN_SCN_MAX_V12_MV, &u)) {
                return res(CN_SCN_ERR_FIELD, ln);
            }
            row.v12_mv = (uint16_t)u;
            got_v12 = true;
            break;
        case K_ERR:
            if (fl == 0u) {
                row.bus_err = 0;
            } else if (!parse_uint(fs, fl, 1u, &u)) {
                return res(CN_SCN_ERR_FIELD, ln);
            } else {
                row.bus_err = (uint8_t)u;
            }
            break;
        case K_UDS:
            if (fl == 0u || eq(fs, fl, "ok")) { row.uds = (uint8_t)CN_UDS_MODE_OK; }
            else if (eq(fs, fl, "timeout")) { row.uds = (uint8_t)CN_UDS_MODE_TIMEOUT; }
            else if (eq(fs, fl, "nrc22")) { row.uds = (uint8_t)CN_UDS_MODE_NRC22; }
            else if (eq(fs, fl, "nrc31")) { row.uds = (uint8_t)CN_UDS_MODE_NRC31; }
            else { return res(CN_SCN_ERR_FIELD, ln); }
            break;
        case K_BLE:
            if (fl == 0u || eq(fs, fl, "up")) { row.ble_up = true; }
            else if (eq(fs, fl, "drop")) { row.ble_up = false; }
            else { return res(CN_SCN_ERR_FIELD, ln); }
            break;
        case K_EXPECT:
            row.expect_state = -1;
            if (fl != 0u) {
                bool found = false;
                for (int s = 0; s < (int)CN_ST_COUNT; s++) {
                    if (eq(fs, fl, k_state_names[s])) {
                        row.expect_state = (int8_t)s;
                        found = true;
                        break;
                    }
                }
                if (!found) {
                    return res(CN_SCN_ERR_FIELD, ln);
                }
            }
            break;
        case K_SIG:
        default:
            if (fl != 0u) {
                if (!parse_fixed3(fs, fl, &fx)) {
                    return res(CN_SCN_ERR_FIELD, ln);
                }
                row.sig[cols[c].sig] = fx;
            }
            break;
        }
        c++;
    }
    if (c != ncols || !got_t || !got_fps || !got_v12) {
        return res(CN_SCN_ERR_FIELD, ln);
    }
    if (out->n_rows > 0u && row.t_ms <= out->rows[out->n_rows - 1u].t_ms) {
        return res(CN_SCN_ERR_ORDER, ln);
    }
    if (out->n_rows >= CN_SCN_MAX_ROWS) {
        return res(CN_SCN_ERR_TOO_MANY_ROWS, ln);
    }
    out->rows[out->n_rows] = row;
    out->n_rows++;
    return res(CN_SCN_OK, 0);
}

cn_scn_result_t cn_scn_parse(const char *text, size_t len, cn_scenario_t *out)
{
    if (text == NULL || out == NULL) {
        return res(CN_SCN_ERR_ARG, 0);
    }
    memset(out, 0, sizeof *out);
    col_t cols[MAX_COLS];
    size_t ncols = 0;
    int stage = 0;      /* 0 version line, 1 column line, 2 rows */
    uint32_t ln = 0;
    size_t i = 0;
    while (i < len) {
        size_t e = i;
        while (e < len && text[e] != '\n') {
            e++;
        }
        ln++;
        const char *line = &text[i];
        size_t ll = e - i;
        i = e + 1u;
        if (ll > CN_SCN_MAX_LINE) {
            return res(CN_SCN_ERR_LINE_TOO_LONG, ln);
        }
        const char *t = line;
        size_t tl = ll;
        trim(&t, &tl);
        if (tl == 0u) {
            continue;
        }
        cn_scn_result_t r;
        if (stage == 0) {
            r = parse_header(t, tl, out);
            if (r.err != CN_SCN_OK) {
                r.line = ln;
                return r;
            }
            stage = 1;
            continue;
        }
        if (t[0] == '#') {
            continue;
        }
        if (stage == 1) {
            r = parse_columns(t, tl, out, cols, &ncols, ln);
            if (r.err != CN_SCN_OK) {
                return r;
            }
            stage = 2;
            continue;
        }
        r = parse_row(t, tl, out, cols, ncols, ln);
        if (r.err != CN_SCN_OK) {
            return r;
        }
    }
    if (stage == 0) {
        return res(CN_SCN_ERR_HEADER, 0);
    }
    if (stage == 1) {
        return res(CN_SCN_ERR_COLUMNS, 0);
    }
    if (out->n_rows == 0u) {
        return res(CN_SCN_ERR_EMPTY, 0);
    }
    return res(CN_SCN_OK, 0);
}
