/* SPDX-License-Identifier: Apache-2.0 - host entry point (needs stdio) */
#ifdef CN_TEST_USE_STDIO
/* LOW-9: every test gets CN_TEST_TIMEOUT_S seconds (alarm). A hang (for example a mutated unbounded loop) is reported by
 * name and the run fails with exit code 3 instead of blocking for ever. */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#include "cn_test.h"

#ifndef CN_TEST_TIMEOUT_S
#define CN_TEST_TIMEOUT_S 20
#endif

int cn_test_run_all(const char *filter);

static void out(const char *s) { fputs(s, stdout); }

static const char *volatile g_current;

static void on_alarm(int sig)
{
    (void)sig;
    static const char m1[] = "TIMEOUT: test did not finish: ";
    static const char m2[] = "\n-- run aborted by the per-test timeout\n";
    const char *n = g_current != NULL ? g_current : "?";
    (void)!write(1, m1, sizeof m1 - 1u);
    (void)!write(1, n, strlen(n));
    (void)!write(1, m2, sizeof m2 - 1u);
    _exit(3);
}

static void arm(const char *name)
{
    fflush(stdout);                /* everything printed so far survives an abort by the alarm */
    g_current = name;
    (void)alarm(CN_TEST_TIMEOUT_S);
}

static void disarm(void)
{
    (void)alarm(0);
}

int main(int argc, char **argv)
{
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);
    cn_test_set_out(out);
    cn_test_set_watch(arm, disarm);
    return cn_test_run_all(argc > 1 ? argv[1] : NULL) == 0 ? 0 : 1;
}
#else
typedef int cn_iso_c_needs_one_declaration;
#endif
