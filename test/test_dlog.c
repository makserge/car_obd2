/* SPDX-License-Identifier: Apache-2.0
 * Debug log ring (cn_dlog.h, roadmap M6 "debug log") and the round-3 LOW-7 pairing hold limit (cn_pairing.h). */
#include <string.h>

#include "cn_dlog.h"
#include "cn_pairing.h"
#include "cn_test.h"

static cn_dlog_t D;

static void dlog_random_memory_starts_empty_and_valid(void)
{
    memset(&D, 0xA5, sizeof D);                       /* power-on: RTC no-init RAM is random */
    CN_ASSERT(!cn_dlog_valid(&D));
    CN_ASSERT_EQ(cn_dlog_count(&D), 0);
    CN_ASSERT(!cn_dlog_open(&D));                     /* not kept */
    CN_ASSERT(cn_dlog_valid(&D));
    CN_ASSERT_EQ(D.boot, 1);
    CN_ASSERT_EQ(cn_dlog_count(&D), 0);
    cn_dlog_entry_t e;
    CN_ASSERT(!cn_dlog_next(&D, &e, NULL));
    CN_ASSERT(!cn_dlog_get(&D, 0, &e));
}

static void dlog_entries_survive_a_reopen_in_order(void)
{
    memset(&D, 0, sizeof D);
    (void)cn_dlog_open(&D);
    cn_dlog_push(&D, 100, CN_EV_STATE, 0x0102);
    cn_dlog_push(&D, 200, CN_EV_STOP, 5);
    CN_ASSERT(cn_dlog_open(&D));                      /* reset: kept */
    CN_ASSERT_EQ(D.boot, 2);
    cn_dlog_push(&D, 50, CN_EV_ERROR, 0x0005);
    CN_ASSERT_EQ(cn_dlog_count(&D), 3);
    cn_dlog_entry_t e;
    uint32_t lost = 99;
    CN_ASSERT(cn_dlog_next(&D, &e, &lost));
    CN_ASSERT_EQ(lost, 0);
    CN_ASSERT_EQ(e.ev, CN_EV_STATE);
    CN_ASSERT_EQ(e.boot, 1);
    CN_ASSERT_EQ(e.arg, 0x0102);
    CN_ASSERT(cn_dlog_next(&D, &e, NULL));
    CN_ASSERT_EQ(e.ev, CN_EV_STOP);
    CN_ASSERT(cn_dlog_next(&D, &e, NULL));
    CN_ASSERT_EQ(e.ev, CN_EV_ERROR);
    CN_ASSERT_EQ(e.boot, 2);
    CN_ASSERT(!cn_dlog_next(&D, &e, NULL));           /* each entry is printed once */
    CN_ASSERT(cn_dlog_open(&D));
    CN_ASSERT(!cn_dlog_next(&D, &e, NULL));           /* printed state survives the reset too */
}

static void dlog_is_bounded_and_counts_what_it_lost(void)
{
    memset(&D, 0, sizeof D);
    (void)cn_dlog_open(&D);
    for (uint32_t i = 0; i < 3u * CN_DLOG_N + 5u; i++) {
        cn_dlog_push(&D, i, CN_EV_BLE, i);
    }
    CN_ASSERT_EQ(cn_dlog_count(&D), CN_DLOG_N);
    cn_dlog_entry_t e;
    CN_ASSERT(cn_dlog_get(&D, 0, &e));
    CN_ASSERT_EQ(e.arg, 2u * CN_DLOG_N + 5u);         /* oldest retained */
    CN_ASSERT(cn_dlog_get(&D, CN_DLOG_N - 1u, &e));
    CN_ASSERT_EQ(e.arg, 3u * CN_DLOG_N + 4u);         /* newest */
    CN_ASSERT(!cn_dlog_get(&D, CN_DLOG_N, &e));
    uint32_t lost = 0;
    CN_ASSERT(cn_dlog_next(&D, &e, &lost));
    CN_ASSERT_EQ(lost, 2u * CN_DLOG_N + 5u);
    CN_ASSERT_EQ(e.arg, 2u * CN_DLOG_N + 5u);
    uint32_t n = 1;
    while (cn_dlog_next(&D, &e, &lost)) {
        CN_ASSERT_EQ(lost, 0);
        n++;
    }
    CN_ASSERT_EQ(n, CN_DLOG_N);
}

static void dlog_corrupt_header_is_detected_never_trusted(void)
{
    memset(&D, 0, sizeof D);
    (void)cn_dlog_open(&D);
    cn_dlog_push(&D, 1, CN_EV_STATE, 1);
    D.written = 0xFFFFFF00u;                          /* a bit flip in the header: the check value no longer matches */
    CN_ASSERT(!cn_dlog_valid(&D));
    CN_ASSERT_EQ(cn_dlog_count(&D), 0);
    cn_dlog_entry_t e;
    CN_ASSERT(!cn_dlog_next(&D, &e, NULL));
    cn_dlog_push(&D, 2, CN_EV_STOP, 2);               /* a push on a corrupt block starts a fresh ring */
    CN_ASSERT(cn_dlog_valid(&D));
    CN_ASSERT_EQ(cn_dlog_count(&D), 1);
    D.printed = D.written + 1u;
    cn_dlog_seal(&D);
    CN_ASSERT(!cn_dlog_valid(&D));                    /* printed > written is impossible: invalid */
}

static void dlog_event_names_are_total(void)
{
    for (unsigned ev = 0; ev < 256u; ev++) {
        const char *n = cn_dlog_ev_name((uint8_t)ev);
        CN_ASSERT(n != NULL && n[0] != '\0');
    }
    CN_ASSERT(strcmp(cn_dlog_ev_name(CN_EV_ERROR), "error") == 0);
    CN_ASSERT(strcmp(cn_dlog_ev_name(CN_DLOG_EV_TX_REFUSED), "tx_disabled") == 0);
    CN_ASSERT(strcmp(cn_dlog_ev_name(200), "?") == 0);
}

static void pair_unauthenticated_hold_is_limited(void)
{
    CN_ASSERT(cn_pair_unenc_hold_ok(1000u, 1000u));
    CN_ASSERT(cn_pair_unenc_hold_ok(1000u, 1000u + CN_PAIR_UNENC_HOLD_MS - 1u));
    CN_ASSERT(!cn_pair_unenc_hold_ok(1000u, 1000u + CN_PAIR_UNENC_HOLD_MS));
    CN_ASSERT(cn_pair_unenc_hold_ok(0xFFFFFF00u, 0x00000100u));       /* clock wrap */
    CN_ASSERT(CN_PAIR_UNENC_HOLD_MS < 600000u);                         /* shorter than the pairing window */
}

const cn_test_case_t cn_suite_dlog[] = {
    { "dlog_random_memory_starts_empty_and_valid", dlog_random_memory_starts_empty_and_valid },
    { "dlog_entries_survive_a_reopen_in_order", dlog_entries_survive_a_reopen_in_order },
    { "dlog_is_bounded_and_counts_what_it_lost", dlog_is_bounded_and_counts_what_it_lost },
    { "dlog_corrupt_header_is_detected_never_trusted", dlog_corrupt_header_is_detected_never_trusted },
    { "dlog_event_names_are_total", dlog_event_names_are_total },
    { "pair_unauthenticated_hold_is_limited", pair_unauthenticated_hold_is_limited },
};
const size_t cn_suite_dlog_n = sizeof cn_suite_dlog / sizeof cn_suite_dlog[0];
