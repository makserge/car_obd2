/* SPDX-License-Identifier: Apache-2.0 - Device Info and Status serialisers, Cell Block pager */
#include <string.h>

#include "cn_codec.h"

uint32_t cn_caps_real_poll_ex(bool poller_ok, uint16_t cell_count, bool chunked)
{
    if (!poller_ok) {
        return 0u;
    }
    return CN_CAP_UDS_POLL | CN_CAP_DTC_READ | (cell_count != 0u ? CN_CAP_CELL_BLOCK : 0u) |
           (cell_count != 0u && chunked ? CN_CAP_CELL_CHUNKS : 0u);
}

uint32_t cn_caps_real_poll(bool poller_ok, uint16_t cell_count)
{
    return cn_caps_real_poll_ex(poller_ok, cell_count, false);
}

int cn_devinfo_encode(const cn_devinfo_t *d, uint8_t out[CN_DEVINFO_LEN])
{
    if (d == NULL || out == NULL) {
        return CN_CODEC_ERR_ARG;
    }
    memset(out, 0, CN_DEVINFO_LEN);                  /* reserved bytes are 0 */
    out[0] = (uint8_t)CN_PROTO_MAJOR;
    out[1] = (uint8_t)CN_PROTO_MINOR;
    out[2] = d->min_app_proto_minor;
    out[3] = d->fw_major;
    out[4] = d->fw_minor;
    out[5] = d->fw_patch;
    cn_put_u16(&out[6], d->fw_build);
    memcpy(&out[8], d->hw_id, 6);
    out[14] = d->hw_rev;
    out[15] = d->mock ? 1u : 0u;
    cn_put_u32(&out[16], d->capabilities & CN_CAP_ALL_DEFINED);
    return (int)CN_DEVINFO_LEN;
}

int cn_status_encode(const cn_wire_status_t *s, uint8_t out[CN_STATUS_LEN], bool *clamped)
{
    if (s == NULL || out == NULL) {
        return CN_CODEC_ERR_ARG;
    }
    bool c = false;
    uint8_t ast = s->adapter_state;
    uint8_t link = s->can_link;
    uint8_t car = s->car_state;
    uint8_t flags = s->flags;
    uint8_t prof = s->poll_profile;
    if (ast > CN_WIRE_ADAPTER_STATE_MAX) { ast = (uint8_t)CN_WIRE_ADAPTER_STATE_MAX; c = true; }   /* FAULT */
    if (link > CN_WIRE_CAN_LINK_MAX) { link = 0; c = true; }
    if (car > CN_WIRE_CAR_STATE_MAX) { car = 0; c = true; }
    if ((flags & ~CN_WIRE_FLAGS_DEFINED) != 0u) { flags &= (uint8_t)CN_WIRE_FLAGS_DEFINED; c = true; }
    if (prof > 3u) { prof = 0; c = true; }
    memset(out, 0, CN_STATUS_LEN);
    out[0] = ast;
    out[1] = link;
    out[2] = car;
    out[3] = flags;
    cn_put_u16(&out[4], s->v12_mv);
    cn_put_u32(&out[6], s->uptime_s);
    cn_put_u16(&out[10], s->last_error);
    out[12] = prof;
    out[13] = s->qualify_s;
    out[14] = s->lock_gate > 3u ? 3u : s->lock_gate;     /* 10r: lock gate reason (0 open); byte 15 reserved = 0 */
    if (clamped != NULL) {
        *clamped = c;
    }
    return (int)CN_STATUS_LEN;
}

/* ---------------- Cell Block pager ---------------- */

void cn_cellpager_init(cn_cellpager_t *p)
{
    memset(p, 0, sizeof *p);
}

int cn_cellpager_begin(cn_cellpager_t *p, const uint16_t *cells, uint8_t count, uint32_t read_ms)
{
    return cn_cellpager_begin_ex(p, cells, count, read_ms, false, 0u, false);
}

size_t cn_cellpager_page_len(const cn_cellpager_t *p)
{
    return (p != NULL && p->trailer) ? (size_t)CN_CELLBLOCK_PAGE_LEN_TRAILER : (size_t)CN_CELLBLOCK_PAGE_LEN;
}

int cn_cellpager_begin_ex(cn_cellpager_t *p, const uint16_t *cells, uint8_t count, uint32_t read_ms, bool trailer, uint8_t attempted,
                          bool complete)
{
    if (p == NULL || cells == NULL || count == 0u || count > CN_CELL_MAX) {
        return CN_CODEC_ERR_ARG;
    }
    memset(p->cells, 0xFF, sizeof p->cells);
    for (uint8_t i = 0; i < count; i++) {
        uint16_t v = cells[i];
        p->cells[i] = (v >= CN_CELL_MV_MIN && v <= CN_CELL_MV_MAX) ? v : (uint16_t)CN_CELL_NOT_READ;
    }
    p->count = count;
    p->trailer = trailer;
    p->attempted = attempted > count ? count : attempted;
    p->complete = trailer && complete;
    p->page_count = (uint8_t)((count + CN_CELLS_PER_PAGE - 1u) / CN_CELLS_PER_PAGE);
    p->next_page = 0;
    p->t_ms = read_ms;
    p->active = true;
    return CN_CODEC_OK;
}

int cn_cellpager_next(cn_cellpager_t *p, uint8_t *out, size_t cap)
{
    if (p == NULL || out == NULL) {
        return CN_CODEC_ERR_ARG;
    }
    if (!p->active || p->next_page >= p->page_count) {
        p->active = false;
        return 0;
    }
    size_t page_len = cn_cellpager_page_len(p);
    if (cap < page_len) {
        return CN_CODEC_ERR_SPACE;
    }
    out[0] = (uint8_t)CN_PROTO_MAJOR;
    out[1] = p->next_page;
    out[2] = p->page_count;
    out[3] = p->count;
    cn_put_u32(&out[4], p->t_ms);
    for (uint8_t i = 0; i < CN_CELLS_PER_PAGE; i++) {
        size_t idx = (size_t)p->next_page * CN_CELLS_PER_PAGE + i;
        uint16_t v = (idx < p->count) ? p->cells[idx] : (uint16_t)CN_CELL_NOT_READ;
        cn_put_u16(&out[8u + 2u * i], v);
    }
    if (p->trailer) {
        out[CN_CELLBLOCK_PAGE_LEN] = p->attempted;
        out[CN_CELLBLOCK_PAGE_LEN + 1u] = p->complete ? (uint8_t)CN_CELLBLOCK_TRAILER_COMPLETE : 0u;
    }
    p->next_page++;
    if (p->next_page >= p->page_count) {
        p->active = false;
    }
    return (int)page_len;
}

bool cn_cellpager_active(const cn_cellpager_t *p)
{
    return p != NULL && p->active;
}
