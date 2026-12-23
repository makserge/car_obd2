/* SPDX-License-Identifier: Apache-2.0
 * MED-D: signature of the pin / calibration TUPLE of a board profile. A real-mode build is accepted only if the
 * signature recorded at verification time (BOARD_PINS_VERIFIED_SIGNATURE in board_config.h) equals the signature of the
 * values compiled in now, so editing any pin, level, divider ratio or offset after the bench verification stops the
 * build (board_pins_check.h) until PIN_VERIFICATION.md was repeated and the new value was recorded.
 *
 * Preprocessor-only arithmetic that is also valid C (long long literals, no casts), so the same macro is used in #if
 * and by `sh scripts/check_pins.sh --signature` to print the value to record. Optional pins that a map does not define
 * default to "not used" here AND in board_config.h, so both sides always agree. */
#ifndef BOARD_PINS_SIG_H
#define BOARD_PINS_SIG_H

#ifndef BOARD_CAN_STBY_LEVEL
#define BOARD_CAN_STBY_LEVEL       1
#endif
#ifndef BOARD_V12_DIV_X1000
#define BOARD_V12_DIV_X1000        0
#endif
#ifndef BOARD_V12_OFFSET_MV
#define BOARD_V12_OFFSET_MV        0
#endif
#ifndef BOARD_V12_DIV_ENABLE_GPIO
#define BOARD_V12_DIV_ENABLE_GPIO  (-1)
#endif
#ifndef BOARD_V12_DIV_ENABLE_LEVEL
#define BOARD_V12_DIV_ENABLE_LEVEL 1
#endif
#ifndef BOARD_LED_POWER_GPIO
#define BOARD_LED_POWER_GPIO       (-1)
#endif
#ifndef BOARD_LED_CONNECTED_GPIO
#define BOARD_LED_CONNECTED_GPIO   (-1)
#endif
#ifndef BOARD_LED_ACTIVE_GPIO
#define BOARD_LED_ACTIVE_GPIO      (-1)
#endif
#ifndef BOARD_BUTTON_GPIO
#define BOARD_BUTTON_GPIO          (-1)
#endif
#ifndef BOARD_BUTTON_ACTIVE_LEVEL
#define BOARD_BUTTON_ACTIVE_LEVEL  0
#endif
#ifndef BOARD_WAKE_GPIO
#define BOARD_WAKE_GPIO            (-1)
#endif
#ifndef BOARD_WAKE_LEVEL
#define BOARD_WAKE_LEVEL           0
#endif

/* h' = (h * 131 + v + 1000003) mod (2^31 - 1); every Sn uses the previous one exactly once (linear expansion) */
#define BPS_MIX(h, v) (((h) * 131LL + ((v) + 1000003LL)) % 2147483647LL)
#define BPS_S1  BPS_MIX(0LL,    BOARD_CAN_TX_GPIO)
#define BPS_S2  BPS_MIX(BPS_S1, BOARD_CAN_RX_GPIO)
#define BPS_S3  BPS_MIX(BPS_S2, BOARD_CAN_STBY_GPIO)
#define BPS_S4  BPS_MIX(BPS_S3, BOARD_CAN_STBY_LEVEL)
#define BPS_S5  BPS_MIX(BPS_S4, BOARD_V12_ADC_GPIO)
#define BPS_S6  BPS_MIX(BPS_S5, BOARD_V12_ADC_CH_NUM)
#define BPS_S7  BPS_MIX(BPS_S6, BOARD_V12_DIV_X1000)
#define BPS_S8  BPS_MIX(BPS_S7, BOARD_V12_OFFSET_MV)
#define BPS_S9  BPS_MIX(BPS_S8, BOARD_V12_DIV_ENABLE_GPIO)
#define BPS_S10 BPS_MIX(BPS_S9, BOARD_V12_DIV_ENABLE_LEVEL)
#define BPS_S11 BPS_MIX(BPS_S10, BOARD_LED_POWER_GPIO)
#define BPS_S12 BPS_MIX(BPS_S11, BOARD_LED_CONNECTED_GPIO)
#define BPS_S13 BPS_MIX(BPS_S12, BOARD_LED_ACTIVE_GPIO)
#define BPS_S14 BPS_MIX(BPS_S13, BOARD_BUTTON_GPIO)
#define BPS_S15 BPS_MIX(BPS_S14, BOARD_BUTTON_ACTIVE_LEVEL)
#define BPS_S16 BPS_MIX(BPS_S15, BOARD_WAKE_GPIO)
#define BOARD_PINS_SIGNATURE BPS_MIX(BPS_S16, BOARD_WAKE_LEVEL)

#endif
