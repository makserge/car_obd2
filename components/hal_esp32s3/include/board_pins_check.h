/* SPDX-License-Identifier: Apache-2.0
 * Compile-time sanity checks of a board pin map. Preprocessor only (no enums, no sizeof), so scripts/check_pins.sh can
 * feed it good and bad maps on the host and require that every bad map stops the build with a clear message.
 *
 * Inputs (plain integer literals, defined by board_config.h):
 *   BOARD_CAN_TX_GPIO, BOARD_CAN_RX_GPIO         CAN controller pins (GPIO numbers)
 *   BOARD_CAN_STBY_GPIO                          transceiver standby pin, -1 = the board has none (NOT USED)
 *   BOARD_V12_ADC_GPIO, BOARD_V12_ADC_CH_NUM     12 V sense pin and its ADC1 channel number
 *   BOARD_PINCHECK_WAIVE_GPIO3_RX                optional, legacy profile only: allow RX on GPIO3
 *   BOARD_V12_DIV_ENABLE_GPIO, BOARD_WAKE_GPIO,  optional pins (-1 = not used), cross-checked against all the others
 *   BOARD_LED_*_GPIO, BOARD_BUTTON_GPIO
 *   BOARD_PINS_VERIFIED_SIGNATURE                real mode only: must equal BOARD_PINS_SIGNATURE (board_pins_sig.h)
 * ESP32-S3 facts used: strapping pins are GPIO0, 3, 45 and 46; ADC1 is GPIO1..GPIO10 and ADC1 channel n is GPIO n+1;
 * GPIO22..GPIO25 do not exist and GPIO26..GPIO32 belong to the flash/PSRAM interface. */
#ifndef BOARD_PINS_CHECK_H
#define BOARD_PINS_CHECK_H

#include "board_pins_sig.h"

/* ---- real-mode gate (MED-D) --------------------------------------------------------------------------------------
 * 1. the flag CARNAV_PINS_VERIFIED must be set;
 * 2. the profile must not be WICAN_C3 (the code itself calls it known-bad on an S3 clone);
 * 3. the flag is BOUND TO THE VALUES: BOARD_PINS_VERIFIED_SIGNATURE (recorded in board_config.h next to the pins when the
 *    bench verification passed) must equal the signature of the pin tuple compiled in now. Editing any pin, level,
 *    divider ratio or offset afterwards changes the signature and stops the build until the verification is repeated.
 * Mock builds never touch a CAN pin and are not subject to the gate. */
#if !defined(CONFIG_CARNAV_MOCK_CAN) && !defined(CONFIG_CARNAV_PINS_VERIFIED) && !defined(CONFIG_CARNAV_PINS_OWNER_ACCEPTED)
#error "pins not verified against the schematic: set CARNAV_PINS_VERIFIED after the bench test (see PIN_VERIFICATION.md)"
#endif
#if defined(CONFIG_CARNAV_PINS_OWNER_ACCEPTED) && defined(CONFIG_CARNAV_PINS_VERIFIED)
#error "set CARNAV_PINS_VERIFIED (bench) or CARNAV_PINS_OWNER_ACCEPTED (owner), not both"
#endif
/* status shown in the boot banner; the OTA window is never opened in the owner-accepted mode */
#if defined(CONFIG_CARNAV_MOCK_CAN)
#define BOARD_PINS_OWNER_ACCEPTED 0
#define BOARD_PINS_STATUS "MOCK (no CAN pins used)"
#elif defined(CONFIG_CARNAV_PINS_OWNER_ACCEPTED)
#define BOARD_PINS_OWNER_ACCEPTED 1
#define BOARD_PINS_STATUS "OWNER-ACCEPTED (unverified, listen-only, no OTA window)"
#else
#define BOARD_PINS_OWNER_ACCEPTED 0
#define BOARD_PINS_STATUS "VERIFIED"
#endif
#if !defined(CONFIG_CARNAV_MOCK_CAN) && defined(CONFIG_CARNAV_BOARD_WICAN_C3)
#error "WICAN_C3 profile is known-bad on an S3 board and is refused in real mode (see PIN_VERIFICATION.md)"
#endif

#if !defined(BOARD_CAN_TX_GPIO) || !defined(BOARD_CAN_RX_GPIO) || !defined(BOARD_CAN_STBY_GPIO) || \
    !defined(BOARD_V12_ADC_GPIO) || !defined(BOARD_V12_ADC_CH_NUM)
#error "board pin map incomplete: TX, RX, STBY (-1 = none), V12 ADC GPIO and channel must all be defined"
#endif

/* usable GPIO range */
#if (BOARD_CAN_TX_GPIO < 0) || (BOARD_CAN_TX_GPIO > 48) || (BOARD_CAN_TX_GPIO >= 22 && BOARD_CAN_TX_GPIO <= 32)
#error "CAN TX GPIO is not a usable ESP32-S3 pin (0..21 or 33..48; 22..32 do not exist or belong to flash/PSRAM)"
#endif
#if (BOARD_CAN_RX_GPIO < 0) || (BOARD_CAN_RX_GPIO > 48) || (BOARD_CAN_RX_GPIO >= 22 && BOARD_CAN_RX_GPIO <= 32)
#error "CAN RX GPIO is not a usable ESP32-S3 pin (0..21 or 33..48; 22..32 do not exist or belong to flash/PSRAM)"
#endif
#if (BOARD_CAN_STBY_GPIO < -1) || (BOARD_CAN_STBY_GPIO > 48) || (BOARD_CAN_STBY_GPIO >= 22 && BOARD_CAN_STBY_GPIO <= 32)
#error "CAN standby GPIO must be -1 (no standby pin) or a usable ESP32-S3 pin (0..21 or 33..48)"
#endif

/* all pins different */
#if BOARD_CAN_TX_GPIO == BOARD_CAN_RX_GPIO
#error "pin map error: CAN TX and CAN RX are the same GPIO"
#endif
#if BOARD_CAN_STBY_GPIO >= 0 && BOARD_CAN_STBY_GPIO == BOARD_CAN_TX_GPIO
#error "pin map error: standby pin equals CAN TX (driving standby would drive the bus)"
#endif
#if BOARD_CAN_STBY_GPIO >= 0 && BOARD_CAN_STBY_GPIO == BOARD_CAN_RX_GPIO
#error "pin map error: standby pin equals CAN RX"
#endif
#if BOARD_V12_ADC_GPIO == BOARD_CAN_TX_GPIO || BOARD_V12_ADC_GPIO == BOARD_CAN_RX_GPIO
#error "pin map error: 12 V sense ADC pin equals a CAN pin (the measurement would read the bus)"
#endif
#if BOARD_CAN_STBY_GPIO >= 0 && BOARD_V12_ADC_GPIO == BOARD_CAN_STBY_GPIO
#error "pin map error: 12 V sense ADC pin equals the standby pin"
#endif

/* strapping pins: GPIO0 (boot mode), GPIO3 (JTAG source), GPIO45 (VDD_SPI), GPIO46 (boot message / ROM print) */
#if BOARD_CAN_RX_GPIO == 0 || BOARD_CAN_RX_GPIO == 45 || BOARD_CAN_RX_GPIO == 46
#error "CAN RX must not be a strapping pin (GPIO0, 45, 46): the bus level at reset would decide the boot mode"
#endif
#if BOARD_CAN_RX_GPIO == 3 && !defined(BOARD_PINCHECK_WAIVE_GPIO3_RX)
#error "CAN RX must not be strapping pin GPIO3 (JTAG source)"
#endif
#if BOARD_CAN_STBY_GPIO == 0 || BOARD_CAN_STBY_GPIO == 3 || BOARD_CAN_STBY_GPIO == 45 || BOARD_CAN_STBY_GPIO == 46
#error "transceiver standby must not be a strapping pin (GPIO0, 3, 45, 46)"
#endif
#if BOARD_CAN_TX_GPIO == 45 || BOARD_CAN_TX_GPIO == 46
#error "CAN TX must not be GPIO45 or GPIO46 (strapping pins that must not be pulled by the transceiver at reset)"
#endif

/* ADC1 only (ADC2 is unusable while the radio runs): GPIO1..GPIO10, channel = GPIO - 1 */
#if BOARD_V12_ADC_GPIO < 1 || BOARD_V12_ADC_GPIO > 10
#error "12 V sense pin must be an ADC1 GPIO of the ESP32-S3 (GPIO1..GPIO10)"
#endif
#if BOARD_V12_ADC_CH_NUM != BOARD_V12_ADC_GPIO - 1
#error "12 V sense ADC channel does not match the GPIO (ESP32-S3: ADC1 channel n is GPIO n+1)"
#endif


/* ---- reserved pins (MED-D): never usable as TX, RX, standby, ADC, divider enable, wake, LED or button ---------------
 * GPIO43/44 = UART0 console (the ROM and bootloader print on GPIO43 at EVERY reset: TX there would put boot text on the
 * bus), GPIO19/20 = USB-Serial-JTAG PHY, GPIO33..37 = octal flash / PSRAM interface of N8R8-class modules. */
#define BPC_RESERVED(p) ((p) == 19 || (p) == 20 || (p) == 43 || (p) == 44 || ((p) >= 33 && (p) <= 37))
#define BPC_BADRANGE(p) ((p) < -1 || (p) > 48 || ((p) >= 22 && (p) <= 32))
#define BPC_SAME(a, b)  ((a) >= 0 && (a) == (b))

#if BPC_RESERVED(BOARD_CAN_TX_GPIO) || BPC_RESERVED(BOARD_CAN_RX_GPIO) || BPC_RESERVED(BOARD_CAN_STBY_GPIO) || \
    BPC_RESERVED(BOARD_V12_ADC_GPIO) || BPC_RESERVED(BOARD_V12_DIV_ENABLE_GPIO) || BPC_RESERVED(BOARD_WAKE_GPIO) || \
    BPC_RESERVED(BOARD_LED_POWER_GPIO) || BPC_RESERVED(BOARD_LED_CONNECTED_GPIO) || BPC_RESERVED(BOARD_LED_ACTIVE_GPIO) || \
    BPC_RESERVED(BOARD_BUTTON_GPIO)
#error "reserved pin used: GPIO19/20 (USB), GPIO43/44 (console UART0) and GPIO33..37 (octal flash/PSRAM) must not be used for TX, RX, standby, ADC, divider enable, wake, LED or button"
#endif

#if BPC_BADRANGE(BOARD_V12_DIV_ENABLE_GPIO) || BPC_BADRANGE(BOARD_WAKE_GPIO) || BPC_BADRANGE(BOARD_LED_POWER_GPIO) || \
    BPC_BADRANGE(BOARD_LED_CONNECTED_GPIO) || BPC_BADRANGE(BOARD_LED_ACTIVE_GPIO) || BPC_BADRANGE(BOARD_BUTTON_GPIO)
#error "optional pin (divider enable, wake, LED, button) must be -1 (not used) or a usable ESP32-S3 pin (0..21 or 33..48)"
#endif

/* ---- cross-checks of the optional pins ---- */
#if BPC_SAME(BOARD_V12_DIV_ENABLE_GPIO, BOARD_CAN_TX_GPIO) || BPC_SAME(BOARD_V12_DIV_ENABLE_GPIO, BOARD_CAN_RX_GPIO) || \
    BPC_SAME(BOARD_V12_DIV_ENABLE_GPIO, BOARD_CAN_STBY_GPIO) || BPC_SAME(BOARD_V12_DIV_ENABLE_GPIO, BOARD_V12_ADC_GPIO) || \
    BPC_SAME(BOARD_V12_DIV_ENABLE_GPIO, BOARD_LED_POWER_GPIO) || BPC_SAME(BOARD_V12_DIV_ENABLE_GPIO, BOARD_LED_CONNECTED_GPIO) || \
    BPC_SAME(BOARD_V12_DIV_ENABLE_GPIO, BOARD_LED_ACTIVE_GPIO) || BPC_SAME(BOARD_V12_DIV_ENABLE_GPIO, BOARD_BUTTON_GPIO) || \
    BPC_SAME(BOARD_V12_DIV_ENABLE_GPIO, BOARD_WAKE_GPIO)
#error "pin map error: divider-enable pin collides with another board pin (it is an OUTPUT driven by the firmware)"
#endif
#if BOARD_V12_DIV_ENABLE_GPIO == 0 || BOARD_V12_DIV_ENABLE_GPIO == 3 || BOARD_V12_DIV_ENABLE_GPIO == 45 || BOARD_V12_DIV_ENABLE_GPIO == 46
#error "divider enable must not be a strapping pin (GPIO0, 3, 45, 46)"
#endif

#if BPC_SAME(BOARD_LED_POWER_GPIO, BOARD_CAN_TX_GPIO) || BPC_SAME(BOARD_LED_POWER_GPIO, BOARD_CAN_RX_GPIO) || \
    BPC_SAME(BOARD_LED_POWER_GPIO, BOARD_CAN_STBY_GPIO) || BPC_SAME(BOARD_LED_POWER_GPIO, BOARD_V12_ADC_GPIO) || \
    BPC_SAME(BOARD_LED_POWER_GPIO, BOARD_BUTTON_GPIO) || BPC_SAME(BOARD_LED_POWER_GPIO, BOARD_WAKE_GPIO) || \
    BPC_SAME(BOARD_LED_POWER_GPIO, BOARD_LED_CONNECTED_GPIO) || BPC_SAME(BOARD_LED_POWER_GPIO, BOARD_LED_ACTIVE_GPIO) || \
    BPC_SAME(BOARD_LED_CONNECTED_GPIO, BOARD_CAN_TX_GPIO) || BPC_SAME(BOARD_LED_CONNECTED_GPIO, BOARD_CAN_RX_GPIO) || \
    BPC_SAME(BOARD_LED_CONNECTED_GPIO, BOARD_CAN_STBY_GPIO) || BPC_SAME(BOARD_LED_CONNECTED_GPIO, BOARD_V12_ADC_GPIO) || \
    BPC_SAME(BOARD_LED_CONNECTED_GPIO, BOARD_BUTTON_GPIO) || BPC_SAME(BOARD_LED_CONNECTED_GPIO, BOARD_WAKE_GPIO) || \
    BPC_SAME(BOARD_LED_CONNECTED_GPIO, BOARD_LED_ACTIVE_GPIO) || \
    BPC_SAME(BOARD_LED_ACTIVE_GPIO, BOARD_CAN_TX_GPIO) || BPC_SAME(BOARD_LED_ACTIVE_GPIO, BOARD_CAN_RX_GPIO) || \
    BPC_SAME(BOARD_LED_ACTIVE_GPIO, BOARD_CAN_STBY_GPIO) || BPC_SAME(BOARD_LED_ACTIVE_GPIO, BOARD_V12_ADC_GPIO) || \
    BPC_SAME(BOARD_LED_ACTIVE_GPIO, BOARD_BUTTON_GPIO) || BPC_SAME(BOARD_LED_ACTIVE_GPIO, BOARD_WAKE_GPIO)
#error "pin map error: an LED pin collides with another board pin"
#endif

#if BPC_SAME(BOARD_BUTTON_GPIO, BOARD_CAN_TX_GPIO) || BPC_SAME(BOARD_BUTTON_GPIO, BOARD_CAN_RX_GPIO) || \
    BPC_SAME(BOARD_BUTTON_GPIO, BOARD_CAN_STBY_GPIO) || BPC_SAME(BOARD_BUTTON_GPIO, BOARD_V12_ADC_GPIO) || \
    BPC_SAME(BOARD_BUTTON_GPIO, BOARD_WAKE_GPIO)
#error "pin map error: the button pin collides with another board pin"
#endif

/* the wake pin is the transceiver RXD line of the RXD wake option, so it MAY equal RX; it must not be an output or the ADC */
#if BPC_SAME(BOARD_WAKE_GPIO, BOARD_CAN_TX_GPIO) || BPC_SAME(BOARD_WAKE_GPIO, BOARD_CAN_STBY_GPIO) || \
    BPC_SAME(BOARD_WAKE_GPIO, BOARD_V12_ADC_GPIO)
#error "pin map error: the wake pin collides with TX, standby or the ADC pin (it may equal RX only)"
#endif
#if BOARD_WAKE_GPIO > 21
#error "wake pin must be an RTC-capable GPIO (ESP32-S3: GPIO0..21)"
#endif

/* ---- the verified signature (MED-D): last, so that structural errors above are reported first ---- */
#if !defined(CONFIG_CARNAV_MOCK_CAN) && !defined(CONFIG_CARNAV_PINS_OWNER_ACCEPTED) && (!defined(BOARD_PINS_VERIFIED_SIGNATURE) || (BOARD_PINS_VERIFIED_SIGNATURE) != BOARD_PINS_SIGNATURE)
#error "pin values differ from the verified ones (or were never verified): BOARD_PINS_VERIFIED_SIGNATURE in board_config.h must equal BOARD_PINS_SIGNATURE. Repeat PIN_VERIFICATION.md, then record the value printed by 'sh scripts/check_pins.sh --signature'"
#endif

#endif
