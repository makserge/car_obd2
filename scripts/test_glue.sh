#!/bin/sh
# MED-A (round 3), the real fix: the production glue (components/hal_esp32s3/src/hal_esp32s3.c,
# components/ble_gatt/src/ble_gatt.c, main/main.c) is compiled on the HOST against thin recording fakes of the
# ESP-IDF / FreeRTOS / NimBLE API (test/fake_idf/) and exercised by behavioural tests (test/glue/) that assert on the
# recorded calls. Three builds:
#   mock       the shipped default (CARNAV_MOCK_CAN=y), real board_config.h
#   real       CARNAV_MOCK_CAN off, host stand-in board_config.h (V300 values, NO standby pin); the pin gate is not touched
#   real_stby  as real, with a standby pin (GPIO38) to exercise the standby code
# 2026-11-19: main/ota_glue.c (OTA task, esp_ota_* writer, self-test) is compiled in all three builds (test/glue/glue_ota.c).
# Also: INV-11 symbol check of the host-built ble_gatt object (no CAN-side symbol), which the old check had to skip.
# Usage: sh scripts/test_glue.sh [filter] [sanitize]
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 2
CC=${CC:-}
if [ -z "$CC" ]; then
    for c in gcc cc clang; do
        if command -v "$c" >/dev/null 2>&1; then CC=$c; break; fi
    done
fi
[ -n "$CC" ] || { echo "no host C compiler (gcc/cc/clang) found"; exit 2; }
mkdir -p build/glue
SAN=""
[ "$2" = "sanitize" ] && SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
# The glue is ESP-IDF code: it is held to the IDF warning set (-Wall -Wextra -Werror, plus -Wshadow), not to the core's
# -Wconversion. The core, codec and mock sources keep their own flags in the other test builds.
GFLAGS="-std=gnu11 -O1 -g -D_GNU_SOURCE -Wall -Wextra -Wshadow -Werror -Wno-unused-function $SAN -DCN_TEST_USE_STDIO"
CORE="components/safety_core/src/*.c components/mock_can/src/*.c components/cn_codec/src/*.c components/cn_ota/src/*.c"
COMMON_INC="-Itest/fake_idf/include -Icomponents/safety_core/include -Icomponents/mock_can/include \
 -Icomponents/hal_esp32s3/include -Icomponents/ble_gatt/include -Icomponents/cn_codec/include -Icomponents/cn_ota/include -Icomponents/cn_web/include -Imain -Itest -Itest/glue -DCN_OTA_VEC_DIR=\"$ROOT/test/ota/vectors\""
fail=0

build() {   # build <name> <cfgdir> <extra flags...>
    name=$1; cfg=$2; shift 2
    out=build/glue/glue_$name
    extra=""
    if [ "$cfg" = "cfg_mock" ]; then extra="main/poller.c test/glue/scn_blobs.S -Wa,-I$ROOT/protocol/scenarios"; fi
    # shellcheck disable=SC2086
    $CC $GFLAGS "$@" -Itest/fake_idf/$cfg $COMMON_INC \
        test/fake_idf/fake_idf.c test/glue/glue_hal.c test/glue/glue_ble.c test/glue/glue_main.c test/glue/glue_ota.c test/glue/glue_runner.c \
        test/cn_test.c $CORE $extra -o "$out" || { echo "GLUE BUILD FAILED: $name"; fail=1; return 1; }
    ./"$out" $FILTER || { echo "GLUE TESTS FAILED: $name"; fail=1; }
}

FILTER=$1
build mock cfg_mock
build real cfg_real
build real_stby cfg_real -DFAKE_BOARD_STBY_GPIO=38
build web cfg_web                    # 2026-12-09d: the car image's permanent web UI (owner switch wiring in main.c); main/ota_web.c is faked
build web_silent cfg_web_silent     # 2026-12-09e: the car image exactly (web + silent bus): a web poll must not open the replace window (review 09d B1)
build web_silent_nowake cfg_web_silent -DFAKE_REPLACE_WAKE_S=0   # 2026-12-09g: the car image as shipped in 09g: CARNAV_BLE_REPLACE_WAKE_S=0, the car-wake window is OFF (no rise opens anything)

# INV-11: the host-built BLE object must not reference anything on the CAN side
$CC $GFLAGS -c -Itest/fake_idf/cfg_mock $COMMON_INC components/ble_gatt/src/ble_gatt.c -o build/glue/ble_gatt.o || fail=1
if command -v nm >/dev/null 2>&1 && [ -f build/glue/ble_gatt.o ]; then
    if nm build/glue/ble_gatt.o | tr -d '\r' | grep -Ei " [TtUu] .*(can_tx|twai|cn_can_tx_gate|cn_gate_|cn_fsm_|cn_isotp|hal_)"; then
        echo "INV-11 FAIL: ble_gatt.o references the CAN side"; fail=1
    else
        echo "INV-11 symbol check of the host-built ble_gatt.o ok (no can_tx / twai / gate / fsm / isotp / hal symbol)"
    fi
fi
[ $fail -eq 0 ] && echo "glue tests ok (hal_esp32s3.c, ble_gatt.c, main.c host-compiled against test/fake_idf: mock, real, real_stby, web, web_silent, web_silent_nowake)"
exit $fail
