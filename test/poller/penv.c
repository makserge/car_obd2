/* SPDX-License-Identifier: Apache-2.0 */
#include "penv.h"

#include <string.h>

static uint32_t clk(void *ctx)
{
    return ((penv_t *)ctx)->now;
}

static bool is_poll(cn_state_t s)
{
    return s == CN_ST_ACTIVE_POLLING || s == CN_ST_CHARGING_POLLING;
}

/* ---------------- truth serialiser (matches the mock table rules) ---------------- */

void penv_default_truth(truth_t *t)
{
    memset(t, 0, sizeof *t);
    t->drive = 2;
    t->charge = 0;
    t->hv_v = 3800;
    t->hv_i = 200;
    t->soc = 640;
    t->speed = 5000;
    t->odo = 123456;
    t->hvt_min = 150;
    t->hvt_max = 250;
    t->cell_min = 3700;
    t->cell_max = 3750;
    t->v12 = 14000;
    t->range = 250;
    t->outt_raw = 120;
    for (unsigned i = 0; i < 96u; i++) {
        t->cells[i] = (uint16_t)(3700u + i % 10u);
    }
}

static void le16(uint8_t *p, uint16_t v)
{
    p[0] = (uint8_t)(v & 0xFFu);
    p[1] = (uint8_t)(v >> 8);
}

static size_t truth_data(const truth_t *t, uint16_t did, uint8_t *o, size_t cap)
{
    if (cap < 24u) {
        return 0;
    }
    memset(o, 0, 24);
    if (did >= CN_PM_CELL_DID_BASE && did < CN_PM_CELL_DID_BASE + CN_PM_N_CELLPAGES) {
        unsigned k = (unsigned)(did - CN_PM_CELL_DID_BASE);
        for (unsigned i = 0; i < 12u; i++) {
            le16(&o[2u * i], t->cells[k * 12u + i]);
        }
        return 24;
    }
    switch (did - CN_PM_DID_BASE) {
    case CN_PM_DRIVE: o[0] = t->drive; return 2;
    case CN_PM_CHARGE: o[0] = t->charge; return 2;
    case CN_PM_HV: le16(o, t->hv_v); le16(&o[2], (uint16_t)t->hv_i); return 4;
    case CN_PM_SOC: le16(o, t->soc); return 2;
    case CN_PM_SPEED: le16(o, t->speed); return 2;
    case CN_PM_ODO:
        o[0] = (uint8_t)(t->odo >> 24); o[1] = (uint8_t)(t->odo >> 16);
        o[2] = (uint8_t)(t->odo >> 8); o[3] = (uint8_t)t->odo;
        return 4;
    case CN_PM_HVT: le16(o, (uint16_t)t->hvt_min); le16(&o[2], (uint16_t)t->hvt_max); return 4;
    case CN_PM_CELLV: le16(o, t->cell_min); le16(&o[2], t->cell_max); return 4;
    case CN_PM_V12: le16(o, t->v12); return 2;
    case CN_PM_OUTT: le16(o, t->outt_raw); return 2;
    case CN_PM_RANGE: le16(o, t->range); return 2;
    default: return 0;
    }
}

/* ---------------- scripted ECU ---------------- */

static void se_push(penv_t *e, uint32_t due, const uint8_t *data8)
{
    sece_t *s = &e->se;
    if (s->n_ev >= SE_MAX_EVENTS) {
        return;
    }
    se_event_t *ev = &s->ev[s->n_ev++];
    ev->due = due;
    ev->f.id = e->tab->ecus[0].resp_id;
    ev->f.ext = false;
    ev->f.len = 8;
    memcpy(ev->f.data, data8, 8);
}

static void se_sf(penv_t *e, uint32_t due, const uint8_t *p, size_t n)
{
    uint8_t d[8];
    memset(d, 0xAA, sizeof d);
    d[0] = (uint8_t)n;
    memcpy(&d[1], p, n);
    if (e->se.junk_pci) {
        d[0] = 0xF0;
    }
    se_push(e, due, d);
}

static void se_prepare(penv_t *e)
{
    sece_t *s = &e->se;
    uint32_t now = e->now;
    s->requests++;
    memcpy(s->last_req, s->rq, s->rq_len);
    s->last_req_len = s->rq_len;
    if (s->silent) {
        return;
    }
    uint8_t resp[CN_ISOTP_MAX_PAYLOAD];
    size_t rn = 0;
    if (s->rq_len >= 3u && s->rq[0] == 0x22u && (s->rq_len % 2u) == 1u) {
        if (s->nrc != 0u) {
            resp[0] = 0x7F; resp[1] = 0x22; resp[2] = s->nrc; rn = 3;
        } else {
            resp[rn++] = 0x62;
            bool bad = false;
            for (size_t i = 1; i + 1u < s->rq_len; i += 2u) {
                uint8_t data[32];
                uint16_t did = (uint16_t)(((uint16_t)s->rq[i] << 8) | s->rq[i + 1u]);
                size_t n = truth_data(&e->truth, did, data, sizeof data);
                if (n == 0u || rn + 2u + n > sizeof resp) {
                    bad = true;
                    break;
                }
                resp[rn++] = s->rq[i];
                resp[rn++] = s->rq[i + 1u];
                memcpy(&resp[rn], data, n);
                rn += n;
            }
            if (bad) {
                resp[0] = 0x7F; resp[1] = 0x22; resp[2] = 0x31; rn = 3;
            } else if (s->len_delta > 0) {
                for (int k = 0; k < s->len_delta && rn < sizeof resp; k++) {
                    resp[rn++] = 0x00;
                }
            } else if (s->len_delta < 0) {
                size_t cut = (size_t)(-s->len_delta);
                rn = rn > cut + 1u ? rn - cut : 1u;
            }
            if (s->wrong_echo && rn >= 3u) {
                resp[1] ^= 0xFFu;
            }
        }
    } else if (s->rq_len == 3u && s->rq[0] == 0x19u && s->rq[1] == 0x02u && s->rq[2] == 0xAEu) {
        if (s->nrc != 0u) {
            resp[0] = 0x7F; resp[1] = 0x19; resp[2] = s->nrc; rn = 3;
        } else {
            resp[rn++] = 0x59; resp[rn++] = 0x02; resp[rn++] = 0x0C;
            memcpy(&resp[rn], s->dtc_records, s->dtc_n);
            rn += s->dtc_n;
            if (s->len_delta > 0) {
                for (int k = 0; k < s->len_delta && rn < sizeof resp; k++) {
                    resp[rn++] = 0x00;
                }
            } else if (s->len_delta < 0) {
                size_t cut = (size_t)(-s->len_delta);
                rn = rn > cut + 3u ? rn - cut : 3u;
            }
        }
    } else {
        resp[0] = 0x7F; resp[1] = s->rq_len > 0u ? s->rq[0] : 0u; resp[2] = 0x11; rn = 3;
    }
    uint32_t t = now + s->first_delay_ms;
    for (uint8_t i = 0; i < s->pending78; i++) {
        const uint8_t pend[3] = { 0x7F, 0x22, 0x78 };
        se_sf(e, t + (uint32_t)i * s->pend_gap_ms, pend, 3);
    }
    t += (uint32_t)s->pending78 * s->pend_gap_ms + s->delay_ms;
    if (rn <= 7u) {
        se_sf(e, t, resp, rn);
        return;
    }
    memcpy(s->rsp, resp, rn);
    s->rsp_len = (uint16_t)rn;
    s->rsp_pos = 6;
    s->rsp_sn = 1;
    uint8_t d[8];
    d[0] = (uint8_t)(0x10u | (rn >> 8));
    d[1] = (uint8_t)(rn & 0xFFu);
    memcpy(&d[2], resp, 6);
    if (s->junk_pci) {
        d[0] = 0xF0;
    }
    se_push(e, t, d);
    s->wait_fc = true;
}

static void se_on_tx(penv_t *e, const cn_can_frame_t *f)
{
    sece_t *s = &e->se;
    if (f->id != e->tab->ecus[0].req_id) {
        return;
    }
    uint8_t pci = (uint8_t)(f->data[0] >> 4);
    if (pci == 0u) {
        uint8_t n = (uint8_t)(f->data[0] & 0x0Fu);
        memcpy(s->rq, &f->data[1], n);
        s->rq_len = n;
        se_prepare(e);
    } else if (pci == 1u) {
        s->ff_requests++;
        s->rq_len = (uint16_t)(((uint16_t)(f->data[0] & 0x0Fu) << 8) | f->data[1]);
        memcpy(s->rq, &f->data[2], 6);
        s->rq_pos = 6;
        s->rq_sn = 1;
        s->rq_multi = true;
    } else if (pci == 2u && s->rq_multi) {
        uint16_t remain = (uint16_t)(s->rq_len - s->rq_pos);
        uint16_t n = remain > 7u ? 7u : remain;
        memcpy(&s->rq[s->rq_pos], &f->data[1], n);
        s->rq_pos = (uint16_t)(s->rq_pos + n);
        if (s->rq_pos >= s->rq_len) {
            s->rq_multi = false;
            se_prepare(e);
        }
    } else if (pci == 3u && s->wait_fc) {
        s->wait_fc = false;
        int sent = 0;
        while (s->rsp_pos < s->rsp_len) {
            if (s->truncate_cf >= 0 && sent >= s->truncate_cf) {
                break;
            }
            uint16_t remain = (uint16_t)(s->rsp_len - s->rsp_pos);
            uint16_t n = remain > 7u ? 7u : remain;
            uint8_t d[8];
            memset(d, 0xAA, sizeof d);
            uint8_t sn = s->rsp_sn;
            if (s->wrong_sn && sent == 1) {
                sn = (uint8_t)((sn + 3u) & 0x0Fu);
            }
            d[0] = (uint8_t)(0x20u | sn);
            memcpy(&d[1], &s->rsp[s->rsp_pos], n);
            se_push(e, e->now, d);
            s->rsp_pos = (uint16_t)(s->rsp_pos + n);
            s->rsp_sn = (uint8_t)((s->rsp_sn + 1u) & 0x0Fu);
            sent++;
        }
    }
}

static void se_tick(penv_t *e)
{
    sece_t *s = &e->se;
    uint8_t keep = 0;
    for (uint8_t i = 0; i < s->n_ev; i++) {
        if ((int32_t)(e->now - s->ev[i].due) >= 0 && e->mock.q_n < CN_MOCK_QSIZE) {
            cn_mock_t *m = &e->mock;
            m->q[m->q_tail] = s->ev[i].f;
            m->q_tail = (uint8_t)((m->q_tail + 1u) % CN_MOCK_QSIZE);
            m->q_n++;
        } else {
            s->ev[keep++] = s->ev[i];
        }
    }
    s->n_ev = keep;
}

/* ---------------- hooks and env ---------------- */

static void tx_hook(void *ctx, const cn_can_frame_t *f)
{
    penv_t *e = (penv_t *)ctx;
    e->tx_total++;
    if (!is_poll(e->fsm.state)) {
        e->v_tx_state++;
    }
    if (e->mock.mode != CN_CAN_NORMAL) {
        e->v_tx_mode++;
    }
    if (!cn_car_awake_qualified(&e->fsm.aw)) {
        e->v_tx_unqualified++;
    }
    uint8_t pci = (uint8_t)(f->data[0] >> 4);
    if (f->id == e->tab->ecus[0].req_id && (pci == 0u || pci == 1u)) {
        e->tx_req_starts++;
        if (e->req_open) {
            e->v_overlap++;
        }
        e->req_open = true;
        if (e->req_n < 64u) {
            e->req_ts[e->req_n++] = e->now;
        }
        uint32_t cnt = 0;
        for (uint32_t i = 0; i < e->req_n; i++) {
            if ((uint32_t)(e->now - e->req_ts[i]) < 1000u) {
                cnt++;
            }
        }
        if (cnt > e->max_req_per_s) {
            e->max_req_per_s = cnt;
        }
        if (e->req_n >= 60u) {
            uint32_t k = 0;
            for (uint32_t i = 0; i < e->req_n; i++) {
                if ((uint32_t)(e->now - e->req_ts[i]) < 1000u) {
                    e->req_ts[k++] = e->req_ts[i];
                }
            }
            e->req_n = k;
        }
    }
    if (e->se.scripted) {
        se_on_tx(e, f);
    }
}

void penv_init(penv_t *e, const cn_dtab_t *tab, const cn_poller_cfg_t *cfg)
{
    memset(e, 0, sizeof *e);
    cn_rxwake_init(&e->rxwake);
    e->now = 1000;
    e->tab = tab;
    penv_default_truth(&e->truth);
    e->se.scripted = true;
    e->se.truncate_cf = -1;
    if (cfg != NULL) {
        e->cfg = *cfg;
    } else {
        cn_poller_cfg_default(&e->cfg);
        e->cfg.allow_mock = true;
    }
    (void)cn_dtab_make_core(tab, e->core_dids, &e->core);
    cn_mock_init(&e->mock, clk, e, &e->core);
    cn_mock_hal(&e->mock, &e->hal);
    e->mock.tx_hook = tx_hook;
    e->mock.tx_hook_ctx = e;
    e->bi.init_ok = true;
    e->bi.wake = CN_WAKE_POWERON;
    cn_fsm_boot(&e->fsm, &e->hal, &e->core, &e->bi, true);
    cn_sigstore_init(&e->store);
    e->init_rc = cn_poller_init(&e->pl, &e->fsm, tab, &e->store, &e->cfg);
    if (e->se.scripted) {
        e->mock.uds = (uint8_t)CN_UDS_MODE_TIMEOUT;     /* the built-in ECU stays silent (it still answers FC) */
    }
}

/* the two bus steps of the owner task: tick the core, then step the poller (and the invariant checks of penv) */
static void run_bus(penv_t *e)
{
    uint32_t stops = e->fsm.stop_count;
    cn_fsm_tick(&e->fsm);
    cn_poller_step(&e->pl);
    if (e->fsm.stop_count != stops && e->pl.st == CN_PL_WAIT) {
        e->v_after_stop++;                 /* a transaction survived the step in which the FSM stopped */
    }
    if (e->pl.st != CN_PL_WAIT) {
        e->req_open = false;
    }
    cn_state_t s = e->fsm.state;
    bool normal = e->mock.mode == CN_CAN_NORMAL;
    if (normal != is_poll(s) && s != CN_ST_FAULT) {
        e->v_tx_mode++;
    }
}

static void app_writes(penv_t *e)
{
    if (!e->app_silent && (e->now % 2000u) < 100u) {
        cn_fsm_post_app_seen(&e->fsm);       /* the app's profile ticker: an accepted Control write every 2 s */
    }
}

void penv_step(penv_t *e)
{
    e->now += 100u;
    app_writes(e);
    se_tick(e);
    run_bus(e);
}

/* 2026-12-10h: one owner-task round of 100 ms in 1 ms slices. wake = the RX wake of main.c: while a request is outstanding and a frame is
 * waiting, the two bus steps run at once (that is when the ISO-TP flow control leaves), exactly as the owner task does after the task
 * notification. wake = false: only the 100 ms grid, as before the fix. */
void penv_step_fine(penv_t *e, bool wake)
{
    for (uint32_t i = 1; i <= 100u; i++) {
        e->now += 1u;
        if (i == 1u) {
            app_writes(e);
        }
        se_tick(e);
        if (i == 100u) {
            run_bus(e);
            (void)cn_rxwake_arm(&e->rxwake, wake && cn_gate_outstanding(&e->fsm.gate));      /* main.c: armed right after the poller step */
        } else if (wake && e->mock.q_n > 0u && cn_rxwake_on_frame(&e->rxwake)) {              /* the receive interrupt: wake decision of the HAL */
            e->early_steps++;
            run_bus(e);
            (void)cn_rxwake_arm(&e->rxwake, cn_gate_outstanding(&e->fsm.gate));
        }
    }
}

void penv_run(penv_t *e, uint32_t ms)
{
    for (uint32_t t = 0; t < ms; t += 100u) {
        penv_step(e);
    }
}

bool penv_to_polling(penv_t *e, uint8_t profile)
{
    cn_mock_set_bus(&e->mock, 400, 14200);
    cn_fsm_set_ble(&e->fsm, true, true);
    (void)cn_fsm_set_profile(&e->fsm, profile);
    for (uint32_t t = 0; t < 90000u; t += 100u) {
        if (is_poll(e->fsm.state) && e->fsm.gate.open) {
            return true;
        }
        penv_step(e);
        cn_fsm_set_ble(&e->fsm, true, true);
        (void)cn_fsm_set_profile(&e->fsm, profile);
    }
    return is_poll(e->fsm.state);
}

uint32_t penv_violations(const penv_t *e)
{
    return e->v_tx_state + e->v_tx_mode + e->v_tx_unqualified + e->v_overlap + e->v_after_stop +
           (e->mock.tx_not_single_shot != 0u ? 1u : 0u) +
           (e->mock.tx_count != e->fsm.gate.stats.frames_sent ? 1u : 0u) + e->pl.stats.gate_hard;
}
