#!/bin/sh
# BLK-1 / MED-D check: every wrong pin map must stop the build with a clear message, the shipped profiles must pass, and a
# real (non-mock) build must be refused while CARNAV_PINS_VERIFIED is off, for WICAN_C3, and whenever the pin VALUES differ
# from the signature recorded at verification (BOARD_PINS_VERIFIED_SIGNATURE). Host compiler only.
#   sh scripts/check_pins.sh                       run the checks
#   sh scripts/check_pins.sh --signature [V300|C3|PRO]   print the signature of a profile's current pin values (to record it
#                                                  in board_config.h after PIN_VERIFICATION.md passed)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
INC="$ROOT/components/hal_esp32s3/include"
CC=${CC:-gcc}
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_pins_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
fail=0

# sigof <defs...>: signature (decimal) of the pin tuple given by -D options, empty on error
sigof() {
    $CC -x c -I"$INC" "$@" "$ROOT/scripts/pins_sig_print.c" -o "$T/sig" 2>/dev/null && "$T/sig"
}
# sigprofile <incdir> <sdkconfig defines...>: signature of a shipped profile (compiled as a mock build so the gate is skipped)
sigprofile() {
    inc=$1; shift
    : > "$T/sdkconfig.h"
    for d in "$@" CONFIG_CARNAV_MOCK_CAN; do echo "#define $d" | sed "s/=/ /" >> "$T/sdkconfig.h"; done
    $CC -x c -DUSE_BOARD_CONFIG -I"$T" -I"$inc" "$ROOT/scripts/pins_sig_print.c" -o "$T/sigp" 2>"$T/sigp.err" && "$T/sigp"
}

if [ "$1" = "--signature" ]; then
    case "${2:-V300}" in
        V300) d="CONFIG_CARNAV_BOARD_WICAN_S3_V300" ;;
        C3)   d="CONFIG_CARNAV_BOARD_WICAN_C3" ;;
        PRO)  d="CONFIG_CARNAV_BOARD_WICAN_PRO_S3 CONFIG_CARNAV_V12_ADC_CHANNEL=${CARNAV_V12_ADC_CHANNEL:-3} CONFIG_CARNAV_V12_DIV_X1000=${CARNAV_V12_DIV_X1000:-7250}" ;;
        *) echo "unknown profile ${2}"; exit 2 ;;
    esac
    v=$(sigprofile "$INC" $d) || { cat "$T/sigp.err"; exit 1; }
    printf '#define BOARD_PINS_VERIFIED_SIGNATURE 0x%08X   /* signature of the current %s pin values */\n' "$v" "${2:-V300}"
    exit 0
fi

# pins <defs...>: compile board_pins_check.h with these -D options. A real-mode map gets the CORRECT signature appended
# unless the caller passes its own BOARD_PINS_VERIFIED_SIGNATURE (or builds a mock), so only the thing under test varies.
pins() {
    s=""
    case " $* " in
        *BOARD_PINS_VERIFIED_SIGNATURE*|*CONFIG_CARNAV_MOCK_CAN*) ;;
        *) v=$(sigof "$@") && s="-DBOARD_PINS_VERIFIED_SIGNATURE=$v" ;;
    esac
    printf '#include "board_pins_check.h"\n' | $CC -fsyntax-only -x c -I"$INC" "$@" $s - 2>"$T/err.txt"
}
GOOD="-DBOARD_CAN_TX_GPIO=6 -DBOARD_CAN_RX_GPIO=5 -DBOARD_CAN_STBY_GPIO=-1 -DBOARD_V12_ADC_GPIO=7 -DBOARD_V12_ADC_CH_NUM=6 -DCONFIG_CARNAV_PINS_VERIFIED"

expect_ok() {   # expect_ok <label> <defs...>
    label=$1; shift
    if ! pins "$@"; then echo "PINS FAIL: $label should have compiled"; cat "$T/err.txt"; fail=1; fi
}
expect_err() {  # expect_err <label> <pattern> <defs...>
    label=$1; pat=$2; shift 2
    if pins "$@"; then echo "PINS FAIL: $label should have stopped the build"; fail=1
    elif ! grep -q "$pat" "$T/err.txt"; then echo "PINS FAIL: $label failed for the wrong reason (wanted '$pat')"; cat "$T/err.txt"; fail=1; fi
}
# variant of GOOD with one value replaced
with() {        # with <MACRO> <value> [extra defs...]
    m=$1; v=$2; shift 2
    d=""
    for x in $GOOD; do case "$x" in -D$m=*) ;; *) d="$d $x";; esac; done
    echo "$d -D$m=$v $*"
}

expect_ok "good V300 map" $GOOD
expect_ok "map with a standby pin" $(with BOARD_CAN_STBY_GPIO 8)
expect_err "standby == TX" "standby pin equals CAN TX" $(with BOARD_CAN_STBY_GPIO 6)
expect_err "standby == RX" "standby pin equals CAN RX" $(with BOARD_CAN_STBY_GPIO 5)
expect_err "TX == RX" "TX and CAN RX are the same" $(with BOARD_CAN_RX_GPIO 6)
expect_err "ADC == TX" "equals a CAN pin" $(with BOARD_V12_ADC_GPIO 6 -DBOARD_V12_ADC_CH_NUM=5)
expect_err "ADC == RX" "equals a CAN pin" $(with BOARD_V12_ADC_GPIO 5 -DBOARD_V12_ADC_CH_NUM=4)
expect_err "ADC == standby" "equals the standby pin" $(with BOARD_CAN_STBY_GPIO 7)
expect_err "RX GPIO0" "strapping" $(with BOARD_CAN_RX_GPIO 0)
expect_err "RX GPIO3" "strapping pin GPIO3" $(with BOARD_CAN_RX_GPIO 3)
expect_ok  "RX GPIO3 waived (legacy profile only)" $(with BOARD_CAN_RX_GPIO 3 -DBOARD_PINCHECK_WAIVE_GPIO3_RX=1)
expect_err "RX GPIO45" "strapping" $(with BOARD_CAN_RX_GPIO 45)
expect_err "RX GPIO46" "strapping" $(with BOARD_CAN_RX_GPIO 46)
for s in 0 3 45 46; do expect_err "standby GPIO$s" "standby must not be a strapping" $(with BOARD_CAN_STBY_GPIO $s); done
expect_err "TX GPIO45" "TX must not be GPIO45" $(with BOARD_CAN_TX_GPIO 45)
expect_err "TX in the flash range" "not a usable" $(with BOARD_CAN_TX_GPIO 27)
expect_err "standby below -1" "must be -1" $(with BOARD_CAN_STBY_GPIO -2)
expect_err "ADC on GPIO11 (ADC2)" "ADC1 GPIO" $(with BOARD_V12_ADC_GPIO 11 -DBOARD_V12_ADC_CH_NUM=10)
expect_err "ADC on GPIO0" "ADC1 GPIO" $(with BOARD_V12_ADC_GPIO 0 -DBOARD_V12_ADC_CH_NUM=-1)
expect_err "ADC channel does not match the GPIO" "does not match" $(with BOARD_V12_ADC_CH_NUM 4)
expect_err "unverified real build" "pins not verified against the schematic" -DBOARD_CAN_TX_GPIO=6 -DBOARD_CAN_RX_GPIO=5 -DBOARD_CAN_STBY_GPIO=-1 -DBOARD_V12_ADC_GPIO=7 -DBOARD_V12_ADC_CH_NUM=6
expect_ok  "unverified MOCK build still works" -DCONFIG_CARNAV_MOCK_CAN -DBOARD_CAN_TX_GPIO=6 -DBOARD_CAN_RX_GPIO=5 -DBOARD_CAN_STBY_GPIO=-1 -DBOARD_V12_ADC_GPIO=7 -DBOARD_V12_ADC_CH_NUM=6
expect_err "incomplete map" "incomplete" -DCONFIG_CARNAV_PINS_VERIFIED -DBOARD_CAN_TX_GPIO=6 -DBOARD_CAN_RX_GPIO=5

# ---- MED-D: reserved pins, optional-pin cross-checks, value-bound verification ----
for p in 43 44 19 20 33 35 37; do
    expect_err "TX on reserved GPIO$p" "reserved pin" $(with BOARD_CAN_TX_GPIO $p)
    expect_err "RX on reserved GPIO$p" "reserved pin" $(with BOARD_CAN_RX_GPIO $p)
    expect_err "standby on reserved GPIO$p" "reserved pin" $(with BOARD_CAN_STBY_GPIO $p)
    expect_err "divider enable on reserved GPIO$p" "reserved pin" $(with BOARD_V12_DIV_ENABLE_GPIO $p)
    expect_err "wake on reserved GPIO$p" "reserved pin" $(with BOARD_WAKE_GPIO $p)
    expect_err "LED on reserved GPIO$p" "reserved pin" $(with BOARD_LED_POWER_GPIO $p)
    expect_err "button on reserved GPIO$p" "reserved pin" $(with BOARD_BUTTON_GPIO $p)
done
expect_ok  "TX on GPIO38 (next to the reserved range)" $(with BOARD_CAN_TX_GPIO 38)
expect_err "ADC on a reserved pin is impossible, ADC range message" "ADC1 GPIO" $(with BOARD_V12_ADC_GPIO 19 -DBOARD_V12_ADC_CH_NUM=18)
expect_ok  "divider enable on a free pin" $(with BOARD_V12_DIV_ENABLE_GPIO 8)
expect_err "divider enable == TX" "divider-enable pin collides" $(with BOARD_V12_DIV_ENABLE_GPIO 6)
expect_err "divider enable == RX" "divider-enable pin collides" $(with BOARD_V12_DIV_ENABLE_GPIO 5)
expect_err "divider enable == ADC" "divider-enable pin collides" $(with BOARD_V12_DIV_ENABLE_GPIO 7)
expect_err "divider enable == standby" "divider-enable pin collides" $(with BOARD_V12_DIV_ENABLE_GPIO 8 -DBOARD_CAN_STBY_GPIO=8)
expect_err "divider enable == LED" "divider-enable pin collides" $(with BOARD_V12_DIV_ENABLE_GPIO 8 -DBOARD_LED_ACTIVE_GPIO=8)
expect_err "divider enable == button" "divider-enable pin collides" $(with BOARD_V12_DIV_ENABLE_GPIO 8 -DBOARD_BUTTON_GPIO=8)
expect_err "divider enable == wake" "divider-enable pin collides" $(with BOARD_V12_DIV_ENABLE_GPIO 8 -DBOARD_WAKE_GPIO=8)
expect_err "divider enable on strapping GPIO0" "divider enable must not be a strapping" $(with BOARD_V12_DIV_ENABLE_GPIO 0)
expect_ok  "LED on a free pin" $(with BOARD_LED_POWER_GPIO 9)
expect_err "LED == TX" "LED pin collides" $(with BOARD_LED_ACTIVE_GPIO 6)
expect_err "LED == ADC" "LED pin collides" $(with BOARD_LED_CONNECTED_GPIO 7)
expect_err "LED == standby" "LED pin collides" $(with BOARD_LED_POWER_GPIO 8 -DBOARD_CAN_STBY_GPIO=8)
expect_err "two LEDs share a pin" "LED pin collides" $(with BOARD_LED_POWER_GPIO 9 -DBOARD_LED_ACTIVE_GPIO=9)
expect_err "LED == button" "LED pin collides" $(with BOARD_LED_POWER_GPIO 9 -DBOARD_BUTTON_GPIO=9)
expect_ok  "button on a free pin" $(with BOARD_BUTTON_GPIO 10)
expect_err "button == RX" "button pin collides" $(with BOARD_BUTTON_GPIO 5)
expect_err "button == ADC" "button pin collides" $(with BOARD_BUTTON_GPIO 7)
expect_err "button == standby" "button pin collides" $(with BOARD_BUTTON_GPIO 8 -DBOARD_CAN_STBY_GPIO=8)
expect_ok  "wake == RX is the RXD wake option" $(with BOARD_WAKE_GPIO 5)
expect_err "wake == TX" "wake pin collides" $(with BOARD_WAKE_GPIO 6)
expect_err "wake == ADC" "wake pin collides" $(with BOARD_WAKE_GPIO 7)
expect_err "wake == standby" "wake pin collides" $(with BOARD_WAKE_GPIO 8 -DBOARD_CAN_STBY_GPIO=8)
expect_err "wake not RTC capable" "RTC-capable" $(with BOARD_WAKE_GPIO 38)
expect_err "optional pin out of range" "optional pin" $(with BOARD_LED_POWER_GPIO 60)
expect_err "WICAN_C3 profile refused in real mode" "known-bad" $GOOD -DCONFIG_CARNAV_BOARD_WICAN_C3
expect_ok  "WICAN_C3 symbol in a MOCK build is fine" -DCONFIG_CARNAV_MOCK_CAN -DCONFIG_CARNAV_BOARD_WICAN_C3 -DBOARD_CAN_TX_GPIO=6 -DBOARD_CAN_RX_GPIO=5 -DBOARD_CAN_STBY_GPIO=-1 -DBOARD_V12_ADC_GPIO=7 -DBOARD_V12_ADC_CH_NUM=6
expect_err "flag set but signature never recorded (0)" "pin values differ" $GOOD -DBOARD_PINS_VERIFIED_SIGNATURE=0
expect_err "stale signature after a pin edit" "pin values differ" $(with BOARD_CAN_TX_GPIO 8 -DBOARD_PINS_VERIFIED_SIGNATURE=$(sigof $GOOD))
expect_err "stale signature after a divider edit" "pin values differ" $GOOD -DBOARD_V12_DIV_X1000=7300 -DBOARD_PINS_VERIFIED_SIGNATURE=$(sigof $GOOD)
expect_err "stale signature after adding a standby pin" "pin values differ" $(with BOARD_CAN_STBY_GPIO 8 -DBOARD_PINS_VERIFIED_SIGNATURE=$(sigof $GOOD))
expect_err "stale signature after a level change" "pin values differ" $GOOD -DBOARD_CAN_STBY_LEVEL=0 -DBOARD_PINS_VERIFIED_SIGNATURE=$(sigof $GOOD)
expect_ok  "matching signature" $GOOD -DBOARD_PINS_VERIFIED_SIGNATURE=$(sigof $GOOD)
sa=$(sigof $GOOD); sb=$(sigof $(with BOARD_CAN_TX_GPIO 8)); sc=$(sigof $GOOD -DBOARD_V12_DIV_ENABLE_GPIO=9)
if [ -z "$sa" ] || [ "$sa" = "$sb" ] || [ "$sa" = "$sc" ]; then echo "PINS FAIL: the signature does not depend on the pin values"; fail=1; fi

# the shipped profiles through board_config.h with a fake sdkconfig.h
profile() {     # profile <expect ok|err> <label> <pattern> <sdkconfig defines...>
    want=$1; label=$2; pat=$3; shift 3
    : > "$T/sdkconfig.h"
    for d in "$@"; do echo "#define $d" | sed "s/=/ /" >> "$T/sdkconfig.h"; done
    printf '#include "board_config.h"\n' | $CC -fsyntax-only -x c -I"$T" -I"${PINC:-$INC}" - 2>"$T/err.txt"
    rc=$?
    if [ "$want" = ok ] && [ $rc -ne 0 ]; then echo "PINS FAIL: profile $label should compile"; cat "$T/err.txt"; fail=1; fi
    if [ "$want" = err ]; then
        if [ $rc -eq 0 ]; then echo "PINS FAIL: profile $label should stop the build"; fail=1
        elif ! grep -q "$pat" "$T/err.txt"; then echo "PINS FAIL: profile $label failed for the wrong reason"; cat "$T/err.txt"; fail=1; fi
    fi
}
profile err "V300 real build, not verified" "pins not verified" CONFIG_CARNAV_BOARD_WICAN_S3_V300
profile ok  "V300 real build, flag set, recorded signature matches (recorded 2026-12-02, see board_config.h)" "" CONFIG_CARNAV_BOARD_WICAN_S3_V300 CONFIG_CARNAV_PINS_VERIFIED
profile err "WICAN_C3 real build even with the flag" "known-bad" CONFIG_CARNAV_BOARD_WICAN_C3 CONFIG_CARNAV_PINS_VERIFIED

# a scratch copy of the headers in which the owner "recorded" the V300 signature, as after a bench verification
mkdir -p "$T/inc_signed"; cp "$INC"/*.h "$T/inc_signed/"
sv=$(sigprofile "$INC" CONFIG_CARNAV_BOARD_WICAN_S3_V300)
if [ -z "$sv" ]; then echo "PINS FAIL: cannot compute the V300 signature"; cat "$T/sigp.err"; fail=1; else
    sed -i "s/^#define BOARD_PINS_VERIFIED_SIGNATURE 0\$/#define BOARD_PINS_VERIFIED_SIGNATURE $sv/" "$T/inc_signed/board_config.h"
    PINC="$T/inc_signed"
    profile ok  "V300 verified (signature recorded)" "" CONFIG_CARNAV_BOARD_WICAN_S3_V300 CONFIG_CARNAV_PINS_VERIFIED
    profile err "V300 recorded signature but the flag is off" "pins not verified" CONFIG_CARNAV_BOARD_WICAN_S3_V300
    profile err "C3 profile with a signed copy still refused" "known-bad" CONFIG_CARNAV_BOARD_WICAN_C3 CONFIG_CARNAV_PINS_VERIFIED
    sed -i 's/^\(#define BOARD_CAN_TX_GPIO *\)6\b/\18/' "$T/inc_signed/board_config.h"
    profile err "V300 TX edited after verification (stale signature)" "pin values differ" CONFIG_CARNAV_BOARD_WICAN_S3_V300 CONFIG_CARNAV_PINS_VERIFIED
    PINC=""
fi
profile ok  "V300 mock build, not verified" "" CONFIG_CARNAV_BOARD_WICAN_S3_V300 CONFIG_CARNAV_MOCK_CAN
profile ok  "legacy C3 (mock)" "" CONFIG_CARNAV_BOARD_WICAN_C3 CONFIG_CARNAV_MOCK_CAN
profile err "PRO_S3 without a 12 V channel" "no 12 V sense" CONFIG_CARNAV_BOARD_WICAN_PRO_S3 CONFIG_CARNAV_MOCK_CAN CONFIG_CARNAV_V12_ADC_CHANNEL=-1
profile err "PRO_S3 with a channel that collides with RX" "equals a CAN pin" CONFIG_CARNAV_BOARD_WICAN_PRO_S3 CONFIG_CARNAV_MOCK_CAN CONFIG_CARNAV_V12_ADC_CHANNEL=0 CONFIG_CARNAV_V12_DIV_X1000=7250
profile ok  "PRO_S3 with channel 3" "" CONFIG_CARNAV_BOARD_WICAN_PRO_S3 CONFIG_CARNAV_MOCK_CAN CONFIG_CARNAV_V12_ADC_CHANNEL=3 CONFIG_CARNAV_V12_DIV_X1000=7250
profile err "no profile selected" "select a CarNav board profile" CONFIG_CARNAV_MOCK_CAN

[ $fail -eq 0 ] && echo "pin map checks ok (bad maps stop the build, shipped profiles pass, real mode needs the flag AND the matching value signature, WICAN_C3 refused)"
exit $fail
