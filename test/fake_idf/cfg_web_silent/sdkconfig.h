/* SPDX-License-Identifier: Apache-2.0
 * Host glue tests, WEB + SILENT BUS configuration (2026-12-09e): the car image as configured in build_car/sdkconfig
 * (CONFIG_CARNAV_SILENT_BUS_V12=y with the permanent web UI). In this build a permit alone is "the car is awake" (a web Start or an
 * anonymous Wi-Fi poll raises car_state), which is why the run-time replace-window trigger must not exist here (review 09d, B1). */
#include "../cfg_web/sdkconfig.h"
#define CONFIG_CARNAV_SILENT_BUS_V12 1
