/* SPDX-License-Identifier: Apache-2.0 */
#include "cn_test.h"

#include <string.h>

static void (*g_out)(const char *s);
static int g_cur_failed;
static int g_cur_skipped;
static const char *g_cur_skip_reason;

void cn_test_set_out(void (*out)(const char *s)) { g_out = out; }

static void (*g_arm)(const char *name);
static void (*g_disarm)(void);
void cn_test_set_watch(void (*arm)(const char *name), void (*disarm)(void))
{
    g_arm = arm;
    g_disarm = disarm;
}

static void puts_(const char *s)
{
    if (g_out != NULL) {
        g_out(s);
    }
}

static void putl_(long v)
{
    char buf[24];
    size_t i = sizeof buf;
    unsigned long u = v < 0 ? (unsigned long)(-v) : (unsigned long)v;
    buf[--i] = '\0';
    do {
        buf[--i] = (char)('0' + (u % 10ul));
        u /= 10ul;
    } while (u != 0ul);
    if (v < 0) {
        buf[--i] = '-';
    }
    puts_(&buf[i]);
}

void cn_test_fail(const char *file, int line, const char *expr)
{
    g_cur_failed++;
    puts_("    ASSERT FAILED ");
    puts_(file);
    puts_(":");
    putl_(line);
    puts_(": ");
    puts_(expr);
    puts_("\n");
}

void cn_test_fail_eq(const char *file, int line, const char *ea, const char *eb, long a, long b)
{
    g_cur_failed++;
    puts_("    ASSERT_EQ FAILED ");
    puts_(file);
    puts_(":");
    putl_(line);
    puts_(": ");
    puts_(ea);
    puts_(" == ");
    puts_(eb);
    puts_("  (");
    putl_(a);
    puts_(" vs ");
    putl_(b);
    puts_(")\n");
}

void cn_test_skip(const char *reason)
{
    g_cur_skipped = 1;
    g_cur_skip_reason = reason;
}

int cn_test_run(const cn_test_case_t *const *suites, const size_t *counts, size_t n_suites, const char *filter)
{
    int run = 0, failed = 0, skipped = 0;
    for (size_t s = 0; s < n_suites; s++) {
        for (size_t i = 0; i < counts[s]; i++) {
            const cn_test_case_t *t = &suites[s][i];
            if (filter != NULL && strstr(t->name, filter) == NULL) {
                continue;
            }
            g_cur_failed = 0;
            g_cur_skipped = 0;
            if (g_arm != NULL) {
                g_arm(t->name);
            }
            t->fn();
            if (g_disarm != NULL) {
                g_disarm();
            }
            run++;
            if (g_cur_skipped) {
                skipped++;
                puts_("SKIP ");
                puts_(t->name);
                puts_("  (");
                puts_(g_cur_skip_reason);
                puts_(")\n");
            } else if (g_cur_failed != 0) {
                failed++;
                puts_("FAIL ");
                puts_(t->name);
                puts_("\n");
            } else {
                puts_("PASS ");
                puts_(t->name);
                puts_("\n");
            }
        }
    }
    puts_("-- ");
    putl_(run);
    puts_(" tests, ");
    putl_(failed);
    puts_(" failed, ");
    putl_(skipped);
    puts_(" skipped\n");
    return failed;
}
