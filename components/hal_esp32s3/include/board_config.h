/* SPDX-License-Identifier: Apache-2.0
 * THE ONE place for board facts. Every pin, ADC channel, divider value and polarity that depends on the hardware
 * lives in this file and nowhere else. To change a pin edit the profile block below and nothing else; wrong maps
 * stop the build (board_pins_check.h). A real-mode build is refused unless CARNAV_PINS_VERIFIED is set AND
 * BOARD_PINS_VERIFIED_SIGNATURE (next to the pins, per profile) equals the signature of the pin values (MED-D), and
 * always for WICAN_C3 (PIN_VERIFICATION.md).
 *
 * Hardware: WiCAN-style OBD-II adapter (plug, onboard buck, CAN transceiver, 12 V sense divider) built with an
 * ESP32-S3. Profiles (Kconfig "CarNav board profile"):
 *   WICAN_S3_V300  the owner board according to the supplied fork. DEFAULT. UNVERIFIED.
 *   WICAN_C3       legacy guess from the C3 board. Known-bad on an S3 clone. UNVERIFIED.
 *   WICAN_PRO_S3   Pro board facts, no 12 V pin known. UNVERIFIED. */
#ifndef BOARD_CONFIG_H
#define BOARD_CONFIG_H

#include "sdkconfig.h"

#if defined(CONFIG_CARNAV_BOARD_WICAN_S3_V300)
/* ---- Profile WICAN_S3_V300 -----------------------------------------------------------------------------------------
 * 2026-12-02: CAN TX/RX verified by real-world use, not the formal PIN_VERIFICATION.md bench procedure -- on the owner's
 * car, TX GPIO6 / RX GPIO5 carried hundreds of clean UDS round trips (SOC, odometer, range, DTC reads on 3 ECUs) at
 * 500 kbit/s with zero bus errors, and the decoded values matched the dashboard. See CORE_TX_PLAN.md / DTC_FINDINGS.md.
 * The V12 divider below (5.649 / 283 mV) IS independently confirmed on this exact physical board: TEST_REPORT_v2.md:64
 * records a 3-point fit (6.00/12.00/14.00 V) done on this hardware, PASS, residual at most 28 mV -- filed under the
 * "Pro S3" Kconfig profile label at the time (TEST_REPORT_v2.md:118-119), before the V300/PRO profile split existed;
 * same physical ADC/divider, not a different board, just an older profile name. Not a stale borrowed guess. */
#define BOARD_PROFILE_NAME         "WICAN_S3_V300 (CAN pins verified by use 2026-12-02; V12 divider confirmed, TEST_REPORT_v2.md:64)"
#define BOARD_CAN_TX_GPIO          6      /* transceiver TXD: verified (see above) */
#define BOARD_CAN_RX_GPIO          5      /* transceiver RXD: verified (see above) */
#define BOARD_CAN_STBY_GPIO        (-1)   /* NOT USED: this board has no standby pin the firmware may drive */
#define BOARD_CAN_STBY_LEVEL       1      /* only meaningful when a standby pin exists */
#define BOARD_V12_ADC_GPIO         7      /* 12 V sense divider output */
#define BOARD_V12_ADC_CH_NUM       6      /* ADC1 channel 6 = GPIO7 on the ESP32-S3 (checked against the GPIO) */
#define BOARD_V12_DIV_X1000        5649   /* divider ratio 5.6489 (rounded): 3-point calibration, TEST_REPORT_v2.md:64, residual <= 28 mV */
#define BOARD_V12_OFFSET_MV        283    /* offset: same calibration, TEST_REPORT_v2.md:64 */
#define BOARD_LED_POWER_GPIO       (-1)   /* LEDs disabled: GPIO43/44 are the console pins, nothing else known */
#define BOARD_LED_CONNECTED_GPIO   (-1)
#define BOARD_LED_ACTIVE_GPIO      (-1)
#define BOARD_BUTTON_GPIO          (-1)   /* no button */
#define BOARD_BUTTON_ACTIVE_LEVEL  0
/* MED-D: signature of the pin tuple above, recorded 2026-12-02 (sh scripts/check_pins.sh --signature V300). Editing any
 * pin, level, divider ratio or offset above without recomputing this stops the build again until it matches. */
#define BOARD_PINS_VERIFIED_SIGNATURE 0x5298ECE1
#elif defined(CONFIG_CARNAV_BOARD_WICAN_C3)
/* ---- Profile WICAN_C3 (legacy guess). GPIO3 is a strapping pin on the S3: waived for this profile only. ----------- */
#define BOARD_PROFILE_NAME         "WICAN_C3 (unverified, legacy)"
#define BOARD_PINCHECK_WAIVE_GPIO3_RX 1
#define BOARD_CAN_TX_GPIO          0
#define BOARD_CAN_RX_GPIO          3
#define BOARD_CAN_STBY_GPIO        6
#define BOARD_CAN_STBY_LEVEL       1      /* HIGH = standby */
#define BOARD_V12_ADC_GPIO         5
#define BOARD_V12_ADC_CH_NUM       4
#define BOARD_V12_DIV_X1000        7250
#define BOARD_V12_OFFSET_MV        0
#define BOARD_LED_POWER_GPIO       (-1)
#define BOARD_LED_CONNECTED_GPIO   (-1)
#define BOARD_LED_ACTIVE_GPIO      (-1)
#define BOARD_BUTTON_GPIO          (-1)
#define BOARD_BUTTON_ACTIVE_LEVEL  0
/* MED-D: signature of the pin tuple above, recorded when PIN_VERIFICATION.md passed on the bench. 0 = never verified: a real
 * build is refused. Print the value with: sh scripts/check_pins.sh --signature (see PIN_VERIFICATION.md). */
#define BOARD_PINS_VERIFIED_SIGNATURE 0
#elif defined(CONFIG_CARNAV_BOARD_WICAN_PRO_S3)
/* ---- Profile WICAN_PRO_S3. No 12 V sense pin is known: the build fails until it is set in menuconfig. ------------- */
#define BOARD_PROFILE_NAME         "WICAN_PRO_S3 (unverified)"
#define BOARD_CAN_TX_GPIO          2
#define BOARD_CAN_RX_GPIO          1
#define BOARD_CAN_STBY_GPIO        (-1)   /* clone (owner build): transceiver Rs tied to GND via 10 kohm = slope control, no standby pin */
#define BOARD_CAN_STBY_LEVEL       1      /* unused while STBY_GPIO is -1 */
#define BOARD_BUTTON_GPIO          (-1)   /* clone (owner build): no button */
#define BOARD_BUTTON_ACTIVE_LEVEL  0
/* MED-D: signature of the pin tuple above, recorded when PIN_VERIFICATION.md passed on the bench. 0 = never verified: a real
 * build is refused. Print the value with: sh scripts/check_pins.sh --signature (see PIN_VERIFICATION.md). */
#define BOARD_PINS_VERIFIED_SIGNATURE 0
#if defined(CONFIG_CARNAV_V12_ADC_CHANNEL) && (CONFIG_CARNAV_V12_ADC_CHANNEL >= 0)
#define BOARD_V12_ADC_CH_NUM       CONFIG_CARNAV_V12_ADC_CHANNEL
#define BOARD_V12_ADC_GPIO         (CONFIG_CARNAV_V12_ADC_CHANNEL + 1)
#else
#error "WICAN_PRO_S3: no 12 V sense ADC channel known. Set CARNAV_V12_ADC_CHANNEL (and the divider) from the schematic."
#endif
#define BOARD_V12_DIV_X1000        CONFIG_CARNAV_V12_DIV_X1000
#define BOARD_V12_OFFSET_MV        283    /* calibrated on the clone: 3 points 6/12/14 V, residual <= 28 mV */
#else
#error "select a CarNav board profile in menuconfig"
#endif

/* ---- pins shared by all profiles. They live ABOVE the check include so that board_pins_check.h cross-checks them
 * against TX/RX/STBY/ADC and includes them in the signature (MED-D). -1 = not used. ---------------------------------- */
#define BOARD_V12_DIV_ENABLE_GPIO  (-1)   /* optional switch powering the divider only while measuring. TBM */
#define BOARD_V12_DIV_ENABLE_LEVEL 1
/* Wake pin only for the transceiver-RXD wake option. TBM - waiting for schematic. */
#define BOARD_WAKE_GPIO            (-1)   /* RTC-capable pin, S3: GPIO0..21 */
#define BOARD_WAKE_LEVEL           0      /* RXD idles high (recessive); a dominant bit pulls it low */

#include "board_pins_check.h"

#define BOARD_V12_ADC_UNIT         ADC_UNIT_1
#define BOARD_V12_ADC_CHANNEL      ((adc_channel_t)BOARD_V12_ADC_CH_NUM)

#ifdef CONFIG_CARNAV_CAN_BITRATE
#define BOARD_CAN_BITRATE          CONFIG_CARNAV_CAN_BITRATE
#else
#define BOARD_CAN_BITRATE          500000 /* spec default, 500 kbit/s */
#endif

#define BOARD_V12_SAMPLES          16     /* averaged oneshot reads */
#define BOARD_V12_MAX_PIN_MV       3100u  /* DB_12 usable range; an at-the-limit reading is treated as a failure */


#define BOARD_TIMER_WAKE_S         (4u * 3600u)   /* spec 4.6: timer wake every 4 h for a V12 check (RXD wake option) */
#define BOARD_LOG_RING_N           128u

#endif
