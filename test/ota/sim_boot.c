/* SPDX-License-Identifier: Apache-2.0
 * Host model of the OTA flash layout and the bootloader slot choice (see sim_boot.h). */
#include "sim_boot.h"

#include <string.h>

static uint32_t rd32(const uint8_t *p)
{
    return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) | ((uint32_t)p[3] << 24);
}

static uint32_t seq_crc(uint32_t seq)
{
    uint8_t b[4] = { (uint8_t)seq, (uint8_t)(seq >> 8), (uint8_t)(seq >> 16), (uint8_t)(seq >> 24) };
    return cn_ota_crc32(b, 4) ^ 0x5A5A5A5Au;
}

/* one flash byte: false when the power failed before it */
static bool spend(sim_t *s)
{
    if (s->dead) {
        return false;
    }
    if (s->budget == 0) {
        s->dead = true;
        return false;
    }
    if (s->budget > 0) {
        s->budget--;
    }
    return true;
}

/* erase + write one otadata sector, byte by byte in struct order (seq, state, crc last) */
static bool od_write(sim_t *s, int e, uint32_t seq, uint32_t state)
{
    if (!spend(s)) {
        return false;
    }
    memset(s->od[e].raw, 0xFF, sizeof s->od[e].raw);      /* sector erase */
    uint8_t v[12];
    uint32_t crc = seq_crc(seq);
    for (int i = 0; i < 4; i++) {
        v[i] = (uint8_t)(seq >> (8 * i));
        v[4 + i] = (uint8_t)(state >> (8 * i));
        v[8 + i] = (uint8_t)(crc >> (8 * i));
    }
    for (int i = 0; i < 12; i++) {
        if (!spend(s)) {
            return false;
        }
        s->od[e].raw[i] = v[i];
    }
    return true;
}

static bool od_valid(const sim_otadata_t *o, uint32_t *seq, uint32_t *state)
{
    uint32_t q = rd32(&o->raw[0]);
    uint32_t st = rd32(&o->raw[4]);
    uint32_t c = rd32(&o->raw[8]);
    if (q == 0xFFFFFFFFu || q == 0u || c != seq_crc(q)) {
        return false;
    }
    *seq = q;
    *state = st;
    return true;
}

void sim_init(sim_t *s, uint32_t factory_version)
{
    memset(s, 0, sizeof *s);
    memset(s->od, 0xFF, sizeof s->od);                     /* fresh otadata: boots factory */
    s->slot[SIM_FACTORY].complete = true;
    s->slot[SIM_FACTORY].version = factory_version;
    s->slot[SIM_FACTORY].len = 64;
    s->running = SIM_FACTORY;
    s->write_slot = -1;
    s->budget = -1;
}

static int next_update_slot(const sim_t *s)
{
    return s->running == 0 ? 1 : 0;                        /* factory -> ota_0, ota_0 -> ota_1, ota_1 -> ota_0 */
}

static int f_begin(void *ctx, uint32_t image_len)
{
    sim_t *s = ctx;
    int w = next_update_slot(s);
    if (w == s->running || image_len > SIM_SLOT_BYTES || !spend(s)) {
        return -1;
    }
    memset(s->slot[w].data, 0xFF, sizeof s->slot[w].data);  /* erase */
    s->slot[w].len = 0;
    s->slot[w].expect = image_len;
    s->slot[w].complete = false;
    s->write_slot = w;
    return 0;
}

static int f_write(void *ctx, uint32_t off, const uint8_t *d, size_t n)
{
    sim_t *s = ctx;
    if (s->write_slot < 0) {
        return -1;
    }
    sim_slot_t *sl = &s->slot[s->write_slot];
    if (off != sl->len || off + n > SIM_SLOT_BYTES) {
        return -1;                                         /* esp_ota_write is sequential */
    }
    for (size_t i = 0; i < n; i++) {
        if (!spend(s)) {
            return -1;
        }
        sl->data[off + i] = d[i];
        sl->len++;
    }
    s->n_writes++;
    return 0;
}

static int f_finish(void *ctx)
{
    sim_t *s = ctx;
    if (s->write_slot < 0 || s->dead) {
        return -1;
    }
    sim_slot_t *sl = &s->slot[s->write_slot];
    if (sl->len != sl->expect) {
        return -1;                                         /* esp_ota_end: image validation fails */
    }
    sl->complete = true;
    cn_ota_fwinfo_t fi;
    sl->version = 0;
    for (uint32_t i = 0; i + CN_OTA_FWINFO_LEN <= sl->len; i++) {
        if (cn_ota_fwinfo_parse(&sl->data[i], sl->len - i, &fi)) {
            sl->version = fi.fw_version;
            break;
        }
    }
    return 0;
}

static int f_activate(void *ctx)
{
    sim_t *s = ctx;
    if (s->write_slot < 0 || !s->slot[s->write_slot].complete) {
        return -1;
    }
    /* esp_ota_set_boot_partition: new seq so that (seq-1) % 2 == slot, written into the OLDER entry, state NEW */
    uint32_t q0 = 0, q1 = 0, st = 0;
    bool v0 = od_valid(&s->od[0], &q0, &st), v1 = od_valid(&s->od[1], &q1, &st);
    uint32_t maxq = (v0 && q0 > (v1 ? q1 : 0u)) ? q0 : (v1 ? q1 : 0u);
    uint32_t seq = maxq + 1u;
    while ((int)((seq - 1u) % 2u) != s->write_slot) {
        seq++;
    }
    int e = !v0 ? 0 : !v1 ? 1 : (q0 < q1 ? 0 : 1);
    if (!od_write(s, e, seq, SIM_ST_NEW)) {
        return -1;
    }
    s->n_activate++;
    s->write_slot = -1;
    return 0;
}

static void f_abort(void *ctx)
{
    sim_t *s = ctx;
    s->write_slot = -1;                                    /* esp_ota_abort: the slot stays erased / partial */
}

cn_ota_flash_t sim_flash(sim_t *s)
{
    cn_ota_flash_t f = { s, f_begin, f_write, f_finish, f_activate, f_abort };
    return f;
}

static bool bootable(const sim_t *s, int slot)
{
    return s->slot[slot].complete;
}

int sim_reboot(sim_t *s)
{
    s->dead = false;
    s->budget = -1;
    s->write_slot = -1;
    s->running_pending = false;
    for (int round = 0; round < 3; round++) {
        uint32_t q[2] = { 0, 0 }, st[2] = { 0, 0 };
        bool v[2] = { od_valid(&s->od[0], &q[0], &st[0]), od_valid(&s->od[1], &q[1], &st[1]) };
        int order[2] = { 0, 1 };
        if (v[1] && (!v[0] || q[1] > q[0])) {
            order[0] = 1;
            order[1] = 0;
        }
        bool changed = false;
        for (int k = 0; k < 2; k++) {
            int e = order[k];
            if (!v[e]) {
                continue;
            }
            int slot = (int)((q[e] - 1u) % 2u);
            if (st[e] == SIM_ST_PENDING) {
                (void)od_write(s, e, q[e], SIM_ST_ABORTED);     /* never confirmed: rollback */
                changed = true;
                break;
            }
            if (st[e] == SIM_ST_ABORTED || st[e] == SIM_ST_INVALID || !bootable(s, slot)) {
                continue;
            }
            if (st[e] == SIM_ST_NEW) {
                (void)od_write(s, e, q[e], SIM_ST_PENDING);
                s->running_pending = true;
            }
            s->running = slot;
            return slot;
        }
        if (!changed) {
            break;
        }
    }
    s->running = SIM_FACTORY;
    return SIM_FACTORY;
}

void sim_mark_valid(sim_t *s)
{
    if (!s->running_pending) {
        return;
    }
    for (int e = 0; e < 2; e++) {
        uint32_t q, st;
        if (od_valid(&s->od[e], &q, &st) && st == SIM_ST_PENDING && (int)((q - 1u) % 2u) == s->running) {
            (void)od_write(s, e, q, SIM_ST_VALID);
        }
    }
    s->running_pending = false;
}

int sim_mark_invalid_and_reboot(sim_t *s)
{
    for (int e = 0; e < 2; e++) {
        uint32_t q, st;
        if (od_valid(&s->od[e], &q, &st) && (int)((q - 1u) % 2u) == s->running) {
            (void)od_write(s, e, q, SIM_ST_INVALID);
        }
    }
    return sim_reboot(s);
}

uint32_t sim_running_version(const sim_t *s)
{
    return s->slot[s->running].version;
}
