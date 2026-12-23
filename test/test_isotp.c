/* SPDX-License-Identifier: Apache-2.0 - ISO-TP unit tests (edge cases included) */
#include <string.h>

#include "cn_isotp.h"
#include "cn_test.h"

typedef struct {
    cn_can_frame_t q[64];
    int n;
    bool fail;
} fq_t;

static int out_q(void *ctx, const cn_can_frame_t *f)
{
    fq_t *q = (fq_t *)ctx;
    if (q->fail || q->n >= 64) {
        return -1;
    }
    q->q[q->n++] = *f;
    return 0;
}

typedef struct {
    cn_isotp_t a, b;
    fq_t qa, qb;       /* qa: frames A sent, qb: frames B sent */
} link_t;

static void link_init(link_t *l)
{
    memset(l, 0, sizeof *l);
    cn_isotp_init(&l->a, 0x100, 0x200, false, out_q, &l->qa);
    cn_isotp_init(&l->b, 0x200, 0x100, false, out_q, &l->qb);
}

static void pump(link_t *l, uint32_t now)
{
    for (int iter = 0; iter < 400; iter++) {
        (void)cn_isotp_poll(&l->a, now);
        (void)cn_isotp_poll(&l->b, now);
        if (l->qa.n == 0 && l->qb.n == 0) {
            return;
        }
        cn_can_frame_t tmp[64];
        int n = l->qa.n;
        memcpy(tmp, l->qa.q, sizeof(cn_can_frame_t) * (size_t)n);
        l->qa.n = 0;
        for (int i = 0; i < n; i++) {
            (void)cn_isotp_on_frame(&l->b, &tmp[i], now);
        }
        n = l->qb.n;
        memcpy(tmp, l->qb.q, sizeof(cn_can_frame_t) * (size_t)n);
        l->qb.n = 0;
        for (int i = 0; i < n; i++) {
            (void)cn_isotp_on_frame(&l->a, &tmp[i], now);
        }
    }
}

static void fill(uint8_t *p, size_t n)
{
    for (size_t i = 0; i < n; i++) {
        p[i] = (uint8_t)(i * 7u + 3u);
    }
}

static cn_can_frame_t mk(uint32_t id, uint8_t b0, uint8_t b1, uint8_t b2)
{
    cn_can_frame_t f;
    memset(&f, 0xAA, sizeof f);
    f.id = id;
    f.ext = false;
    f.len = 8;
    f.data[0] = b0;
    f.data[1] = b1;
    f.data[2] = b2;
    return f;
}

static void roundtrip(size_t len)
{
    link_t l;
    link_init(&l);
    uint8_t tx[CN_ISOTP_MAX_PAYLOAD], rx[CN_ISOTP_MAX_PAYLOAD];
    fill(tx, len);
    CN_ASSERT_EQ(cn_isotp_send(&l.a, tx, len, 1000), CN_ISOTP_OK);
    pump(&l, 1000);
    CN_ASSERT(cn_isotp_rx_ready(&l.b));
    size_t n = cn_isotp_take(&l.b, rx, sizeof rx);
    CN_ASSERT_EQ(n, len);
    CN_ASSERT(memcmp(tx, rx, len) == 0);
    CN_ASSERT(!cn_isotp_busy(&l.a));
    CN_ASSERT(!cn_isotp_busy(&l.b));
    CN_ASSERT_EQ(l.a.err_count + l.b.err_count, 0);
}

static void isotp_single_frame_all_lengths(void)
{
    for (size_t n = 1; n <= 7; n++) {
        roundtrip(n);
    }
}

static void isotp_multi_frame_lengths(void)
{
    static const size_t lens[] = { 8, 9, 13, 14, 15, 20, 62, 63, 127, 128 };   /* 128 forces sn wrap */
    for (size_t i = 0; i < sizeof lens / sizeof lens[0]; i++) {
        roundtrip(lens[i]);
    }
}

static void isotp_frames_are_padded_and_8_bytes(void)
{
    link_t l;
    link_init(&l);
    uint8_t d[3] = { 1, 2, 3 };
    CN_ASSERT_EQ(cn_isotp_send(&l.a, d, 3, 0), CN_ISOTP_OK);
    CN_ASSERT_EQ(l.qa.n, 1);
    CN_ASSERT_EQ(l.qa.q[0].len, 8);
    CN_ASSERT_EQ(l.qa.q[0].data[0], 0x03);
    CN_ASSERT_EQ(l.qa.q[0].data[4], CN_ISOTP_PAD);
}

static void isotp_send_oversize_and_bad_args(void)
{
    link_t l;
    link_init(&l);
    uint8_t big[CN_ISOTP_MAX_PAYLOAD + 1];
    memset(big, 1, sizeof big);
    CN_ASSERT_EQ(cn_isotp_send(&l.a, big, CN_ISOTP_MAX_PAYLOAD + 1u, 0), CN_ISOTP_ERR_OVERSIZE);
    CN_ASSERT_EQ(cn_isotp_send(&l.a, big, 0, 0), CN_ISOTP_ERR_BADLEN);
    CN_ASSERT_EQ(cn_isotp_send(&l.a, NULL, 3, 0), CN_ISOTP_ERR_BADLEN);
    CN_ASSERT_EQ(l.qa.n, 0);
    CN_ASSERT(!cn_isotp_busy(&l.a));
}

/* 2026-12-10i: a reply longer than the buffer. Default: refused with FC overflow (as before). With the truncate switch (the DTC list only): accepted, the first
 * CN_ISOTP_MAX_PAYLOAD bytes kept, the rest read and dropped, never written past the buffer, the announced length and the cut flag reported. */
static int tr_fc_n, tr_fc_fs;
static int tr_out(void *ctx, const cn_can_frame_t *f)
{
    (void)ctx;
    tr_fc_n++;
    tr_fc_fs = f->data[0] & 0x0F;
    return 0;
}

static void isotp_long_reply_is_cut_only_when_asked_and_never_overruns(void)
{
    struct { cn_isotp_t it; uint8_t canary[64]; } w;
    cn_can_frame_t f;
    memset(&f, 0, sizeof f);
    f.id = 0x77A;
    f.len = 8;
    cn_isotp_init(&w.it, 0x710, 0x77A, false, tr_out, NULL);
    memset(w.canary, 0x5A, sizeof w.canary);
    tr_fc_n = 0;
    f.data[0] = 0x11; f.data[1] = 0x2C;                  /* first frame, 300 bytes */
    CN_ASSERT_EQ(cn_isotp_on_frame(&w.it, &f, 0), CN_ISOTP_ERR_OVERFLOW);
    CN_ASSERT_EQ(tr_fc_n, 1);
    CN_ASSERT_EQ(tr_fc_fs, 2);                           /* flow status overflow */
    CN_ASSERT(!cn_isotp_rx_busy(&w.it));
    cn_isotp_init(&w.it, 0x710, 0x77A, false, tr_out, NULL);
    cn_isotp_set_rx_truncate(&w.it, true);
    tr_fc_n = 0;
    memset(f.data, 0, sizeof f.data);
    f.data[0] = 0x11; f.data[1] = 0x2C;
    for (int k = 2; k < 8; k++) { f.data[k] = (uint8_t)k; }
    CN_ASSERT_EQ(cn_isotp_on_frame(&w.it, &f, 0), CN_ISOTP_OK);
    CN_ASSERT_EQ(tr_fc_fs, 0);                           /* continue to send */
    unsigned sent = 6, sn = 1;
    while (sent < 300u) {
        memset(f.data, 0, sizeof f.data);
        f.data[0] = (uint8_t)(0x20u | (sn & 0x0Fu));
        for (unsigned k = 1; k < 8; k++) { f.data[k] = (uint8_t)(sent + k); }
        CN_ASSERT_EQ(cn_isotp_on_frame(&w.it, &f, 1), CN_ISOTP_OK);
        sent += 7u;
        sn++;
    }
    CN_ASSERT(cn_isotp_rx_ready(&w.it));
    uint8_t out[CN_ISOTP_MAX_PAYLOAD];
    CN_ASSERT_EQ(cn_isotp_take(&w.it, out, sizeof out), CN_ISOTP_MAX_PAYLOAD);
    uint16_t total = 0;
    CN_ASSERT(cn_isotp_rx_was_truncated(&w.it, &total));
    CN_ASSERT_EQ(total, 300);
    CN_ASSERT_EQ(out[0], 2);                             /* the first bytes are kept */
    for (size_t k = 0; k < sizeof w.canary; k++) {
        CN_ASSERT_EQ(w.canary[k], 0x5A);                 /* nothing written past the object */
    }
    cn_isotp_init(&w.it, 0x710, 0x77A, false, tr_out, NULL);
    cn_isotp_set_rx_truncate(&w.it, true);
    memset(f.data, 0, sizeof f.data);
    f.data[0] = 0x03; f.data[1] = 0x59; f.data[2] = 0x02; f.data[3] = 0xFF;
    CN_ASSERT_EQ(cn_isotp_on_frame(&w.it, &f, 0), CN_ISOTP_OK);
    CN_ASSERT_EQ(cn_isotp_take(&w.it, out, sizeof out), 3);
    CN_ASSERT(!cn_isotp_rx_was_truncated(&w.it, &total));
    CN_ASSERT_EQ(total, 3);
}

static void isotp_send_while_busy(void)
{
    link_t l;
    link_init(&l);
    uint8_t d[20];
    fill(d, sizeof d);
    CN_ASSERT_EQ(cn_isotp_send(&l.a, d, sizeof d, 0), CN_ISOTP_OK);
    CN_ASSERT_EQ(cn_isotp_send(&l.a, d, 3, 0), CN_ISOTP_ERR_BUSY);
    CN_ASSERT(cn_isotp_tx_busy(&l.a));
}

static void isotp_peer_first_frame_too_big_gets_overflow_fc(void)
{
    link_t l;
    link_init(&l);
    cn_can_frame_t ff = mk(0x100, 0x10 | 0x00, 200, 0);     /* len 200 > 128 */
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &ff, 0), CN_ISOTP_ERR_OVERFLOW);
    CN_ASSERT_EQ(l.qb.n, 1);
    CN_ASSERT_EQ(l.qb.q[0].data[0], 0x32);
    CN_ASSERT(!cn_isotp_rx_busy(&l.b));
}

static void isotp_bad_sequence_number_aborts(void)
{
    link_t l;
    link_init(&l);
    cn_can_frame_t ff = mk(0x100, 0x10, 20, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &ff, 0), CN_ISOTP_OK);
    CN_ASSERT(cn_isotp_rx_busy(&l.b));
    cn_can_frame_t cf = mk(0x100, 0x22, 0, 0);               /* expects sn 1 */
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &cf, 1), CN_ISOTP_ERR_SEQ);
    CN_ASSERT(!cn_isotp_rx_busy(&l.b));
    CN_ASSERT(!cn_isotp_rx_ready(&l.b));
}

static void isotp_duplicate_and_skipped_cf_detected(void)
{
    link_t l;
    link_init(&l);
    cn_can_frame_t ff = mk(0x100, 0x10, 30, 0);
    (void)cn_isotp_on_frame(&l.b, &ff, 0);
    cn_can_frame_t c1 = mk(0x100, 0x21, 0, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &c1, 1), CN_ISOTP_OK);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &c1, 2), CN_ISOTP_ERR_SEQ);     /* duplicate */
    (void)cn_isotp_on_frame(&l.b, &ff, 3);
    cn_can_frame_t c3 = mk(0x100, 0x23, 0, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &c3, 4), CN_ISOTP_ERR_SEQ);     /* skipped */
}

static void isotp_stray_consecutive_frame_is_unexpected(void)
{
    link_t l;
    link_init(&l);
    cn_can_frame_t cf = mk(0x100, 0x21, 0, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &cf, 0), CN_ISOTP_ERR_UNEXPECTED);
    cn_can_frame_t fc = mk(0x100, 0x30, 0, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &fc, 0), CN_ISOTP_ERR_UNEXPECTED);
}

static void isotp_rx_consecutive_timeout(void)
{
    link_t l;
    link_init(&l);
    cn_can_frame_t ff = mk(0x100, 0x10, 20, 0);
    (void)cn_isotp_on_frame(&l.b, &ff, 5000);
    CN_ASSERT_EQ(cn_isotp_poll(&l.b, 5000u + CN_ISOTP_N_CR_MS - 1u), CN_ISOTP_OK);
    CN_ASSERT(cn_isotp_rx_busy(&l.b));
    CN_ASSERT_EQ(cn_isotp_poll(&l.b, 5000u + CN_ISOTP_N_CR_MS), CN_ISOTP_ERR_TIMEOUT);
    CN_ASSERT(!cn_isotp_rx_busy(&l.b));
}

static void isotp_tx_flow_control_timeout(void)
{
    link_t l;
    link_init(&l);
    uint8_t d[20];
    fill(d, sizeof d);
    (void)cn_isotp_send(&l.a, d, sizeof d, 100);
    CN_ASSERT_EQ(cn_isotp_poll(&l.a, 100u + CN_ISOTP_N_BS_MS - 1u), CN_ISOTP_OK);
    CN_ASSERT_EQ(cn_isotp_poll(&l.a, 100u + CN_ISOTP_N_BS_MS), CN_ISOTP_ERR_TIMEOUT);
    CN_ASSERT(!cn_isotp_tx_busy(&l.a));
}

static void isotp_timeouts_survive_clock_wrap(void)
{
    link_t l;
    link_init(&l);
    uint8_t d[20];
    fill(d, sizeof d);
    uint32_t t0 = 0xFFFFFF00u;
    (void)cn_isotp_send(&l.a, d, sizeof d, t0);
    CN_ASSERT_EQ(cn_isotp_poll(&l.a, t0 + 500u), CN_ISOTP_OK);     /* wraps past 0 */
    CN_ASSERT_EQ(cn_isotp_poll(&l.a, t0 + 1000u), CN_ISOTP_ERR_TIMEOUT);
}

static void isotp_flow_control_wait_limit(void)
{
    link_t l;
    link_init(&l);
    uint8_t d[20];
    fill(d, sizeof d);
    (void)cn_isotp_send(&l.a, d, sizeof d, 0);
    cn_can_frame_t w = mk(0x200, 0x31, 0, 0);
    for (unsigned i = 0; i < CN_ISOTP_MAX_WAIT_FC; i++) {
        CN_ASSERT_EQ(cn_isotp_on_frame(&l.a, &w, i), CN_ISOTP_OK);
    }
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.a, &w, 99), CN_ISOTP_ERR_WAITLIMIT);
    CN_ASSERT(!cn_isotp_tx_busy(&l.a));
}

static void isotp_flow_control_overflow_and_reserved(void)
{
    link_t l;
    link_init(&l);
    uint8_t d[20];
    fill(d, sizeof d);
    (void)cn_isotp_send(&l.a, d, sizeof d, 0);
    cn_can_frame_t ov = mk(0x200, 0x32, 0, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.a, &ov, 1), CN_ISOTP_ERR_OVERFLOW);
    CN_ASSERT(!cn_isotp_tx_busy(&l.a));
    (void)cn_isotp_send(&l.a, d, sizeof d, 2);
    cn_can_frame_t rs = mk(0x200, 0x35, 0, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.a, &rs, 3), CN_ISOTP_ERR_BADPCI);
    cn_can_frame_t bad = mk(0x100, 0x70, 0, 0);               /* reserved PCI type 7 */
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &bad, 4), CN_ISOTP_ERR_BADPCI);
}

static void isotp_stmin_pacing(void)
{
    link_t l;
    link_init(&l);
    uint8_t d[30];
    fill(d, sizeof d);
    (void)cn_isotp_send(&l.a, d, sizeof d, 1000);
    l.qa.n = 0;
    cn_can_frame_t fc = mk(0x200, 0x30, 0, 10);               /* CTS, BS 0, STmin 10 ms */
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.a, &fc, 1000), CN_ISOTP_OK);
    CN_ASSERT_EQ(l.qa.n, 1);                                  /* first CF at once */
    (void)cn_isotp_poll(&l.a, 1009);
    CN_ASSERT_EQ(l.qa.n, 1);
    (void)cn_isotp_poll(&l.a, 1010);
    CN_ASSERT_EQ(l.qa.n, 2);
    (void)cn_isotp_poll(&l.a, 1010);
    CN_ASSERT_EQ(l.qa.n, 2);
    (void)cn_isotp_poll(&l.a, 1020);
    CN_ASSERT_EQ(l.qa.n, 3);
}

static void isotp_block_size(void)
{
    link_t l;
    link_init(&l);
    uint8_t d[50];
    fill(d, sizeof d);
    (void)cn_isotp_send(&l.a, d, sizeof d, 0);
    l.qa.n = 0;
    cn_can_frame_t fc = mk(0x200, 0x30, 2, 0);                /* BS 2 */
    (void)cn_isotp_on_frame(&l.a, &fc, 0);
    CN_ASSERT_EQ(l.qa.n, 2);
    (void)cn_isotp_poll(&l.a, 10);
    CN_ASSERT_EQ(l.qa.n, 2);                                  /* waits for the next FC */
    (void)cn_isotp_on_frame(&l.a, &fc, 11);
    CN_ASSERT_EQ(l.qa.n, 4);
}

static void isotp_single_frame_while_receiving_aborts(void)
{
    link_t l;
    link_init(&l);
    cn_can_frame_t ff = mk(0x100, 0x10, 20, 0);
    (void)cn_isotp_on_frame(&l.b, &ff, 0);
    cn_can_frame_t sf = mk(0x100, 0x02, 0x11, 0x22);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &sf, 1), CN_ISOTP_ERR_UNEXPECTED);
    CN_ASSERT(!cn_isotp_rx_busy(&l.b));
    CN_ASSERT(!cn_isotp_rx_ready(&l.b));
}

static void isotp_bad_length_fields(void)
{
    link_t l;
    link_init(&l);
    cn_can_frame_t sf0 = mk(0x100, 0x00, 0, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &sf0, 0), CN_ISOTP_ERR_BADLEN);
    cn_can_frame_t sf8 = mk(0x100, 0x08, 0, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &sf8, 0), CN_ISOTP_ERR_BADLEN);
    cn_can_frame_t sfshort = mk(0x100, 0x05, 0, 0);
    sfshort.len = 3;                                          /* claims 5 data bytes, has 2 */
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &sfshort, 0), CN_ISOTP_ERR_BADLEN);
    cn_can_frame_t ff7 = mk(0x100, 0x10, 7, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &ff7, 0), CN_ISOTP_ERR_BADLEN);
    cn_can_frame_t ff0 = mk(0x100, 0x10, 0, 0);               /* 32-bit length escape: not supported */
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &ff0, 0), CN_ISOTP_ERR_BADLEN);
    CN_ASSERT(!cn_isotp_busy(&l.b));
    cn_can_frame_t empty = mk(0x100, 0, 0, 0);
    empty.len = 0;
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &empty, 0), CN_ISOTP_ERR_BADLEN);
}

static void isotp_other_ids_ignored(void)
{
    link_t l;
    link_init(&l);
    cn_can_frame_t f = mk(0x555, 0x10, 20, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &f, 0), CN_ISOTP_OK);
    CN_ASSERT(!cn_isotp_busy(&l.b));
    f = mk(0x100, 0x02, 1, 2);
    f.ext = true;                                             /* same number, other address space */
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.b, &f, 0), CN_ISOTP_OK);
    CN_ASSERT(!cn_isotp_rx_ready(&l.b));
}

static void isotp_out_failure_reported(void)
{
    link_t l;
    link_init(&l);
    l.qa.fail = true;
    uint8_t d[20];
    fill(d, sizeof d);
    CN_ASSERT_EQ(cn_isotp_send(&l.a, d, 3, 0), CN_ISOTP_ERR_TX);
    CN_ASSERT_EQ(cn_isotp_send(&l.a, d, sizeof d, 0), CN_ISOTP_ERR_TX);
    CN_ASSERT(!cn_isotp_tx_busy(&l.a));
    l.qa.fail = false;
    (void)cn_isotp_send(&l.a, d, sizeof d, 0);
    l.qa.fail = true;                                         /* CF refused mid-transfer */
    cn_can_frame_t fc = mk(0x200, 0x30, 0, 0);
    CN_ASSERT_EQ(cn_isotp_on_frame(&l.a, &fc, 1), CN_ISOTP_ERR_TX);
    CN_ASSERT(!cn_isotp_tx_busy(&l.a));
}

static void isotp_take_needs_room(void)
{
    link_t l;
    link_init(&l);
    uint8_t d[5] = { 1, 2, 3, 4, 5 };
    (void)cn_isotp_send(&l.a, d, 5, 0);
    pump(&l, 0);
    uint8_t small[2];
    CN_ASSERT_EQ(cn_isotp_take(&l.b, small, sizeof small), 0);
    CN_ASSERT(cn_isotp_rx_ready(&l.b));
    uint8_t ok[5];
    CN_ASSERT_EQ(cn_isotp_take(&l.b, ok, sizeof ok), 5);
}

const cn_test_case_t cn_suite_isotp[] = {
    { "isotp_single_frame_all_lengths", isotp_single_frame_all_lengths },
    { "isotp_multi_frame_lengths", isotp_multi_frame_lengths },
    { "isotp_frames_are_padded_and_8_bytes", isotp_frames_are_padded_and_8_bytes },
    { "isotp_send_oversize_and_bad_args", isotp_send_oversize_and_bad_args },
    { "isotp_send_while_busy", isotp_send_while_busy },
    { "isotp_peer_first_frame_too_big_gets_overflow_fc", isotp_peer_first_frame_too_big_gets_overflow_fc },
    { "isotp_bad_sequence_number_aborts", isotp_bad_sequence_number_aborts },
    { "isotp_duplicate_and_skipped_cf_detected", isotp_duplicate_and_skipped_cf_detected },
    { "isotp_stray_consecutive_frame_is_unexpected", isotp_stray_consecutive_frame_is_unexpected },
    { "isotp_rx_consecutive_timeout", isotp_rx_consecutive_timeout },
    { "isotp_tx_flow_control_timeout", isotp_tx_flow_control_timeout },
    { "isotp_timeouts_survive_clock_wrap", isotp_timeouts_survive_clock_wrap },
    { "isotp_flow_control_wait_limit", isotp_flow_control_wait_limit },
    { "isotp_flow_control_overflow_and_reserved", isotp_flow_control_overflow_and_reserved },
    { "isotp_stmin_pacing", isotp_stmin_pacing },
    { "isotp_block_size", isotp_block_size },
    { "isotp_single_frame_while_receiving_aborts", isotp_single_frame_while_receiving_aborts },
    { "isotp_bad_length_fields", isotp_bad_length_fields },
    { "isotp_other_ids_ignored", isotp_other_ids_ignored },
    { "isotp_out_failure_reported", isotp_out_failure_reported },
    { "isotp_take_needs_room", isotp_take_needs_room },
    { "isotp_long_reply_is_cut_only_when_asked_and_never_overruns", isotp_long_reply_is_cut_only_when_asked_and_never_overruns },
};
const size_t cn_suite_isotp_n = sizeof cn_suite_isotp / sizeof cn_suite_isotp[0];
