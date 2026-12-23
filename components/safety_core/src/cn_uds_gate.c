/* SPDX-License-Identifier: Apache-2.0
 * The single TX gate. See cn_uds_gate.h. The only call of hal->can_tx in the safety core is in
 * cn_can_tx_gate_submit(). */
#include "cn_uds_gate.h"

#include <string.h>

typedef struct {
    uint8_t lo, hi;
    const char *name;
} forbidden_t;

/* Explicit hard-deny list (spec 4.4). Anything not whitelisted is denied anyway; this list gives
 * the forbidden services their own reason code and name for tests and logs. */
static const forbidden_t k_forbidden[] = {
    { 0x01, 0x0A, "OBD-II mode 01-0A" },
    { 0x11, 0x11, "ECUReset" },
    { 0x14, 0x14, "ClearDiagnosticInformation" },
    /* 0x19 ReadDTCInformation: REMOVED from the hard-deny list 2026-12-02 -- it is now an explicit whitelist entry
     * (cn_uds_whitelist_check_ro below), scoped to exactly one 3-byte request (19 02 0C, reportDTCByStatusMask,
     * pending+confirmed only), same treatment 0x10/0x3E already get. Every OTHER 0x19 byte pattern (other
     * subfunctions, other masks) is still denied: the switch below returns CN_GATE_DENY_SUBFUNC for anything that
     * does not match exactly. See DTC_CORE_SCOPE.md. */
    { 0x23, 0x23, "ReadMemoryByAddress" },
    { 0x27, 0x27, "SecurityAccess" },
    { 0x28, 0x28, "CommunicationControl" },
    { 0x2E, 0x2E, "WriteDataByIdentifier" },
    { 0x2F, 0x2F, "InputOutputControlByIdentifier" },
    { 0x31, 0x31, "RoutineControl" },
    { 0x34, 0x37, "RequestDownload/Upload/TransferData/TransferExit" },
    { 0x3D, 0x3D, "WriteMemoryByAddress" },
    { 0x85, 0x85, "ControlDTCSetting" },
};

bool cn_uds_sid_is_forbidden(uint8_t sid)
{
    return cn_uds_forbidden_name(sid) != NULL;
}

const char *cn_uds_forbidden_name(uint8_t sid)
{
    for (size_t i = 0; i < sizeof k_forbidden / sizeof k_forbidden[0]; i++) {
        if (sid >= k_forbidden[i].lo && sid <= k_forbidden[i].hi) {
            return k_forbidden[i].name;
        }
    }
    return NULL;
}

bool cn_gate_deny_is_hard(cn_gate_result_t r)
{
    return r >= CN_GATE_DENY_ARG && r < CN_GATE_REASON_COUNT && r != CN_GATE_DENY_STOP;
}

const char *cn_gate_reason_name(cn_gate_result_t r)
{
    static const char *const names[CN_GATE_REASON_COUNT] = {
        "ok", "locked", "closed", "state", "not_qualified", "draining", "no_app", "busy",
        "rate_gap", "rate_window", "cycle_cap", "tp_rate", "tx_fail", "arg", "id", "isotp_format",
        "forbidden_sid", "sid", "subfunc", "did", "len", "session", "mismatch", "no_fc_credit", "stop"
    };
    return (unsigned)r < (unsigned)CN_GATE_REASON_COUNT ? names[r] : "?";
}

cn_gate_result_t cn_uds_whitelist_check_ro(const cn_tables_t *t, uint8_t ecu_idx, const uint8_t *p, size_t len,
                                          bool read_only)
{
    if (t == NULL || p == NULL || ecu_idx >= t->n_ecus) {
        return CN_GATE_DENY_ARG;
    }
    if (len == 0u || len > CN_GATE_MAX_REQ_LEN) {
        return CN_GATE_DENY_LEN;
    }
    /* L-2: read-only mode: nothing but 0x22, and (2026-12-02) the ONE exact 0x19 DTC-read request below -- not even
     * 0x10 0x01 / 0x3E 0x80. The 0x19 byte-pattern itself is still checked fully in case 0x19 below; this guard only
     * decides which SIDs reach the switch at all. */
    if (read_only && p[0] != 0x22u && p[0] != 0x19u) {
        return cn_uds_sid_is_forbidden(p[0]) ? CN_GATE_DENY_FORBIDDEN_SID : CN_GATE_DENY_SID;
    }
    switch (p[0]) {
    case 0x22: {                                   /* ReadDataByIdentifier */
        if (len < 3u || ((len - 1u) % 2u) != 0u) {
            return CN_GATE_DENY_LEN;
        }
        size_t n = (len - 1u) / 2u;
        if (n > CN_MAX_DIDS_PER_REQ) {
            return CN_GATE_DENY_LEN;
        }
        for (size_t i = 0; i < n; i++) {
            uint16_t did = (uint16_t)(((uint16_t)p[1u + 2u * i] << 8) | p[2u + 2u * i]);
            int k = cn_tables_find_did(t, did);
            bool exact = k >= 0 && t->dids[k].ecu == ecu_idx;
            /* 2026-12-08: the table's ONE constant DID range (the BMS cell voltages) is a second way in, for this service and this ECU only */
            if (!exact && !cn_tables_in_range(t, ecu_idx, did)) {
                return CN_GATE_DENY_DID;
            }
        }
        return CN_GATE_OK;
    }
    case 0x19:                                     /* ReadDTCInformation: ONLY reportDTCByStatusMask, mask CN_UDS_DTC_STATUS_MASK (0xAE since 2026-12-10j, was 0x0C).
                                                     * DTC_CORE_SCOPE.md section 3/10: "any configured ECU" (ecu_idx already bound
                                                     * above), narrow mask so the reply fits CN_ISOTP_MAX_PAYLOAD with no resize.
                                                     * Every other subfunction or mask (including the bench tool's 0xFF) is refused. */
        if (len != 3u || p[1] != 0x02u || p[2] != CN_UDS_DTC_STATUS_MASK) {
            return CN_GATE_DENY_SUBFUNC;
        }
        return CN_GATE_OK;
    case 0x10:                                     /* DiagnosticSessionControl */
        if (len != 2u) {
            return CN_GATE_DENY_LEN;
        }
        if (p[1] == 0x01u) {
            return CN_GATE_OK;
        }
        if (p[1] == 0x03u && cn_tables_ecu_allows_ext_session(t, ecu_idx)) {
            return CN_GATE_OK;
        }
        return CN_GATE_DENY_SUBFUNC;
    case 0x3E:                                     /* TesterPresent, suppress-positive-response only */
        if (len != 2u) {
            return CN_GATE_DENY_LEN;
        }
        return p[1] == 0x80u ? CN_GATE_OK : CN_GATE_DENY_SUBFUNC;
    default:
        return cn_uds_sid_is_forbidden(p[0]) ? CN_GATE_DENY_FORBIDDEN_SID : CN_GATE_DENY_SID;
    }
}

cn_gate_result_t cn_uds_whitelist_check(const cn_tables_t *t, uint8_t ecu_idx, const uint8_t *p, size_t len)
{
    return cn_uds_whitelist_check_ro(t, ecu_idx, p, len, false);
}

void cn_gate_set_read_only(cn_gate_t *g, bool read_only)
{
    if (read_only) {
        g->read_only = true;                       /* one-way: only cn_gate_init() (boot) clears it */
    }
}

void cn_gate_init(cn_gate_t *g, const cn_hal_t *hal, const cn_tables_t *tbl, const cn_car_awake_t *aw)
{
    memset(g, 0, sizeof *g);
    g->hal = hal;
    g->tbl = tbl;
    g->aw = aw;
    atomic_init(&g->open_flag, false);
    /* everything zero: closed, unlocked, state 0 (BOOT), no app. Default is closed (INV-14). */
}

bool cn_gate_is_open(const cn_gate_t *g)
{
    return atomic_load_explicit(&((cn_gate_t *)(uintptr_t)g)->open_flag, memory_order_acquire);
}

void cn_gate_set_hard_cb(cn_gate_t *g, void (*cb)(void *, cn_gate_result_t), void *ctx)
{
    g->hard_cb = cb;
    g->hard_ctx = ctx;
}

void cn_gate_set_state(cn_gate_t *g, uint8_t adapter_state) { g->adapter_state = adapter_state; }
void cn_gate_set_app(cn_gate_t *g, bool connected) { g->app_connected = connected; }

bool cn_gate_open(cn_gate_t *g)
{
    cn_hal_assert_owner(g->hal);
    if (g->locked) {
        return false;
    }
    g->open = true;
    atomic_store_explicit(&g->open_flag, true, memory_order_release);
    return true;
}

void cn_gate_close(cn_gate_t *g)
{
    cn_hal_assert_owner(g->hal);
    /* 1. the atomic flag first: from this instant every TX path sees "closed" */
    atomic_store_explicit(&g->open_flag, false, memory_order_release);
    g->open = false;
    g->draining = false;
    g->auth_active = false;
    g->auth_pos = 0;
    g->outstanding = false;
    g->fc_credit = 0;
    g->fc_budget = 0;
    g->pend78 = false;
    g->session_mask = 0;                /* L3: a close ends every ECU session assumption */
    g->session_nondefault = false;
    /* 2. barrier: a submit that is inside its critical section (re-check + can_tx) finishes before
     * the caller goes on to switch the controller to listen-only */
    cn_hal_critical_enter(g->hal);
    cn_hal_critical_exit(g->hal);
}

void cn_gate_lock(cn_gate_t *g)
{
    cn_gate_close(g);
    g->locked = true;
}

void cn_gate_unlock(cn_gate_t *g)
{
    cn_hal_assert_owner(g->hal);
    g->locked = false;
}

void cn_gate_set_draining(cn_gate_t *g, bool on)
{
    cn_hal_assert_owner(g->hal);
    g->draining = on;
}

void cn_gate_new_cycle(cn_gate_t *g)
{
    cn_hal_assert_owner(g->hal);
    g->cycle_count = 0;
    g->session_nondefault = false;
    g->session_mask = 0;
}

bool cn_gate_outstanding(const cn_gate_t *g) { return g->outstanding; }

static cn_gate_result_t deny(cn_gate_t *g, cn_gate_result_t r)
{
    g->stats.by_reason[r]++;
    if (cn_gate_deny_is_hard(r)) {
        g->stats.denied_hard++;
        cn_hal_event(g->hal, CN_EV_GATE_REJECT, (uint32_t)r);
        if (g->hard_cb != NULL) {
            g->hard_cb(g->hard_ctx, r);
        }
    } else {
        g->stats.denied_soft++;
    }
    return r;
}

/* spec 4.4 checks 1 and 2, evaluated for every request and every frame */
static cn_gate_result_t precondition(const cn_gate_t *g)
{
    if (g->locked) {
        return CN_GATE_DENY_LOCKED;
    }
    if (!cn_gate_is_open(g)) {          /* the atomic flag, not the owner-task copy */
        return CN_GATE_DENY_CLOSED;
    }
    if (g->adapter_state != 3u && g->adapter_state != 4u) {
        return CN_GATE_DENY_STATE;
    }
    if (g->aw == NULL || !cn_car_awake_qualified(g->aw)) {
        return CN_GATE_DENY_NOT_QUALIFIED;
    }
    return CN_GATE_OK;
}

cn_gate_result_t cn_gate_request(cn_gate_t *g, uint8_t ecu_idx, const uint8_t *payload, size_t len, uint32_t now)
{
    if (g == NULL) {
        return CN_GATE_DENY_ARG;
    }
    cn_hal_assert_owner(g->hal);
    cn_gate_result_t r = precondition(g);
    if (r != CN_GATE_OK) {
        return deny(g, r);
    }
    if (g->stop_check != NULL && g->stop_check(g->stop_ctx, now)) {   /* M5: per-request stop check */
        return deny(g, CN_GATE_DENY_STOP);
    }
    if (g->draining) {
        return deny(g, CN_GATE_DENY_DRAINING);
    }
    if (!g->app_connected) {
        return deny(g, CN_GATE_DENY_NO_APP);
    }
    if (g->tbl == NULL || payload == NULL || ecu_idx >= g->tbl->n_ecus) {
        return deny(g, CN_GATE_DENY_ARG);
    }
    if (cn_id_is_functional(g->tbl->ecus[ecu_idx].req_id, g->tbl->ecus[ecu_idx].ext)) {
        return deny(g, CN_GATE_DENY_ID);
    }
    r = cn_uds_whitelist_check_ro(g->tbl, ecu_idx, payload, len, g->read_only);
    if (r != CN_GATE_OK) {
        return deny(g, r);
    }
    bool is_tp = payload[0] == 0x3Eu;
    if (is_tp) {
        if ((g->session_mask & (1u << ecu_idx)) == 0u) {     /* L3: per-ECU */
            return deny(g, CN_GATE_DENY_SESSION);
        }
        if (g->have_tp && (uint32_t)(now - g->last_tp_ms) < CN_TP_MIN_GAP_MS) {
            g->last_rate_deny_ms = now;
            g->rate_deny_seen = true;
            return deny(g, CN_GATE_DENY_TP_RATE);
        }
    }
    /* rate limits: <= 1 outstanding, >= 50 ms apart, <= 10 per second, <= 2000 per wake cycle */
    cn_gate_result_t rr = CN_GATE_OK;
    if (g->outstanding || g->auth_active) {
        rr = CN_GATE_DENY_BUSY;
    } else if (g->have_last && (uint32_t)(now - g->last_req_ms) < CN_MIN_REQ_GAP_MS) {
        rr = CN_GATE_DENY_RATE_GAP;
    } else if (g->ring_n >= CN_MAX_REQ_PER_S && (uint32_t)(now - g->ring[g->ring_idx]) < 1000u) {
        rr = CN_GATE_DENY_RATE_WINDOW;
    } else if (g->cycle_count >= CN_MAX_REQ_PER_CYCLE) {
        rr = CN_GATE_DENY_CYCLE_CAP;
    }
    if (rr != CN_GATE_OK) {
        g->last_rate_deny_ms = now;
        g->rate_deny_seen = true;
        return deny(g, rr);
    }

    memcpy(g->auth, payload, len);
    g->auth_len = (uint8_t)len;
    g->auth_pos = 0;
    g->auth_sn = 0;
    g->auth_ecu = ecu_idx;
    g->auth_active = true;
    g->outstanding = true;
    g->out_ecu = ecu_idx;
    g->fc_credit = 0;
    g->fc_budget = CN_FC_BUDGET_PER_REQ;
    g->pend78 = false;
    g->have_last = true;
    g->last_req_ms = now;
    g->ring[g->ring_idx] = now;
    g->ring_idx = (uint8_t)((g->ring_idx + 1u) % CN_MAX_REQ_PER_S);
    if (g->ring_n < CN_MAX_REQ_PER_S) {
        g->ring_n++;
    }
    g->cycle_count++;
    if (payload[0] == 0x10u) {
        if (payload[1] == 0x03u) {
            g->session_mask |= (1u << ecu_idx);
        } else {
            g->session_mask &= ~(1u << ecu_idx);
        }
        g->session_nondefault = g->session_mask != 0u;
    }
    if (is_tp) {
        g->have_tp = true;
        g->last_tp_ms = now;
    }
    g->stats.requests_authorised++;
    return CN_GATE_OK;
}

void cn_gate_request_done(cn_gate_t *g)
{
    cn_hal_assert_owner(g->hal);
    g->outstanding = false;
    g->auth_active = false;
    g->auth_pos = 0;
    g->fc_credit = 0;
    g->fc_budget = 0;
    g->pend78 = false;
}

void cn_gate_set_stop_check(cn_gate_t *g, bool (*cb)(void *, uint32_t), void *ctx)
{
    g->stop_check = cb;
    g->stop_ctx = ctx;
}

/* M1: the flow-control credit is bounded per authorised request. One credit for the request, one
 * more after a 0x78 responsePending (ECU may answer pending first and then with a multi-frame
 * response). It is NEVER re-armed by further ECU first frames. */
void cn_gate_on_rx(cn_gate_t *g, const cn_can_frame_t *f)
{
    cn_hal_assert_owner(g->hal);
    if (!g->outstanding || g->tbl == NULL || f->len < 1u) {
        return;
    }
    const cn_ecu_t *e = &g->tbl->ecus[g->out_ecu];
    if (f->id != e->resp_id || f->ext != e->ext) {
        return;
    }
    uint8_t pci = (uint8_t)(f->data[0] >> 4);
    if (pci == 1u) {
        if (g->fc_budget > 0u) {
            g->fc_budget--;
            g->fc_credit = 1u;
        }
    } else if (pci == 0u && f->len >= 4u && f->data[0] == 0x03u && f->data[1] == 0x7Fu &&
               f->data[2] == g->auth[0] && f->data[3] == 0x78u && !g->pend78) {
        g->pend78 = true;
        g->fc_budget = (uint8_t)(g->fc_budget + CN_FC_BUDGET_PENDING78);
    }
}

static bool ctl_eq(const uint8_t *a, const uint8_t *b, size_t n)
{
    return memcmp(a, b, n) == 0;
}

/* L4: every unused byte of an accepted frame must be the ISO-TP pad value */
static bool pad_ok(const uint8_t *from, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        if (from[i] != (uint8_t)CN_ISOTP_PAD) {
            return false;
        }
    }
    return true;
}

cn_gate_result_t cn_can_tx_gate_submit(cn_gate_t *g, const cn_can_frame_t *f)
{
    if (g == NULL || f == NULL || g->hal == NULL || g->hal->can_tx == NULL || g->hal->clock_ms == NULL ||
        g->tbl == NULL) {
        return CN_GATE_DENY_ARG;
    }
    cn_hal_assert_owner(g->hal);
    cn_gate_result_t r = precondition(g);
    if (r != CN_GATE_OK) {
        return deny(g, r);
    }
    int idx = cn_tables_find_ecu_by_req(g->tbl, f->id, f->ext);
    if (cn_id_is_functional(f->id, f->ext) || idx < 0) {
        return deny(g, CN_GATE_DENY_ID);
    }
    if (f->len != 8u) {
        return deny(g, CN_GATE_DENY_ISOTP_FORMAT);
    }
    uint8_t pci = (uint8_t)(f->data[0] >> 4);
    uint8_t n_commit = 0;       /* bytes consumed from the authorised payload by this frame */
    bool consume_credit = false;
    bool finishes = false;
    bool starts_multi = false;
    uint32_t fc_now = 0;

    switch (pci) {
    case 0: {                                     /* single frame */
        uint8_t n = (uint8_t)(f->data[0] & 0x0Fu);
        if (!g->auth_active || g->auth_pos != 0u || idx != (int)g->auth_ecu || g->auth_len > 7u ||
            n != g->auth_len || !ctl_eq(&f->data[1], g->auth, n)) {
            return deny(g, CN_GATE_DENY_MISMATCH);
        }
        if (!pad_ok(&f->data[1u + n], 7u - n)) {
            return deny(g, CN_GATE_DENY_ISOTP_FORMAT);
        }
        finishes = true;
        break;
    }
    case 1: {                                     /* first frame */
        uint16_t total = (uint16_t)(((uint16_t)(f->data[0] & 0x0Fu) << 8) | f->data[1]);
        if (!g->auth_active || g->auth_pos != 0u || idx != (int)g->auth_ecu || g->auth_len < 8u ||
            total != g->auth_len || !ctl_eq(&f->data[2], g->auth, 6)) {
            return deny(g, CN_GATE_DENY_MISMATCH);
        }
        n_commit = 6;
        starts_multi = true;
        break;
    }
    case 2: {                                     /* consecutive frame */
        if (!g->auth_active || g->auth_pos == 0u || idx != (int)g->auth_ecu ||
            (uint8_t)(f->data[0] & 0x0Fu) != g->auth_sn) {
            return deny(g, CN_GATE_DENY_MISMATCH);
        }
        uint8_t remain = (uint8_t)(g->auth_len - g->auth_pos);
        uint8_t n = remain > 7u ? 7u : remain;
        if (!ctl_eq(&f->data[1], &g->auth[g->auth_pos], n)) {
            return deny(g, CN_GATE_DENY_MISMATCH);
        }
        if (!pad_ok(&f->data[1u + n], 7u - n)) {
            return deny(g, CN_GATE_DENY_ISOTP_FORMAT);
        }
        n_commit = n;
        finishes = (uint8_t)(g->auth_pos + n) >= g->auth_len;
        break;
    }
    case 3: {                                     /* flow control: only CTS or overflow, BS 0, STmin 0 */
        if (!g->outstanding || idx != (int)g->out_ecu) {
            return deny(g, CN_GATE_DENY_NO_FC_CREDIT);
        }
        if (g->fc_credit == 0u) {
            return deny(g, CN_GATE_DENY_NO_FC_CREDIT);
        }
        if ((f->data[0] != 0x30u && f->data[0] != 0x32u) || f->data[1] != 0u || f->data[2] != 0u ||
            !pad_ok(&f->data[3], 5u)) {
            return deny(g, CN_GATE_DENY_ISOTP_FORMAT);
        }
        fc_now = g->hal->clock_ms(g->hal->ctx);
        if (g->fc_ring_n >= CN_MAX_FC_PER_S && (uint32_t)(fc_now - g->fc_ring[g->fc_ring_idx]) < 1000u) {
            return deny(g, CN_GATE_DENY_RATE_WINDOW);     /* FC frames count in the TX budget (M1) */
        }
        consume_credit = true;
        break;
    }
    default:
        return deny(g, CN_GATE_DENY_ISOTP_FORMAT);
    }

    /* spec 4.4 check 6: single shot. This is the one and only transmit call.
     * H1: the open flag is re-checked INSIDE the critical section right before the call. A close in
     * another context either happened before (we deny here) or waits for us at its barrier. */
    cn_hal_critical_enter(g->hal);
    if (!cn_gate_is_open(g) || g->locked) {
        cn_hal_critical_exit(g->hal);
        return deny(g, g->locked ? CN_GATE_DENY_LOCKED : CN_GATE_DENY_CLOSED);
    }
    int txr = g->hal->can_tx(g->hal->ctx, f, true);
    cn_hal_critical_exit(g->hal);
    if (txr != 0) {
        return deny(g, CN_GATE_TX_FAIL);
    }

    g->stats.frames_sent++;
    if (consume_credit) {
        g->fc_credit--;
        g->fc_ring[g->fc_ring_idx] = fc_now;
        g->fc_ring_idx = (uint8_t)((g->fc_ring_idx + 1u) % CN_MAX_FC_PER_S);
        if (g->fc_ring_n < CN_MAX_FC_PER_S) {
            g->fc_ring_n++;
        }
    }
    if (starts_multi) {
        g->auth_pos = n_commit;
        g->auth_sn = 1;
    } else if (pci == 2u) {
        g->auth_pos = (uint8_t)(g->auth_pos + n_commit);
        g->auth_sn = (uint8_t)((g->auth_sn + 1u) & 0x0Fu);
    }
    if (finishes) {
        g->auth_active = false;
        g->auth_pos = 0;
    }
    return CN_GATE_OK;
}

int cn_gate_isotp_out(void *gate, const cn_can_frame_t *f)
{
    return cn_can_tx_gate_submit((cn_gate_t *)gate, f) == CN_GATE_OK ? 0 : -1;
}
