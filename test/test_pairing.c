/* SPDX-License-Identifier: Apache-2.0
 * HIGH-3: automatic pairing policy (cn_pairing.h): window after power-on while unbonded, first bond wins, three power
 * cycles to re-pair. Pure logic, no NimBLE. */
#include "cn_pairing.h"
#include "cn_test.h"

#define WIN (10u * 60u * 1000u)

static void pair_window_opens_after_power_on_without_bond_for_10_minutes(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, false, false, 1000u, WIN);
    CN_ASSERT(cn_pair_window_open(&p, 1000u));
    CN_ASSERT(cn_pair_may_pair(&p, 1000u + WIN - 1u));
    CN_ASSERT(!cn_pair_window_open(&p, 1000u + WIN));        /* closes at exactly 10 min */
    CN_ASSERT(!cn_pair_may_pair(&p, 1000u + WIN + 5000u));
}

static void pair_window_handles_the_32_bit_clock_wrap(void)
{
    cn_pair_t p;
    uint32_t t0 = 0xFFFFFFFFu - 1000u;
    cn_pair_init(&p, true, false, false, t0, WIN);
    CN_ASSERT(cn_pair_window_open(&p, t0 + 5000u));          /* wrapped past 0 */
    CN_ASSERT(!cn_pair_window_open(&p, t0 + WIN));
}

static void pair_window_never_opens_for_other_reset_causes(void)
{
    cn_pair_t p;
    cn_pair_init(&p, false, false, false, 0u, WIN);          /* deep-sleep wake, watchdog, brownout, software reset */
    CN_ASSERT(!cn_pair_window_open(&p, 0u));
    CN_ASSERT(!cn_pair_may_pair(&p, 10u));
}

static void pair_window_never_opens_by_itself_with_a_bond(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, true, false, 0u, WIN);
    CN_ASSERT(!cn_pair_window_open(&p, 0u));
    CN_ASSERT(!cn_pair_may_pair(&p, 100u));
    CN_ASSERT(p.bonded);
}

static void pair_first_bond_wins_and_closes_the_window_at_once(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, false, false, 0u, WIN);
    CN_ASSERT(cn_pair_may_pair(&p, 10u));
    cn_pair_on_bonded(&p);                                   /* first phone completed LESC pairing */
    CN_ASSERT(!cn_pair_window_open(&p, 11u));
    CN_ASSERT(!cn_pair_may_pair(&p, 12u));                   /* a second phone is refused although 10 min are not over */
    CN_ASSERT(p.bonded);
}

static void pair_failed_attempts_are_limited_per_window(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, false, false, 0u, WIN);
    for (unsigned i = 0; i < CN_PAIR_MAX_FAILS; i++) {
        CN_ASSERT(cn_pair_may_pair(&p, 10u));
        cn_pair_on_failure(&p);
    }
    CN_ASSERT(!cn_pair_may_pair(&p, 20u));
}

static void pair_bench_window_zero_never_opens(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, false, false, 0u, 0u);
    CN_ASSERT(!cn_pair_window_open(&p, 0u));
    cn_pair_init(&p, true, false, true, 0u, 0u);
    CN_ASSERT(!cn_pair_window_open(&p, 0u));
}

static void pair_deleting_the_bond_does_not_reopen_the_window(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, true, false, 0u, WIN);
    cn_pair_on_bond_deleted(&p);
    CN_ASSERT(!p.bonded);
    CN_ASSERT(!cn_pair_window_open(&p, 1u));                 /* only a power-on reset opens it */
}

/* ---- three power cycles within 60 s */
static void repair_third_power_on_reset_in_a_row_is_the_gesture(void)
{
    uint8_t stored = 0;
    cn_repair_boot_t r = cn_repair_on_boot(stored, true);
    CN_ASSERT(!r.repair);
    CN_ASSERT_EQ(r.new_count, 1);
    stored = r.new_count;
    r = cn_repair_on_boot(stored, true);
    CN_ASSERT(!r.repair);
    CN_ASSERT_EQ(r.new_count, 2);
    stored = r.new_count;
    r = cn_repair_on_boot(stored, true);
    CN_ASSERT(r.repair);
    CN_ASSERT_EQ(r.new_count, 0);                            /* consumed: the fourth boot starts over */
}

static void repair_other_resets_do_not_count_and_do_not_clear(void)
{
    cn_repair_boot_t r = cn_repair_on_boot(2, false);
    CN_ASSERT(!r.repair);
    CN_ASSERT_EQ(r.new_count, 2);
    r = cn_repair_on_boot(0, false);
    CN_ASSERT_EQ(r.new_count, 0);
    /* a corrupt counter value can not overflow into a gesture by wrapping */
    r = cn_repair_on_boot(255, true);
    CN_ASSERT(r.repair);
}

static void repair_counter_clears_after_60_s_of_uptime(void)
{
    CN_ASSERT(!cn_repair_should_clear(59999u, 2));
    CN_ASSERT(cn_repair_should_clear(60000u, 2));
    CN_ASSERT(!cn_repair_should_clear(120000u, 0));          /* nothing to write when already 0 */
}

/* LOW-5: a counter left over from an earlier plug-in is cleared before any deep sleep, whatever the uptime. Before:
 * only 60 s of uptime cleared it, so a 250 ms low-voltage sleep after a power-on reset kept it alive for days. */
static void repair_counter_clears_before_any_deep_sleep(void)
{
    CN_ASSERT(cn_repair_should_clear_ex(300u, 2, true));       /* slept 300 ms after the plug-in */
    CN_ASSERT(!cn_repair_should_clear_ex(300u, 2, false));     /* still running, gesture window open */
    CN_ASSERT(cn_repair_should_clear_ex(60000u, 2, false));
    CN_ASSERT(!cn_repair_should_clear_ex(300u, 0, true));      /* nothing to write */
}

/* MED-B: the store wipe decision. Before: the bonds were "deleted" with a NULL key (panic) and never re-counted. */
static void sync_wipe_is_needed_for_gesture_or_more_than_one_bond(void)
{
    CN_ASSERT(!cn_pair_sync_needs_clear(0, false));
    CN_ASSERT(!cn_pair_sync_needs_clear(1, false));
    CN_ASSERT(cn_pair_sync_needs_clear(2, false));
    CN_ASSERT(cn_pair_sync_needs_clear(1, true));
    CN_ASSERT(cn_pair_sync_needs_clear(0, true));
}

static void sync_successful_wipe_lets_the_gesture_open_the_window(void)
{
    cn_sync_result_t r = cn_pair_sync_result(true, true, 0, true);
    CN_ASSERT(!r.clear_failed && !r.has_bond && r.gesture);
    cn_pair_t p;
    cn_pair_init(&p, false, r.has_bond, r.gesture, 0u, WIN);
    CN_ASSERT(cn_pair_may_pair(&p, 5u));                       /* the new phone can pair */
    r = cn_pair_sync_result(false, true, 1, false);            /* ordinary boot with a bond: nothing changes */
    CN_ASSERT(!r.clear_failed && r.has_bond && !r.gesture);
}

static void sync_failed_or_incomplete_wipe_fails_closed(void)
{
    cn_sync_result_t r = cn_pair_sync_result(true, false, 0, true);      /* store reported an error */
    CN_ASSERT(r.clear_failed && r.has_bond && !r.gesture);
    r = cn_pair_sync_result(true, true, 1, true);                         /* rc ok but a bond is still counted */
    CN_ASSERT(r.clear_failed && r.has_bond && !r.gesture);
    cn_pair_t p;
    cn_pair_init(&p, true, r.has_bond, r.gesture, 0u, WIN);
    CN_ASSERT(!cn_pair_may_pair(&p, 5u));                                 /* no window, the old bond keeps working */
}

static void repair_gesture_deletes_the_bond_and_opens_the_window(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, true, true, 0u, WIN);             /* a bond existed, the gesture was made */
    CN_ASSERT(!p.bonded);                                    /* the caller deleted it */
    CN_ASSERT(cn_pair_may_pair(&p, 5u));
    cn_pair_on_bonded(&p);
    CN_ASSERT(!cn_pair_may_pair(&p, 6u));
}

static void passkey_is_six_digits(void)
{
    CN_ASSERT_EQ(cn_passkey_from_random(0u), 0);
    CN_ASSERT_EQ(cn_passkey_from_random(1000000u), 0);
    CN_ASSERT(cn_passkey_from_random(0xFFFFFFFFu) <= 999999u);
}

/* 2026-12-09: reopening resets the failure counter; orphan records; advertisement bytes */
static void pair_open_window_resets_the_failure_counter(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, false, false, 0u, WIN);
    for (unsigned i = 0; i < CN_PAIR_MAX_FAILS; i++) {
        cn_pair_on_failure(&p);
    }
    CN_ASSERT(!cn_pair_may_pair(&p, 10u));
    CN_ASSERT(cn_pair_open_window(&p, 20u, WIN));
    CN_ASSERT_EQ(p.fails, 0);
    CN_ASSERT(cn_pair_may_pair(&p, 30u));
    CN_ASSERT(cn_pair_window_open(&p, 20u + WIN - 1u));
    CN_ASSERT(!cn_pair_window_open(&p, 20u + WIN));
    cn_pair_on_bonded(&p);
    p.fails = 2;
    CN_ASSERT(!cn_pair_open_window(&p, 40u, WIN));            /* a bond: never */
    CN_ASSERT_EQ(p.fails, 2);
    cn_pair_on_bond_deleted(&p);
    CN_ASSERT(!cn_pair_open_window(&p, 40u, 0u));             /* zero length: never */
    CN_ASSERT_EQ(p.fails, 2);
}

static void pair_orphan_record_rule(void)
{
    CN_ASSERT(cn_pair_sync_orphan(0, 1));
    CN_ASSERT(cn_pair_sync_orphan(0, 3));
    CN_ASSERT(cn_pair_sync_orphan(0, -1));                     /* peer count unreadable while the bond count is 0: wipe */
    CN_ASSERT(!cn_pair_sync_orphan(0, 0));                     /* nothing there: no wipe, no flash wear */
    CN_ASSERT(!cn_pair_sync_orphan(1, 0));                     /* an owner bond is never wiped by this rule */
    CN_ASSERT(!cn_pair_sync_orphan(1, 1));
    CN_ASSERT(!cn_pair_sync_orphan(2, 3));
}

static void pair_advertisement_flags_and_layout(void)
{
    /* format 2 (2026-12-09d): high nibble 2, no legacy state byte */
    CN_ASSERT_EQ(cn_adv_flags(false, false, false, 0), 0x20);         /* silent / closed, no bond */
    CN_ASSERT_EQ(cn_adv_flags(false, true, false, 0), 0x22);          /* window open */
    CN_ASSERT_EQ(cn_adv_flags(false, true, false, CN_PAIR_MAX_FAILS - 1u), 0x22);
    CN_ASSERT_EQ(cn_adv_flags(false, true, false, CN_PAIR_MAX_FAILS), 0x26);   /* window open but blocked */
    CN_ASSERT_EQ(cn_adv_flags(true, false, false, 0), 0x21);          /* bonded */
    CN_ASSERT_EQ(cn_adv_flags(true, true, false, 5), 0x21);           /* a bond: window and blocked bits never set without a replace window */
    CN_ASSERT_EQ(cn_adv_flags(true, false, true, 0), 0x29);           /* bonded, replace window open */
    CN_ASSERT_EQ(cn_adv_flags(true, false, true, CN_PAIR_MAX_FAILS - 1u), 0x29);
    CN_ASSERT_EQ(cn_adv_flags(true, false, true, CN_PAIR_MAX_FAILS), 0x2D);   /* replace window blocked */
    CN_ASSERT_EQ(cn_adv_flags(false, false, true, 0), 0x20);          /* replace without a bond is nothing */
    uint8_t m[CN_ADV_MFG_LEN];
    cn_adv_mfg(m, true, false, false, 0, 7);
    CN_ASSERT(m[0] == 0xFF && m[1] == 0xFF && m[2] == 0x21 && m[3] == 7);
    cn_adv_mfg(m, false, true, false, 3, 255);
    CN_ASSERT(m[0] == 0xFF && m[1] == 0xFF && m[2] == 0x26 && m[3] == 255);
    cn_adv_mfg(m, true, false, true, 0, 9);
    CN_ASSERT(m[0] == 0xFF && m[1] == 0xFF && m[2] == 0x29 && m[3] == 9);
    CN_ASSERT_EQ(CN_ADV_MFG_LEN, 4);
    CN_ASSERT_EQ(CN_ADV_FORMAT, 2);
}

/* ---- 2026-12-09d: replace window (R2) ---- */
static void replace_refused_without_a_bond_opens_with_one(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, false, false, 0u, WIN);            /* no bond (normal window) */
    CN_ASSERT(!cn_pair_open_replace(&p, 10u, WIN));
    CN_ASSERT(!cn_pair_replace_active(&p, 10u));
    cn_pair_init(&p, true, true, false, 0u, WIN);             /* bond */
    CN_ASSERT(!cn_pair_replace_open(&p, 5u));                 /* never opens by itself */
    CN_ASSERT(!cn_pair_open_replace(&p, 10u, 0u));            /* zero length: trigger off */
    CN_ASSERT(cn_pair_open_replace(&p, 10u, 180000u));
    CN_ASSERT(cn_pair_replace_open(&p, 11u));
    CN_ASSERT(!cn_pair_window_open(&p, 11u));                 /* it is NOT the normal pairing window */
    CN_ASSERT(!cn_pair_may_pair(&p, 11u));
    CN_ASSERT(cn_pair_replace_open(&p, 10u + 180000u - 1u));
    CN_ASSERT_EQ(cn_pair_replace_left_ms(&p, 10u + 179000u), 1000);
    CN_ASSERT(!cn_pair_replace_open(&p, 10u + 180000u));      /* closes at exactly its end */
    CN_ASSERT(!cn_pair_replace_active(&p, 10u + 180000u));
    CN_ASSERT_EQ(cn_pair_replace_left_ms(&p, 10u + 180000u), 0);
    CN_ASSERT(p.bonded);                                      /* the bond and the accept list stay */
}

static void replace_window_handles_the_32_bit_clock_wrap_and_never_shortens(void)
{
    cn_pair_t p;
    uint32_t t0 = 0xFFFFFFFFu - 1000u;
    cn_pair_init(&p, true, true, false, t0, WIN);
    CN_ASSERT(cn_pair_open_replace(&p, t0, WIN));
    CN_ASSERT(cn_pair_replace_open(&p, t0 + 5000u));
    CN_ASSERT(cn_pair_open_replace(&p, t0 + 100u, 180000u));  /* a wake trigger inside the 10 min power-on window */
    CN_ASSERT(cn_pair_replace_open(&p, t0 + 190000u));        /* still open: the longer end stays */
    CN_ASSERT(!cn_pair_replace_open(&p, t0 + WIN));
    cn_pair_init(&p, false, true, false, 0u, WIN);
    CN_ASSERT(cn_pair_open_replace(&p, 0u, 180000u));
    CN_ASSERT(cn_pair_open_replace(&p, 100000u, WIN));        /* a longer one extends */
    CN_ASSERT(cn_pair_replace_open(&p, 400000u));
    CN_ASSERT(cn_pair_open_replace(&p, 500000u, 180000u));    /* a shorter one does not shorten: the window opened at 100000 ends at 700000 */
    CN_ASSERT(cn_pair_replace_open(&p, 690000u));
    CN_ASSERT(!cn_pair_replace_open(&p, 700000u));
}

static void replace_closes_on_owner_secure_replacement_and_three_failures(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, true, false, 0u, WIN);
    CN_ASSERT(cn_pair_open_replace(&p, 0u, WIN));
    cn_pair_on_owner_secure(&p);                              /* the owner connected: nobody to replace */
    CN_ASSERT(!cn_pair_replace_open(&p, 10u) && p.bonded);
    CN_ASSERT(cn_pair_open_replace(&p, 20u, WIN));
    cn_pair_on_replaced(&p);                                  /* a replacement finished */
    CN_ASSERT(!cn_pair_replace_open(&p, 30u) && p.bonded && !p.open && p.fails == 0);
    CN_ASSERT(cn_pair_open_replace(&p, 40u, WIN));
    for (unsigned i = 0; i < CN_PAIR_MAX_FAILS; i++) {
        CN_ASSERT(cn_pair_replace_open(&p, 50u));
        cn_pair_on_failure(&p);                               /* fails is shared with the normal window */
    }
    CN_ASSERT(!cn_pair_replace_open(&p, 60u));                /* blocked ... */
    CN_ASSERT(cn_pair_replace_active(&p, 60u));               /* ... but the window still exists (the advertisement says blocked) */
    CN_ASSERT_EQ(cn_adv_flags(p.bonded, false, cn_pair_replace_active(&p, 60u), p.fails), 0x2D);
    CN_ASSERT(p.bonded);                                      /* the bond and the accept list stay */
    CN_ASSERT(cn_pair_open_replace(&p, 70u, 180000u));        /* the next trigger gives a fresh counter */
    CN_ASSERT_EQ(p.fails, 0);
    CN_ASSERT(cn_pair_replace_open(&p, 80u));
    /* a deleted bond ends the replace window; a power-on window then follows only from a reset */
    cn_pair_on_bond_deleted(&p);
    CN_ASSERT(!cn_pair_replace_active(&p, 90u) && !p.bonded);
    CN_ASSERT(!cn_pair_open_replace(&p, 90u, WIN));
}

static void replace_same_identity_turns_into_a_normal_window_with_the_remaining_time(void)
{
    cn_pair_t p;
    cn_pair_init(&p, true, true, false, 0u, WIN);
    CN_ASSERT(!cn_pair_replace_to_window(&p, 5u));            /* no replace window: nothing */
    CN_ASSERT(cn_pair_open_replace(&p, 1000u, 180000u));
    cn_pair_on_failure(&p);
    CN_ASSERT(cn_pair_replace_to_window(&p, 61000u));
    CN_ASSERT(!p.bonded && p.open && !p.replace && p.fails == 0);
    CN_ASSERT(cn_pair_may_pair(&p, 61001u));
    CN_ASSERT(cn_pair_window_open(&p, 1000u + 180000u - 1u));
    CN_ASSERT(!cn_pair_window_open(&p, 1000u + 180000u));     /* the remaining time, not a fresh 10 min */
    cn_pair_on_bonded(&p);                                    /* first bond wins again */
    CN_ASSERT(p.bonded && !p.open && !p.replace);
    /* expired replace window: nothing to convert */
    CN_ASSERT(cn_pair_open_replace(&p, 0u, 1000u));
    CN_ASSERT(!cn_pair_replace_to_window(&p, 1000u));
}

static void replace_wake_edge_rule_and_the_multi_bond_rule(void)
{
    CN_ASSERT(cn_replace_wake_edge(0, 2));                    /* unknown -> awake */
    CN_ASSERT(cn_replace_wake_edge(1, 3));                    /* asleep -> awake (driving / charging ...) */
    CN_ASSERT(!cn_replace_wake_edge(2, 3));                   /* awake -> awake: no new wake */
    CN_ASSERT(!cn_replace_wake_edge(3, 1));                   /* falling asleep */
    CN_ASSERT(!cn_replace_wake_edge(0, 1));
    CN_ASSERT(!cn_replace_wake_edge(1, 0));
    CN_ASSERT(!cn_replace_wake_edge(1, 200));                 /* garbage never opens a window */
    CN_ASSERT(!cn_replace_wake_edge(0, 6));                   /* "going to sleep" is not a wake */
    CN_ASSERT(cn_pair_multi_keep_owner(true, true));
    CN_ASSERT(!cn_pair_multi_keep_owner(true, false));        /* owner not in the store: wipe all */
    CN_ASSERT(!cn_pair_multi_keep_owner(false, true));        /* owner unknown (power loss between the two writes): wipe all */
    CN_ASSERT(!cn_pair_multi_keep_owner(false, false));
}

const cn_test_case_t cn_suite_pairing[] = {
    { "replace_refused_without_a_bond_opens_with_one", replace_refused_without_a_bond_opens_with_one },
    { "replace_window_handles_the_32_bit_clock_wrap_and_never_shortens", replace_window_handles_the_32_bit_clock_wrap_and_never_shortens },
    { "replace_closes_on_owner_secure_replacement_and_three_failures", replace_closes_on_owner_secure_replacement_and_three_failures },
    { "replace_same_identity_turns_into_a_normal_window_with_the_remaining_time", replace_same_identity_turns_into_a_normal_window_with_the_remaining_time },
    { "replace_wake_edge_rule_and_the_multi_bond_rule", replace_wake_edge_rule_and_the_multi_bond_rule },
    { "pair_window_opens_after_power_on_without_bond_for_10_minutes", pair_window_opens_after_power_on_without_bond_for_10_minutes },
    { "pair_window_handles_the_32_bit_clock_wrap", pair_window_handles_the_32_bit_clock_wrap },
    { "pair_window_never_opens_for_other_reset_causes", pair_window_never_opens_for_other_reset_causes },
    { "pair_window_never_opens_by_itself_with_a_bond", pair_window_never_opens_by_itself_with_a_bond },
    { "pair_first_bond_wins_and_closes_the_window_at_once", pair_first_bond_wins_and_closes_the_window_at_once },
    { "pair_failed_attempts_are_limited_per_window", pair_failed_attempts_are_limited_per_window },
    { "pair_bench_window_zero_never_opens", pair_bench_window_zero_never_opens },
    { "pair_deleting_the_bond_does_not_reopen_the_window", pair_deleting_the_bond_does_not_reopen_the_window },
    { "repair_third_power_on_reset_in_a_row_is_the_gesture", repair_third_power_on_reset_in_a_row_is_the_gesture },
    { "repair_other_resets_do_not_count_and_do_not_clear", repair_other_resets_do_not_count_and_do_not_clear },
    { "repair_counter_clears_after_60_s_of_uptime", repair_counter_clears_after_60_s_of_uptime },
    { "repair_counter_clears_before_any_deep_sleep", repair_counter_clears_before_any_deep_sleep },
    { "sync_wipe_is_needed_for_gesture_or_more_than_one_bond", sync_wipe_is_needed_for_gesture_or_more_than_one_bond },
    { "sync_successful_wipe_lets_the_gesture_open_the_window", sync_successful_wipe_lets_the_gesture_open_the_window },
    { "sync_failed_or_incomplete_wipe_fails_closed", sync_failed_or_incomplete_wipe_fails_closed },
    { "repair_gesture_deletes_the_bond_and_opens_the_window", repair_gesture_deletes_the_bond_and_opens_the_window },
    { "passkey_is_six_digits", passkey_is_six_digits },
    { "pair_open_window_resets_the_failure_counter", pair_open_window_resets_the_failure_counter },
    { "pair_orphan_record_rule", pair_orphan_record_rule },
    { "pair_advertisement_flags_and_layout", pair_advertisement_flags_and_layout },
};
const size_t cn_suite_pairing_n = sizeof cn_suite_pairing / sizeof cn_suite_pairing[0];
