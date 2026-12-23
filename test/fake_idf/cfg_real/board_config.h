/* SPDX-License-Identifier: Apache-2.0
 * HOST TEST STAND-IN for components/hal_esp32s3/include/board_config.h, used ONLY by the real-mode glue tests
 * (scripts/test_glue.sh). It shadows the real file on the host include path so that the real-mode code of hal_esp32s3.c
 * and main.c can be compiled and exercised WITHOUT touching the real-mode pin gate: it does not include
 * board_pins_check.h, carries no verification signature and is never on an ESP-IDF include path. The values are those
 * of the WICAN_S3_V300 profile (UNVERIFIED pins; nothing here says they are right). FAKE_BOARD_STBY_GPIO selects a test
 * variant with a standby pin (default -1 = none, like V300). */
#ifndef BOARD_CONFIG_H
#define BOARD_CONFIG_H
#include "sdkconfig.h"
#ifndef FAKE_BOARD_STBY_GPIO
#define FAKE_BOARD_STBY_GPIO (-1)
#endif
#define BOARD_PROFILE_NAME         "HOST-TEST stand-in (V300 values, unverified)"
#define BOARD_PINS_OWNER_ACCEPTED 0            /* host stand-in: verified-path build, like board_pins_check.h */
#define BOARD_PINS_STATUS          "HOST-TEST stand-in (not a device build)"
#define BOARD_CAN_TX_GPIO          6
#define BOARD_CAN_RX_GPIO          5
#define BOARD_CAN_STBY_GPIO        FAKE_BOARD_STBY_GPIO
#define BOARD_CAN_STBY_LEVEL       1
#define BOARD_V12_ADC_GPIO         7
#define BOARD_V12_ADC_CH_NUM       6
#define BOARD_V12_DIV_X1000        7250
#define BOARD_V12_OFFSET_MV        0
#define BOARD_LED_POWER_GPIO       (-1)
#define BOARD_LED_CONNECTED_GPIO   (-1)
#define BOARD_LED_ACTIVE_GPIO      (-1)
#define BOARD_BUTTON_GPIO          (-1)
#define BOARD_BUTTON_ACTIVE_LEVEL  0
#define BOARD_V12_DIV_ENABLE_GPIO  (-1)
#define BOARD_V12_DIV_ENABLE_LEVEL 1
#define BOARD_WAKE_GPIO            (-1)
#define BOARD_WAKE_LEVEL           0
#define BOARD_V12_ADC_UNIT         ADC_UNIT_1
#define BOARD_V12_ADC_CHANNEL      ((adc_channel_t)BOARD_V12_ADC_CH_NUM)
#define BOARD_CAN_BITRATE          CONFIG_CARNAV_CAN_BITRATE
#define BOARD_V12_SAMPLES          16
#define BOARD_V12_MAX_PIN_MV       3100u
#define BOARD_TIMER_WAKE_S         (4u * 3600u)
#define BOARD_LOG_RING_N           128u
#endif
