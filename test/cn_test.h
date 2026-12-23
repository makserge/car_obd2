/* SPDX-License-Identifier: Apache-2.0
 * Tiny assert-based test harness. No external framework; output goes through a settable function
 * so it also builds without stdio. A failed assert marks the test failed and the test continues. */
#ifndef CN_TEST_H
#define CN_TEST_H

#include <stddef.h>
#include <stdint.h>

typedef void (*cn_test_fn)(void);
typedef struct {
    const char *name;
    cn_test_fn fn;
} cn_test_case_t;

void cn_test_set_out(void (*out)(const char *s));
/* LOW-9: optional per-test watchdog: arm(name) before each test, disarm() after it (the host runner uses alarm()) */
void cn_test_set_watch(void (*arm)(const char *name), void (*disarm)(void));
void cn_test_fail(const char *file, int line, const char *expr);
void cn_test_fail_eq(const char *file, int line, const char *ea, const char *eb, long a, long b);
void cn_test_skip(const char *reason);
/* runs the suites; filter: substring of the test name or NULL; returns number of failed tests */
int cn_test_run(const cn_test_case_t *const *suites, const size_t *counts, size_t n_suites, const char *filter);

#define CN_ASSERT(c) do { if (!(c)) { cn_test_fail(__FILE__, __LINE__, #c); } } while (0)
#define CN_ASSERT_EQ(a, b) do { long a_ = (long)(a); long b_ = (long)(b); \
    if (a_ != b_) { cn_test_fail_eq(__FILE__, __LINE__, #a, #b, a_, b_); } } while (0)
#define CN_SKIP(reason) do { cn_test_skip(reason); return; } while (0)

#endif
