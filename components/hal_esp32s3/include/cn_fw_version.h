/* SPDX-License-Identifier: Apache-2.0
 * Firmware identity: the ONE place for the version. CN_FW_VERSION_NUM is the monotonic OTA version (anti-rollback,
 * OTA_PROTOCOL.md 2.1); raise it by at least 1 for every image that may be installed over the air. It is written into the
 * image's fw-info record (hal_fw_info(), hal_esp32s3.c), from which tools/ota_sign.py takes the package header fields. */
#ifndef CN_FW_VERSION_H
#define CN_FW_VERSION_H

#define CN_FW_MAJOR 0
#define CN_FW_MINOR 3
#define CN_FW_PATCH 0
#define CN_FW_BUILD 3
#define CN_FW_VERSION_NUM 3u               /* monotonic: 1 = 0.1.0 (no OTA), 2 = 0.2.0 (first OTA-capable image), 3 = 0.3.0 (bench OTA test) */
/* 2026-12-09d: the string carries the release (shown in the boot log, /api/status "fw"); the BENCH image adds BENCH. The number above is unchanged. */
#include "sdkconfig.h"
#define CN_FW_VERSION_STR "0.3.0-10w"        /* 1..31 printable ASCII (the top-level CMakeLists reads the line-start define for PROJECT_VER: keep exactly one) */
#ifdef CONFIG_CARNAV_BENCH_USB_POWER
  #undef CN_FW_VERSION_STR
  #define CN_FW_VERSION_STR "0.3.0-10w-BENCH"
#endif

#endif
