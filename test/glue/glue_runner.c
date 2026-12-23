/* SPDX-License-Identifier: Apache-2.0
 * MED-A host glue tests: runner (per-test alarm, like the other host runners) and shared helpers. */
#define _POSIX_C_SOURCE 200809L
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>

#include "glue.h"

int glue_call(void (*fn)(void))
{
    jmp_buf jb;
    jmp_buf *prev = fk.jmp;
    fk.jmp = &jb;
    int r = setjmp(jb);
    if (r == 0) {
        fn();
    }
    fk.jmp = prev;
    return r;
}

const char *glue_gpio_offender(int tx_pin, int stby_pin)
{
    for (int i = 0; i < fake_ncalls; i++) {
        const char *c = fake_calls[i];
        if (strncmp(c, "gpio_", 5) != 0 || strcmp(c, "gpio_deep_sleep_hold_en") == 0) {
            continue;
        }
        const char *sp = strchr(c, ' ');
        if (sp == NULL) {
            return c;
        }
        int pin = atoi(sp + 1);
        if (pin != tx_pin && !(stby_pin >= 0 && pin == stby_pin)) {
            return c;
        }
    }
    return NULL;
}

static const char *volatile g_cur;

static void on_alarm(int s)
{
    (void)s;
    static const char m[] = "TIMEOUT in glue test: ";
    (void)!write(1, m, sizeof m - 1u);
    (void)!write(1, g_cur, strlen(g_cur));
    (void)!write(1, "\n", 1);
    _exit(3);
}

static void arm(const char *n)
{
    fflush(stdout);
    g_cur = n;
    (void)alarm(30);
}

static void disarm(void)
{
    (void)alarm(0);
}

static void out(const char *s)
{
    fputs(s, stdout);
}

int main(int argc, char **argv)
{
    const cn_test_case_t *suites[] = { glue_suite_hal, glue_suite_ble, glue_suite_main, glue_suite_ota };
    size_t counts[] = { glue_suite_hal_n, glue_suite_ble_n, glue_suite_main_n, glue_suite_ota_n };
    struct sigaction sa;
    memset(&sa, 0, sizeof sa);
    sa.sa_handler = on_alarm;
    sigaction(SIGALRM, &sa, NULL);
    cn_test_set_out(out);
    cn_test_set_watch(arm, disarm);
    return cn_test_run(suites, counts, 4, argc > 1 ? argv[1] : NULL) == 0 ? 0 : 1;
}
