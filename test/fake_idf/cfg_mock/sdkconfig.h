/* SPDX-License-Identifier: Apache-2.0
 * Host glue tests, MOCK configuration (the shipped default: CARNAV_MOCK_CAN=y). Uses the REAL board_config.h. */
#include "../cfg_common.h"
#define CONFIG_CARNAV_MOCK_CAN 1
#define CONFIG_CARNAV_MOCK_SCENARIO 2
#define CONFIG_CARNAV_MOCK_SLEEP_REBOOT 1
