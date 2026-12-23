/* SPDX-License-Identifier: Apache-2.0
 * LOW-4 (hardware RX FIFO overruns are counted) and LOW-8 (log once helper). Pure logic of cn_hal_pure.h. */
#include "cn_hal_pure.h"
#include "cn_test.h"

static void hwovr_counts_rising_edges_only(void)
{
    cn_hwovr_t o;
    cn_hwovr_init(&o);
    CN_ASSERT(!cn_hwovr_observe(&o, false));
    CN_ASSERT_EQ(cn_hwovr_count(&o), 0);
    CN_ASSERT(cn_hwovr_observe(&o, true));                   /* a burst with a lost frame: the bit is set ... */
    CN_ASSERT(!cn_hwovr_observe(&o, true));                  /* ... for several callbacks: still one episode */
    CN_ASSERT(!cn_hwovr_observe(&o, true));
    CN_ASSERT_EQ(cn_hwovr_count(&o), 1);
    CN_ASSERT(!cn_hwovr_observe(&o, false));                 /* the driver cleared it */
    CN_ASSERT(cn_hwovr_observe(&o, true));                   /* next episode */
    CN_ASSERT_EQ(cn_hwovr_count(&o), 2);
}

static void log_once_helper_fires_once(void)
{
    uint8_t flag = 0;
    CN_ASSERT(cn_once(&flag));
    CN_ASSERT(!cn_once(&flag));
    CN_ASSERT(!cn_once(&flag));
    flag = 0;                                                /* a power-on reset clears the RTC flag */
    CN_ASSERT(cn_once(&flag));
}

const cn_test_case_t cn_suite_hwovr[] = {
    { "hwovr_counts_rising_edges_only", hwovr_counts_rising_edges_only },
    { "log_once_helper_fires_once", log_once_helper_fires_once },
};
const size_t cn_suite_hwovr_n = sizeof cn_suite_hwovr / sizeof cn_suite_hwovr[0];
