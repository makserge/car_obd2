/* SPDX-License-Identifier: Apache-2.0
 * Mock TWAI HAL + 12 V ADC + mock ECU + scenario player (spec 5.3). MOCK ids/DIDs only. */
#include "cn_mock_can.h"

#include <string.h>

static const cn_ecu_t k_mock_ecus[1] = { { CN_MOCK_ECU0_REQ, CN_MOCK_ECU0_RESP, false } };
static const cn_did_t k_mock_dids[5] = {
    { CN_MOCK_DID0, 0, false, 1000u },
    { CN_MOCK_DID1, 0, false, 1000u },
    { CN_MOCK_DID2, 0, false, 5000u },
    { CN_MOCK_DID3, 0, false, 5000u },
    { CN_MOCK_DID4, 0, false, 10000u },
};
const cn_tables_t cn_mock_tables = { k_mock_ecus, 1, k_mock_dids, 5, { 0u, 0u, 0u } };

static uint32_t mnow(const cn_mock_t *m)
{
    return m->clock(m->clock_ctx);
}

/* ---- scenario player ---- */

static void update_scn(cn_mock_t *m, uint32_t now)
{
    const cn_scenario_t *s = m->scn;
    if (s == NULL || s->n_rows == 0u) {
        return;
    }
    uint64_t t = (uint64_t)(uint32_t)(now - m->scn_start_ms) * (uint64_t)m->scn_speed;
    uint16_t idx = 0;
    for (uint16_t i = 0; i < s->n_rows; i++) {
        if ((uint64_t)s->rows[i].t_ms <= t) {
            idx = i;
        } else {
            break;
        }
    }
    const cn_scn_row_t *r = &s->rows[idx];
    int64_t fps = r->bus_fps;
    int64_t v12 = r->v12_mv;
    if (r->ramp && (uint16_t)(idx + 1u) < s->n_rows) {
        const cn_scn_row_t *nx = &s->rows[idx + 1u];
        int64_t span = (int64_t)nx->t_ms - (int64_t)r->t_ms;
        int64_t dt = (int64_t)t - (int64_t)r->t_ms;
        fps += ((int64_t)nx->bus_fps - fps) * dt / span;
        v12 += ((int64_t)nx->v12_mv - v12) * dt / span;
    }
    m->fps = (uint16_t)fps;
    m->v12_mv = (uint16_t)v12;
    m->bus_err = r->bus_err;
    m->uds = r->uds;
    m->ble_up = r->ble_up;
}

int cn_mock_expect_state(const cn_mock_t *m)
{
    const cn_scenario_t *s = m->scn;
    if (s == NULL || s->n_rows == 0u) {
        return -1;
    }
    uint64_t t = (uint64_t)(uint32_t)(mnow(m) - m->scn_start_ms) * (uint64_t)m->scn_speed;
    uint16_t idx = 0;
    for (uint16_t i = 0; i < s->n_rows; i++) {
        if ((uint64_t)s->rows[i].t_ms <= t) {
            idx = i;
        } else {
            break;
        }
    }
    return s->rows[idx].expect_state;
}

/* ---- ECU frame queue ---- */

static int ecu_out(void *ctx, const cn_can_frame_t *f)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    if (m->q_n >= CN_MOCK_QSIZE) {
        m->q_dropped++;
        return -1;
    }
    m->q[m->q_tail] = *f;
    m->q_tail = (uint8_t)((m->q_tail + 1u) % CN_MOCK_QSIZE);
    m->q_n++;
    return 0;
}

static void ecu_answer(cn_mock_t *m, uint32_t now)
{
    uint8_t req[CN_ISOTP_MAX_PAYLOAD];
    size_t n = cn_isotp_take(&m->ecu, req, sizeof req);
    if (n == 0u) {
        return;
    }
    m->ecu_requests_seen++;
    if (m->uds == (uint8_t)CN_UDS_MODE_TIMEOUT) {
        return;
    }
    uint8_t resp[CN_ISOTP_MAX_PAYLOAD];
    size_t rn = 0;
    uint8_t sid = req[0];
    if (sid == 0x3Eu && n >= 2u && req[1] == 0x80u) {
        return;                                      /* suppressPosRspMsgBit: silence */
    }
    if (m->uds == (uint8_t)CN_UDS_MODE_NRC22 || m->uds == (uint8_t)CN_UDS_MODE_NRC31) {
        resp[0] = 0x7F;
        resp[1] = sid;
        resp[2] = m->uds == (uint8_t)CN_UDS_MODE_NRC22 ? 0x22u : 0x31u;
        rn = 3;
    } else if (sid == 0x22u && n >= 3u) {
        resp[rn++] = 0x62;
        for (size_t i = 1; i + 1u < n; i += 2u) {
            if (rn + 2u + m->ecu_did_len > sizeof resp) {
                break;
            }
            resp[rn++] = req[i];
            resp[rn++] = req[i + 1u];
            for (uint8_t k = 0; k < m->ecu_did_len; k++) {
                resp[rn++] = (uint8_t)(req[i + 1u] + k);
            }
        }
    } else if (sid == 0x10u && n >= 2u) {
        resp[0] = 0x50; resp[1] = req[1]; resp[2] = 0x00; resp[3] = 0x32; resp[4] = 0x01; resp[5] = 0xF4;
        rn = 6;
    } else {
        resp[0] = 0x7F; resp[1] = sid; resp[2] = 0x11;
        rn = 3;
    }
    (void)cn_isotp_send(&m->ecu, resp, rn, now);
}

/* ---- HAL ---- */

static int h_can_tx(void *ctx, const cn_can_frame_t *f, bool single_shot)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    m->tx_count++;
    if (!single_shot) {
        m->tx_not_single_shot++;
    }
    if (m->tx_hook != NULL) {
        m->tx_hook(m->tx_hook_ctx, f);
    }
    if (m->fail_tx) {
        return -1;
    }
    uint32_t now = mnow(m);
    (void)cn_isotp_on_frame(&m->ecu, f, now);
    if (cn_isotp_rx_ready(&m->ecu)) {
        ecu_answer(m, now);
    }
    return 0;
}

static void make_frame(cn_can_frame_t *f, uint32_t id, uint32_t seq, uint8_t fill)
{
    f->id = id;
    f->ext = false;
    f->len = 8;
    for (uint8_t i = 0; i < 8u; i++) {
        f->data[i] = fill;
    }
    f->data[0] = (uint8_t)seq;
    f->data[1] = (uint8_t)(seq >> 8);
}

static int h_can_rx(void *ctx, cn_can_frame_t *f)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    uint32_t now = mnow(m);
    update_scn(m, now);
    (void)cn_isotp_poll(&m->ecu, now);
    if (m->q_n > 0u) {
        *f = m->q[m->q_head];
        m->q_head = (uint8_t)((m->q_head + 1u) % CN_MOCK_QSIZE);
        m->q_n--;
        return 1;
    }
    if (!m->gen_started) {
        m->gen_started = true;
        m->last_gen_ms = now;
    }
    uint32_t el = (uint32_t)(now - m->last_gen_ms);
    m->last_gen_ms = now;
    if (el > 10000u) {
        el = 10000u;
    }
    if (m->fps == 0u) {
        m->acc = 0;
    } else {
        m->acc += (uint32_t)m->fps * el;
        if (m->acc > 2000u * 1000u) {
            m->acc = 2000u * 1000u;
        }
    }
    if (m->resp_noise_fps == 0u) {
        m->acc_noise = 0;
    } else {
        m->acc_noise += (uint32_t)m->resp_noise_fps * el;
        if (m->acc_noise > 2000u * 1000u) {
            m->acc_noise = 2000u * 1000u;
        }
    }
    if (m->acc >= 1000u) {
        m->acc -= 1000u;
        make_frame(f, CN_MOCK_FOREIGN_BASE + (m->foreign_seq & 0xFu), m->foreign_seq, 0x11);
        m->foreign_seq++;
        return 1;
    }
    if (m->acc_noise >= 1000u) {
        m->acc_noise -= 1000u;
        make_frame(f, m->tbl->ecus[0].resp_id, m->foreign_seq, 0xFF);
        f->data[0] = 0xFF;                                              /* reserved PCI: not valid ISO-TP */
        m->foreign_seq++;
        return 1;
    }
    return 0;
}

static void h_can_status(void *ctx, cn_can_status_t *st)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    update_scn(m, mnow(m));
    memset(st, 0, sizeof *st);
    st->rx_error = m->bus_err != 0u || m->inj_rx_error;
    st->error_passive = m->inj_error_passive;
    st->bus_off = m->inj_bus_off;
    st->tec = m->inj_tec;
    m->inj_rx_error = false;
    m->inj_error_passive = false;
    m->inj_bus_off = false;
    m->inj_tec = 0;
}

static int h_set_mode(void *ctx, cn_can_mode_t mode)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    m->mode_sets++;
    if (m->mode_hook != NULL) {
        m->mode_hook(m->mode_hook_ctx, mode);
    }
    if (m->fail_set_mode) {
        return -1;
    }
    m->mode = mode;
    return 0;
}

static uint16_t h_adc(void *ctx)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    update_scn(m, mnow(m));
    if (m->adc_force_on) {
        return m->adc_force;
    }
    if (m->adc_stuck || m->adc_jitter_mv == 0u) {
        return m->v12_mv;
    }
    m->adc_toggle = !m->adc_toggle;
    return (uint16_t)(m->v12_mv + (m->adc_toggle ? m->adc_jitter_mv : 0u));
}

static void h_reset(void *ctx)
{
    ((cn_mock_t *)ctx)->reset_calls++;           /* host: records, returns (target never returns) */
}

static int h_get_mode(void *ctx)
{
    return (int)((cn_mock_t *)ctx)->mode;
}

static int h_hard_reset(void *ctx)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    m->hard_reset_calls++;
    if (m->fail_hard_reset) {
        return -1;
    }
    m->mode = CN_CAN_STOPPED;                    /* driver uninstalled, transceiver standby */
    return 0;
}

static void h_assert_owner(void *ctx)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    m->owner_calls++;
    if (m->owner_hook != NULL) {
        m->owner_hook(m->owner_hook_ctx);
    }
}

static void h_crit_enter(void *ctx)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    m->crit_enters++;
    if (m->crit_hook != NULL) {
        m->crit_hook(m->crit_hook_ctx);
    }
    m->crit_depth++;
}

static void h_crit_exit(void *ctx)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    if (m->crit_depth > 0u) {
        m->crit_depth--;
    }
}

static void h_sleep(void *ctx, bool timer_wake)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    m->sleep_calls++;
    m->last_sleep_timer_wake = timer_wake;
}

static void h_summary(void *ctx, const cn_wake_summary_t *s)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    m->summary_calls++;
    m->last_summary = *s;
}

static void h_event(void *ctx, cn_event_t ev, uint32_t arg)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    if ((unsigned)ev < (unsigned)CN_EV_COUNT) {
        m->ev_count[ev]++;
        m->ev_last_arg[ev] = arg;
    }
}

static uint32_t h_clock(void *ctx)
{
    cn_mock_t *m = (cn_mock_t *)ctx;
    return mnow(m);
}

void cn_mock_hal(cn_mock_t *m, cn_hal_t *hal)
{
    hal->ctx = m;
    hal->clock_ms = h_clock;
    hal->can_tx = h_can_tx;
    hal->can_rx = h_can_rx;
    hal->can_status = h_can_status;
    hal->can_set_mode = h_set_mode;
    hal->adc_v12_mv = h_adc;
    hal->enter_deep_sleep = h_sleep;
    hal->event = h_event;
    hal->assert_owner = h_assert_owner;
    hal->critical_enter = h_crit_enter;
    hal->critical_exit = h_crit_exit;
    hal->reset_request = h_reset;
    hal->can_get_mode = h_get_mode;
    hal->can_hard_reset = h_hard_reset;
    hal->wake_summary = h_summary;
}

void cn_mock_init(cn_mock_t *m, uint32_t (*clock)(void *), void *clock_ctx, const cn_tables_t *tbl)
{
    memset(m, 0, sizeof *m);
    m->clock = clock;
    m->clock_ctx = clock_ctx;
    m->tbl = tbl;
    m->ble_up = true;
    m->v12_mv = 12500;
    m->ecu_did_len = 2;
    m->adc_jitter_mv = 1;
    m->mode = CN_CAN_STOPPED;
    m->gen_started = true;                       /* the bus runs from the moment the mock exists */
    m->last_gen_ms = clock(clock_ctx);
    cn_isotp_init(&m->ecu, tbl->ecus[0].resp_id, tbl->ecus[0].req_id, tbl->ecus[0].ext, ecu_out, m);
}

void cn_mock_play(cn_mock_t *m, const cn_scenario_t *scn, uint8_t speed)
{
    m->scn = scn;
    m->scn_start_ms = mnow(m);
    m->scn_speed = speed == 0u ? 1u : speed;
    update_scn(m, m->scn_start_ms);
}

void cn_mock_set_bus(cn_mock_t *m, uint16_t fps, uint16_t v12_mv)
{
    m->scn = NULL;
    m->fps = fps;
    m->v12_mv = v12_mv;
}

void cn_mock_set_ecu_did_len(cn_mock_t *m, uint8_t n)
{
    m->ecu_did_len = n;
}
