/* SPDX-License-Identifier: Apache-2.0
 * Helper of scripts/check_pins.sh: prints the signature of a pin tuple (MED-D).
 *   gcc -I<include dir> -D<pin macros> pins_sig_print.c            pins given by -D options (board_pins_sig.h only)
 *   gcc -I<fake sdkconfig dir> -I<include dir> -DUSE_BOARD_CONFIG   pins of a shipped profile (board_config.h) */
#include <stdio.h>

#ifdef USE_BOARD_CONFIG
#include "board_config.h"
#else
#include "board_pins_sig.h"
#endif

int main(void)
{
    printf("%lld\n", (long long)(BOARD_PINS_SIGNATURE));
    return 0;
}
