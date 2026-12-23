/* SPDX-License-Identifier: Apache-2.0 */
#include "cn_test.h"

#define SUITE(name) extern const cn_test_case_t name[]; extern const size_t name##_n;
SUITE(cn_suite_isotp)
SUITE(cn_suite_gate)
SUITE(cn_suite_awake)
SUITE(cn_suite_fsm)
SUITE(cn_suite_inv)
SUITE(cn_suite_scn)
SUITE(cn_suite_review)
SUITE(cn_suite_med)
SUITE(cn_suite_hal_pure)
SUITE(cn_suite_pairing)
SUITE(cn_suite_backoff)
SUITE(cn_suite_hwovr)
SUITE(cn_suite_txdis)
SUITE(cn_suite_dlog)
SUITE(cn_suite_lock)

int cn_test_run_all(const char *filter);

int cn_test_run_all(const char *filter)
{
    const cn_test_case_t *suites[] = { cn_suite_isotp, cn_suite_gate, cn_suite_awake, cn_suite_fsm, cn_suite_inv, cn_suite_scn, cn_suite_review, cn_suite_med, cn_suite_hal_pure, cn_suite_pairing, cn_suite_backoff, cn_suite_hwovr, cn_suite_txdis, cn_suite_dlog, cn_suite_lock };
    size_t counts[] = { cn_suite_isotp_n, cn_suite_gate_n, cn_suite_awake_n, cn_suite_fsm_n, cn_suite_inv_n, cn_suite_scn_n, cn_suite_review_n, cn_suite_med_n, cn_suite_hal_pure_n, cn_suite_pairing_n, cn_suite_backoff_n, cn_suite_hwovr_n, cn_suite_txdis_n, cn_suite_dlog_n, cn_suite_lock_n };
    return cn_test_run(suites, counts, sizeof suites / sizeof suites[0], filter);
}
