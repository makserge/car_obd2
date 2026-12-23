/* SPDX-License-Identifier: Apache-2.0 - DID table: validation, safety-core table, decoder, CSV loader */
#include "cn_dtab.h"

#include <string.h>

#include "cn_config.h"

const char *cn_dtab_err_name(cn_dtab_err_t e)
{
    static const char *const n[] = {
        "ok", "arg", "limits", "ecu", "did", "rule", "sig", "sig_dup", "tbm", "mock", "interval", "load",
        "state_did", "cells", "ext_session", "core"
    };
    return (unsigned)e < sizeof n / sizeof n[0] ? n[e] : "?";
}

/* ---------- decoder ---------- */

cn_dec_t cn_dtab_decode(const cn_dtab_rule_t *r, const uint8_t *d, size_t n, int64_t *out)
{
    if (r == NULL || d == NULL || out == NULL || r->len < 1u || r->len > 4u || r->div < 1) {
        return CN_DEC_BAD_RULE;
    }
    if ((size_t)r->offset + (size_t)r->len > n) {
        return CN_DEC_SHORT;
    }
    uint32_t u = 0;
    for (uint8_t i = 0; i < r->len; i++) {
        uint8_t b = (r->flags & CN_DRF_BE) != 0u ? d[r->offset + i] : d[r->offset + r->len - 1u - i];
        u = (u << 8) | b;
    }
    uint32_t mask = r->len == 4u ? 0xFFFFFFFFu : ((1u << (8u * r->len)) - 1u);
    if ((r->flags & CN_DRF_HAS_NA) != 0u && u == (r->na_raw & mask)) {
        return CN_DEC_NA;
    }
    int64_t v = (int64_t)u;
    if ((r->flags & CN_DRF_SIGNED) != 0u && (u & (1u << (8u * r->len - 1u))) != 0u) {
        v -= (int64_t)1 << (8u * r->len);
    }
    /* |v| < 2^32 and |mul| <= 2^31: the product stays inside int64; adding int32 `add` to a quotient
     * that is at most 2^63 - 2^31 in magnitude cannot overflow either. */
    int64_t t = v * (int64_t)r->mul;
    int64_t q = t / (int64_t)r->div;
    int64_t rem = t % (int64_t)r->div;
    if (rem >= 0) {
        if (rem * 2 >= (int64_t)r->div) {
            q += 1;
        }
    } else if (-rem * 2 >= (int64_t)r->div) {
        q -= 1;
    }
    *out = q + (int64_t)r->add;
    return CN_DEC_OK;
}

/* ---------- table helpers ---------- */

int cn_dtab_make_core(const cn_dtab_t *t, cn_did_t out[CN_MAX_DIDS], cn_tables_t *core)
{
    if (t == NULL || out == NULL || core == NULL || t->dids == NULL || t->n_dids == 0u || t->n_dids > CN_MAX_DIDS) {
        return -1;
    }
    for (uint8_t i = 0; i < t->n_dids; i++) {
        const cn_dtab_did_t *d = &t->dids[i];
        uint32_t iv = 0;
        for (uint8_t p = 0; p < CN_PL_NPROF; p++) {
            if (d->interval_ms[p] != 0u && (iv == 0u || d->interval_ms[p] < iv)) {
                iv = d->interval_ms[p];
            }
        }
        out[i].did = d->did;
        out[i].ecu = d->ecu;
        out[i].needs_ext_session = (d->flags & CN_DIDF_EXT_SESSION) != 0u;
        out[i].interval_ms = iv != 0u ? iv : 1000u;
    }
    core->ecus = t->ecus;
    core->n_ecus = t->n_ecus;
    core->dids = out;
    core->n_dids = t->n_dids;
    core->range.did_first = t->cellrange.count != 0u ? t->cellrange.did_first : 0u;     /* the gate's ONE range (2026-12-08) */
    core->range.count = t->cellrange.count;
    core->range.ecu = t->cellrange.count != 0u ? t->cellrange.ecu : 0u;
    return 0;
}

int cn_dtab_find_did_by_signal(const cn_dtab_t *t, uint8_t sig_id)
{
    if (t == NULL) {
        return -1;
    }
    for (uint8_t i = 0; i < t->n_sigs; i++) {
        if (t->sigs[i].sig_id == sig_id) {
            return (int)t->sigs[i].did_idx;
        }
    }
    return -1;
}

uint32_t cn_dtab_load_mrps(const cn_dtab_t *t, uint8_t profile)
{
    if (t == NULL || profile >= CN_PL_NPROF) {
        return 0;
    }
    uint32_t sum = 0;
    for (uint8_t i = 0; i < t->n_dids; i++) {
        uint32_t iv = t->dids[i].interval_ms[profile];
        if (iv != 0u && (t->dids[i].flags & CN_DIDF_CELLPAGE) == 0u) {
            sum += (1000000u + iv - 1u) / iv;
        }
    }
    return sum;
}

uint32_t cn_dtab_max_interval(const cn_dtab_t *t, uint8_t did_idx)
{
    uint32_t m = 0;
    if (t == NULL || did_idx >= t->n_dids) {
        return 0;
    }
    for (uint8_t p = 0; p < CN_PL_NPROF; p++) {
        if (t->dids[did_idx].interval_ms[p] > m) {
            m = t->dids[did_idx].interval_ms[p];
        }
    }
    return m;
}

static bool rule_ok(const cn_dtab_rule_t *r, size_t data_len)
{
    if (r->len < 1u || r->len > 4u || r->div < 1) {
        return false;
    }
    if ((size_t)r->offset + (size_t)r->len > data_len) {
        return false;
    }
    if ((r->flags & ~(uint8_t)(CN_DRF_SIGNED | CN_DRF_BE | CN_DRF_HAS_NA)) != 0u) {
        return false;
    }
    uint32_t mask = r->len == 4u ? 0xFFFFFFFFu : ((1u << (8u * r->len)) - 1u);
    return (r->flags & CN_DRF_HAS_NA) == 0u || r->na_raw <= mask;
}

static cn_dtab_err_t prov_check(uint8_t prov, bool allow_mock)
{
    if (prov == (uint8_t)CN_PROV_VERIFIED) {
        return CN_DTAB_OK;
    }
    if (prov == (uint8_t)CN_PROV_MOCK) {
        return allow_mock ? CN_DTAB_OK : CN_DTAB_ERR_MOCK;
    }
    return CN_DTAB_ERR_TBM;           /* TBM and every undefined value */
}

cn_dtab_err_t cn_dtab_validate(const cn_dtab_t *t, bool allow_mock)
{
    if (t == NULL || t->ecus == NULL || t->dids == NULL || (t->n_sigs != 0u && t->sigs == NULL)) {
        return CN_DTAB_ERR_ARG;
    }
    if (t->n_ecus == 0u || t->n_ecus > CN_MAX_ECUS || t->n_dids == 0u || t->n_dids > CN_MAX_DIDS ||
        t->n_sigs > CN_DTAB_MAX_SIGS) {
        return CN_DTAB_ERR_LIMITS;
    }
    /* provenance first: a template full of TBM must report TBM, not a secondary error */
    for (uint8_t i = 0; i < t->n_ecus; i++) {
        cn_dtab_err_t e = prov_check(t->ecu_prov[i], allow_mock);
        if (e != CN_DTAB_OK) {
            return e;
        }
    }
    for (uint8_t i = 0; i < t->n_dids; i++) {
        cn_dtab_err_t e = prov_check(t->dids[i].prov, allow_mock);
        if (e != CN_DTAB_OK) {
            return e;
        }
    }
    if (t->cellrange.count != 0u) {                                     /* the cell range is checked like a row */
        cn_dtab_err_t e = prov_check(t->cellrange.prov, allow_mock);
        if (e != CN_DTAB_OK) {
            return e;
        }
    }
    /* L-1: a VERIFIED row must not carry a placeholder-like id (0 / 0xFFFF), which a forgotten field or a copy error produces */
    for (uint8_t i = 0; i < t->n_ecus; i++) {
        if (t->ecus[i].req_id == 0u || t->ecus[i].resp_id == 0u) {
            return CN_DTAB_ERR_ECU;
        }
    }
    for (uint8_t i = 0; i < t->n_dids; i++) {
        if (t->dids[i].did == 0x0000u || t->dids[i].did == 0xFFFFu) {
            return CN_DTAB_ERR_DID;
        }
    }
    uint8_t cell_cover[CN_CELL_MAX];
    memset(cell_cover, 0, sizeof cell_cover);
    unsigned n_pages = 0;
    if (t->cells.count > CN_CELL_MAX) {
        return CN_DTAB_ERR_CELLS;
    }
    for (uint8_t i = 0; i < t->n_dids; i++) {
        const cn_dtab_did_t *d = &t->dids[i];
        if (d->ecu >= t->n_ecus) {
            return CN_DTAB_ERR_ECU;
        }
        if (d->rsp_len < 1u || (size_t)d->rsp_len + 3u > CN_ISOTP_MAX_PAYLOAD) {
            return CN_DTAB_ERR_DID;
        }
        for (uint8_t j = 0; j < i; j++) {
            if (t->dids[j].did == d->did) {
                return CN_DTAB_ERR_DID;
            }
        }
        if ((d->flags & CN_DIDF_EXT_SESSION) != 0u) {
            return CN_DTAB_ERR_EXT_SESSION;
        }
        if ((d->flags & ~(uint8_t)(CN_DIDF_EXT_SESSION | CN_DIDF_CELLPAGE | CN_DIDF_NO_BATCH)) != 0u) {
            return CN_DTAB_ERR_DID;
        }
        for (uint8_t p = 0; p < CN_PL_NPROF; p++) {
            if (d->interval_ms[p] != 0u && d->interval_ms[p] < CN_DTAB_MIN_INTERVAL_MS) {
                return CN_DTAB_ERR_INTERVAL;
            }
        }
        if ((d->flags & CN_DIDF_CELLPAGE) != 0u) {
            if (t->cells.count == 0u || !rule_ok(&t->cells.rule, d->rsp_len)) {
                return CN_DTAB_ERR_CELLS;
            }
            if (d->interval_ms[0] != 0u || d->interval_ms[1] != 0u || d->interval_ms[2] != 0u) {
                return CN_DTAB_ERR_CELLS;               /* a cell page is read on demand only */
            }
            unsigned span = (unsigned)d->rsp_len - t->cells.rule.offset;
            if (span % t->cells.rule.len != 0u) {
                return CN_DTAB_ERR_CELLS;
            }
            unsigned n = span / t->cells.rule.len;
            if ((unsigned)d->cell_first + n > t->cells.count) {
                return CN_DTAB_ERR_CELLS;
            }
            for (unsigned k = 0; k < n; k++) {
                if (cell_cover[d->cell_first + k] != 0u) {
                    return CN_DTAB_ERR_CELLS;           /* overlap */
                }
                cell_cover[d->cell_first + k] = 1u;
            }
            n_pages++;
        }
    }
    const cn_dtab_cellrange_t *cr = &t->cellrange;
    if (cr->count != 0u) {
        /* 2026-12-08: the cells come from ONE DID range, never from CELLPAGE rows as well */
        if (n_pages != 0u || t->cells.count != cr->count || cr->count > CN_CELL_MAX) {
            return CN_DTAB_ERR_CELLS;
        }
        uint32_t last = (uint32_t)cr->did_first + (uint32_t)cr->count - 1u;
        if (cr->did_first == 0u || last > 0xFFFEu || cr->ecu >= t->n_ecus) {
            return CN_DTAB_ERR_CELLS;                   /* DID 0 / no wrap past 0xFFFE / a real ECU */
        }
        if (cr->rsp_len < 1u || (size_t)cr->rsp_len + 3u > CN_ISOTP_MAX_PAYLOAD || !rule_ok(&t->cells.rule, cr->rsp_len) ||
            (unsigned)cr->rsp_len != (unsigned)t->cells.rule.offset + (unsigned)t->cells.rule.len) {
            return CN_DTAB_ERR_CELLS;                   /* one cell per DID, exactly: the answer is the rule's bytes and nothing else */
        }
        for (uint8_t i = 0; i < t->n_dids; i++) {
            if (t->dids[i].did >= cr->did_first && t->dids[i].did <= last) {
                return CN_DTAB_ERR_DID;                 /* an exact row inside the range: one DID would be covered twice */
            }
        }
    } else if (t->cells.count != 0u) {
        if (n_pages == 0u) {
            return CN_DTAB_ERR_CELLS;
        }
        for (unsigned k = 0; k < t->cells.count; k++) {
            if (cell_cover[k] == 0u) {
                return CN_DTAB_ERR_CELLS;               /* gap */
            }
        }
    }
    for (uint8_t i = 0; i < t->n_sigs; i++) {
        const cn_dtab_sig_t *s = &t->sigs[i];
        const cn_sigdef_t *def = cn_sig_find(s->sig_id);
        if (def == NULL || s->did_idx >= t->n_dids || (t->dids[s->did_idx].flags & CN_DIDF_CELLPAGE) != 0u) {
            return CN_DTAB_ERR_SIG;
        }
        if (!rule_ok(&s->rule, t->dids[s->did_idx].rsp_len)) {
            return CN_DTAB_ERR_RULE;
        }
        if (s->has_range && (s->min_raw > s->max_raw || s->min_raw < def->min_raw || s->max_raw > def->max_raw)) {
            return CN_DTAB_ERR_SIG;
        }
        for (uint8_t j = 0; j < i; j++) {
            if (t->sigs[j].sig_id == s->sig_id) {
                return CN_DTAB_ERR_SIG_DUP;
            }
        }
    }
    /* DRIVE_STATE and CHARGE_STATE: bound to a DID that is polled in every profile (review B1) */
    static const uint8_t state_ids[2] = { 0x18u, 0x13u };
    for (unsigned k = 0; k < 2u && t->no_state_dids; k++) {            /* fixed-profile mode: a state signal here would be unbound by the poller */
        if (cn_dtab_find_did_by_signal(t, state_ids[k]) >= 0) {
            return CN_DTAB_ERR_STATE_DID;
        }
    }
    for (unsigned k = 0; k < 2u && !t->no_state_dids; k++) {
        int di = cn_dtab_find_did_by_signal(t, state_ids[k]);
        if (di < 0) {
            return CN_DTAB_ERR_STATE_DID;
        }
        for (uint8_t p = 0; p < CN_PL_NPROF; p++) {
            if (t->dids[di].interval_ms[p] == 0u) {
                return CN_DTAB_ERR_STATE_DID;
            }
        }
        /* M-4: a complete state map, so that a mis-decoded value reads as "unknown" instead of switching off
         * the park cap / DRIVE_OFF */
        uint32_t map = 0;
        for (uint8_t i = 0; i < t->n_sigs; i++) {
            if (t->sigs[i].sig_id == state_ids[k]) {
                map = t->sigs[i].state_map;
            }
        }
        uint32_t need = state_ids[k] == 0x18u ? 0x5u : 0xCu;              /* DRIVE: 0 and 2; CHARGE: 2 and 3 */
        if ((map & need) != need || (state_ids[k] == 0x13u && (map & ~0xCu) == 0u)) {
            return CN_DTAB_ERR_STATE_DID;
        }
    }
    for (uint8_t p = 0; p < CN_PL_NPROF; p++) {
        if (cn_dtab_load_mrps(t, p) > CN_DTAB_MAX_LOAD_MRPS) {
            return CN_DTAB_ERR_LOAD;
        }
    }
    cn_did_t core_dids[CN_MAX_DIDS];
    cn_tables_t core;
    if (cn_dtab_make_core(t, core_dids, &core) != 0 || !cn_tables_valid(&core)) {
        return CN_DTAB_ERR_CORE;
    }
    return CN_DTAB_OK;
}

/* ---------- CSV loader ---------- */

typedef struct {
    char *f[17];
    unsigned n;
} fields_t;

static bool parse_num(const char *s, int base, int64_t lo, int64_t hi, int64_t *out)
{
    if (*s == '\0') {
        return false;
    }
    bool neg = false;
    if (*s == '-') {
        neg = true;
        s++;
    }
    if (base == 16 && s[0] == '0' && (s[1] == 'x' || s[1] == 'X')) {
        s += 2;
    }
    if (*s == '\0') {
        return false;
    }
    uint64_t v = 0;
    for (; *s != '\0'; s++) {
        unsigned dgt;
        if (*s >= '0' && *s <= '9') {
            dgt = (unsigned)(*s - '0');
        } else if (base == 16 && *s >= 'a' && *s <= 'f') {
            dgt = (unsigned)(*s - 'a') + 10u;
        } else if (base == 16 && *s >= 'A' && *s <= 'F') {
            dgt = (unsigned)(*s - 'A') + 10u;
        } else {
            return false;
        }
        v = v * (uint64_t)base + dgt;
        if (v > ((uint64_t)1 << 40)) {
            return false;
        }
    }
    int64_t sv = neg ? -(int64_t)v : (int64_t)v;
    if (sv < lo || sv > hi) {
        return false;
    }
    *out = sv;
    return true;
}

static bool is_dash(const char *s) { return s[0] == '-' && s[1] == '\0'; }
static bool is_tbm(const char *s) { return strcmp(s, "TBM") == 0; }

static bool parse_prov(const char *s, uint8_t *out)
{
    if (strcmp(s, "TBM") == 0) { *out = (uint8_t)CN_PROV_TBM; return true; }
    if (strcmp(s, "MOCK") == 0) { *out = (uint8_t)CN_PROV_MOCK; return true; }
    if (strcmp(s, "VERIFIED") == 0) { *out = (uint8_t)CN_PROV_VERIFIED; return true; }
    return false;
}

/* rule fields: s|u, le|be, na_hex|-, mul, div, add (offset and len are set by the caller) */
static bool parse_rule(char *const *f, cn_dtab_rule_t *r)
{
    int64_t v;
    r->flags = 0;
    if (strcmp(f[0], "s") == 0) {
        r->flags |= CN_DRF_SIGNED;
    } else if (strcmp(f[0], "u") != 0) {
        return false;
    }
    if (strcmp(f[1], "be") == 0) {
        r->flags |= CN_DRF_BE;
    } else if (strcmp(f[1], "le") != 0) {
        return false;
    }
    r->na_raw = 0;
    if (!is_dash(f[2])) {
        if (!parse_num(f[2], 16, 0, 0xFFFFFFFFLL, &v)) {
            return false;
        }
        r->na_raw = (uint32_t)v;
        r->flags |= CN_DRF_HAS_NA;
    }
    if (!parse_num(f[3], 10, INT32_MIN, INT32_MAX, &v)) {
        return false;
    }
    r->mul = (int32_t)v;
    if (!parse_num(f[4], 10, 1, INT32_MAX, &v)) {
        return false;
    }
    r->div = (int32_t)v;
    if (!parse_num(f[5], 10, INT32_MIN, INT32_MAX, &v)) {
        return false;
    }
    r->add = (int32_t)v;
    return true;
}

static fields_t split(char *line)
{
    fields_t fl;
    fl.n = 0;
    char *p = line;
    for (;;) {
        while (*p == ' ' || *p == '\t') {
            p++;
        }
        if (fl.n >= 16u) {
            fl.n = 17u;               /* too many fields */
            return fl;
        }
        fl.f[fl.n++] = p;
        char *c = strchr(p, ',');
        char *e = c != NULL ? c : p + strlen(p);
        char *stop = e;
        while (e > p && (e[-1] == ' ' || e[-1] == '\t' || e[-1] == '\r')) {
            e--;
        }
        *e = '\0';
        if (c == NULL) {
            break;
        }
        (void)stop;
        p = c + 1;
    }
    return fl;
}

#define FAIL(code) do { res.err = (code); return res; } while (0)

static cn_dload_result_t load_ecu(const fields_t *fl, cn_dtab_store_t *st, cn_dload_result_t res)
{
    int64_t v;
    if (fl->n != 5u) { FAIL(CN_DLOAD_ERR_FIELD); }
    if (st->tab.n_ecus >= CN_MAX_ECUS) { FAIL(CN_DLOAD_ERR_TOO_MANY); }
    cn_ecu_t *e = &st->ecus[st->tab.n_ecus];
    uint8_t prov;
    bool tbm = false;
    if (is_tbm(fl->f[1]) || is_tbm(fl->f[2])) {
        tbm = true;
    } else {
        if (!parse_num(fl->f[1], 16, 0, 0x1FFFFFFFLL, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
        e->req_id = (uint32_t)v;
        if (!parse_num(fl->f[2], 16, 0, 0x1FFFFFFFLL, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
        e->resp_id = (uint32_t)v;
    }
    if (strcmp(fl->f[3], "ext") == 0) {
        e->ext = true;
    } else if (strcmp(fl->f[3], "std") != 0) {
        FAIL(CN_DLOAD_ERR_FIELD);
    }
    if (!parse_prov(fl->f[4], &prov)) { FAIL(CN_DLOAD_ERR_FIELD); }
    st->tab.ecu_prov[st->tab.n_ecus] = tbm ? (uint8_t)CN_PROV_TBM : prov;
    st->tab.n_ecus++;
    return res;
}

static cn_dload_result_t load_did(fields_t *fl, cn_dtab_store_t *st, cn_dload_result_t res)
{
    int64_t v;
    if (fl->n != 10u) { FAIL(CN_DLOAD_ERR_FIELD); }
    if (st->tab.n_dids >= CN_MAX_DIDS) { FAIL(CN_DLOAD_ERR_TOO_MANY); }
    cn_dtab_did_t *d = &st->dids[st->tab.n_dids];
    bool tbm = is_tbm(fl->f[1]);
    if (!tbm) {
        if (!parse_num(fl->f[1], 16, 0, 0xFFFF, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
        d->did = (uint16_t)v;
    }
    if (!parse_num(fl->f[2], 10, 0, 255, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
    if (v >= (int64_t)st->tab.n_ecus) { FAIL(CN_DLOAD_ERR_REF); }
    d->ecu = (uint8_t)v;
    if (!parse_num(fl->f[3], 10, 0, 255, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
    d->rsp_len = (uint8_t)v;
    for (unsigned p = 0; p < CN_PL_NPROF; p++) {
        if (!parse_num(fl->f[4 + p], 10, 0, 3600000, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
        d->interval_ms[p] = (uint32_t)v;
    }
    if (!is_dash(fl->f[7])) {
        char *tok = fl->f[7];
        while (tok != NULL && *tok != '\0') {
            char *plus = strchr(tok, '+');
            if (plus != NULL) {
                *plus = '\0';
            }
            if (strcmp(tok, "ext") == 0) {
                d->flags |= CN_DIDF_EXT_SESSION;
            } else if (strcmp(tok, "cell") == 0) {
                d->flags |= CN_DIDF_CELLPAGE;
            } else if (strcmp(tok, "nobatch") == 0) {
                d->flags |= CN_DIDF_NO_BATCH;
            } else {
                FAIL(CN_DLOAD_ERR_FIELD);
            }
            tok = plus != NULL ? plus + 1 : NULL;
        }
    }
    if (!parse_num(fl->f[8], 10, 0, 255, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
    d->cell_first = (uint8_t)v;
    uint8_t prov;
    if (!parse_prov(fl->f[9], &prov)) { FAIL(CN_DLOAD_ERR_FIELD); }
    d->prov = tbm ? (uint8_t)CN_PROV_TBM : prov;
    st->tab.n_dids++;
    return res;
}

static cn_dload_result_t load_sig(const fields_t *fl, cn_dtab_store_t *st, cn_dload_result_t res)
{
    int64_t v;
    if (fl->n != 13u && fl->n != 14u) { FAIL(CN_DLOAD_ERR_FIELD); }
    if (st->tab.n_sigs >= CN_DTAB_MAX_SIGS) { FAIL(CN_DLOAD_ERR_TOO_MANY); }
    cn_dtab_sig_t *g = &st->sigs[st->tab.n_sigs];
    const cn_sigdef_t *def = cn_sig_find_by_name(fl->f[1]);
    if (def == NULL) {
        if (!parse_num(fl->f[1], 10, 1, 255, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
        def = cn_sig_find((uint8_t)v);
    }
    if (def == NULL) { FAIL(CN_DLOAD_ERR_REF); }
    g->sig_id = def->id;
    if (!parse_num(fl->f[2], 10, 0, 255, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
    if (v >= (int64_t)st->tab.n_dids) { FAIL(CN_DLOAD_ERR_REF); }
    g->did_idx = (uint8_t)v;
    if (!parse_num(fl->f[3], 10, 0, 255, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
    g->rule.offset = (uint8_t)v;
    if (!parse_num(fl->f[4], 10, 1, 4, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
    g->rule.len = (uint8_t)v;
    if (!parse_rule(&fl->f[5], &g->rule)) { FAIL(CN_DLOAD_ERR_FIELD); }
    bool d1 = is_dash(fl->f[11]);
    bool d2 = is_dash(fl->f[12]);
    if (d1 != d2) { FAIL(CN_DLOAD_ERR_FIELD); }
    if (!d1) {
        if (!parse_num(fl->f[11], 10, -((int64_t)1 << 40), (int64_t)1 << 40, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
        g->min_raw = v;
        if (!parse_num(fl->f[12], 10, -((int64_t)1 << 40), (int64_t)1 << 40, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
        g->max_raw = v;
        g->has_range = true;
    }
    g->state_map = 0;
    if (fl->n == 14u && !is_dash(fl->f[13])) {
        char *tok = fl->f[13];
        while (tok != NULL && *tok != 0) {
            char *plus = strchr(tok, '+');
            if (plus != NULL) {
                *plus = 0;
            }
            if (!parse_num(tok, 10, 0, 31, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
            g->state_map |= (uint32_t)1u << (unsigned)v;
            tok = plus != NULL ? plus + 1 : NULL;
        }
    }
    st->tab.n_sigs++;
    return res;
}

static cn_dload_result_t load_cells(const fields_t *fl, cn_dtab_store_t *st, cn_dload_result_t res)
{
    int64_t v;
    if (fl->n != 10u) { FAIL(CN_DLOAD_ERR_FIELD); }
    if (!parse_num(fl->f[1], 10, 0, CN_CELL_MAX, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
    st->tab.cells.count = (uint8_t)v;
    if (!parse_num(fl->f[2], 10, 0, 255, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
    st->tab.cells.rule.offset = (uint8_t)v;
    if (!parse_num(fl->f[3], 10, 1, 4, &v)) { FAIL(CN_DLOAD_ERR_FIELD); }
    st->tab.cells.rule.len = (uint8_t)v;
    if (!parse_rule(&fl->f[4], &st->tab.cells.rule)) { FAIL(CN_DLOAD_ERR_FIELD); }
    return res;
}

cn_dload_result_t cn_dtab_load_csv(const char *text, size_t len, cn_dtab_store_t *st)
{
    cn_dload_result_t res = { CN_DLOAD_OK, 0 };
    if (text == NULL || st == NULL) {
        res.err = CN_DLOAD_ERR_ARG;
        return res;
    }
    memset(st, 0, sizeof *st);
    st->tab.ecus = st->ecus;
    st->tab.dids = st->dids;
    st->tab.sigs = st->sigs;
    bool header = false;
    size_t pos = 0;
    uint32_t lineno = 0;
    while (pos < len) {
        char line[CN_DLOAD_MAX_LINE + 1u];
        size_t n = 0;
        lineno++;
        res.line = lineno;
        while (pos < len && text[pos] != '\n') {
            if (n >= CN_DLOAD_MAX_LINE) {
                res.err = CN_DLOAD_ERR_LINE_TOO_LONG;
                return res;
            }
            line[n++] = text[pos++];
        }
        pos++;
        line[n] = '\0';
        char *s = line;
        while (*s == ' ' || *s == '\t' || *s == '\r') {
            s++;
        }
        if (*s == '\0') {
            continue;
        }
        if (!header) {
            if (strncmp(s, "# carnav-dtab proto=1", 21) != 0) {
                res.err = CN_DLOAD_ERR_HEADER;
                return res;
            }
            header = true;
            continue;
        }
        if (*s == '#') {
            continue;
        }
        fields_t fl = split(s);
        if (fl.n > 16u) {
            res.err = CN_DLOAD_ERR_FIELD;
            return res;
        }
        if (strcmp(fl.f[0], "ecu") == 0) {
            res = load_ecu(&fl, st, res);
        } else if (strcmp(fl.f[0], "did") == 0) {
            res = load_did(&fl, st, res);
        } else if (strcmp(fl.f[0], "sig") == 0) {
            res = load_sig(&fl, st, res);
        } else if (strcmp(fl.f[0], "cells") == 0) {
            res = load_cells(&fl, st, res);
        } else {
            res.err = CN_DLOAD_ERR_KIND;
        }
        if (res.err != CN_DLOAD_OK) {
            return res;
        }
    }
    if (!header) {
        res.err = CN_DLOAD_ERR_HEADER;
        res.line = 1;
        return res;
    }
    res.line = 0;
    return res;
}
