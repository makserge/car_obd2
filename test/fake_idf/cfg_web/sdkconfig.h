/* SPDX-License-Identifier: Apache-2.0
 * Host glue tests, WEB configuration (2026-12-09d): the REAL-mode configuration plus the permanent web UI of the car image
 * (CARNAV_WEB_UI + CARNAV_WEB_PERMANENT). main/ota_web.c itself is not compiled on the host: test/glue/glue_main.c fakes its API. */
#include "../cfg_real/sdkconfig.h"
#define CONFIG_CARNAV_WEB_UI 1
#define CONFIG_CARNAV_WEB_PERMANENT 1
#define CONFIG_CARNAV_WEB_PARK_HOLD_MIN 300
