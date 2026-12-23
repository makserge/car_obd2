#!/bin/sh
# Host test of components/cn_codec only: the binary is linked from cn_codec + the test harness,
# nothing else (no safety_core, no mock_can, no HAL). Linking proves the codec cannot reach can_tx (INV-11).
# Usage: sh scripts/test_codec.sh [filter] [sanitize]
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 2
CC=${CC:-}
if [ -z "$CC" ]; then
    for c in gcc cc clang; do
        if command -v "$c" >/dev/null 2>&1; then CC=$c; break; fi
    done
fi
[ -n "$CC" ] || { echo "no host C compiler (gcc/cc/clang) found"; exit 2; }
mkdir -p build
SAN=""
[ "$2" = "sanitize" ] && SAN="-fsanitize=address,undefined -fno-omit-frame-pointer"
$CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror $SAN -DCN_TEST_USE_STDIO \
    -Icomponents/cn_codec/include -Itest \
    components/cn_codec/src/*.c test/cn_test.c test/codec/test_codec.c -o build/cn_codec_tests || exit 1
if command -v nm >/dev/null 2>&1; then
    if nm build/cn_codec_tests | tr -d '\r' | grep -Ei " [TtUu] .*(can_tx|twai|cn_can_tx_gate|cn_gate_)"; then
        echo "INV-11 FAIL: codec test binary references the TX path"; exit 1
    fi
    echo "INV-11 symbol check ok (no can_tx / twai / gate symbol in the codec binary)"
fi
./build/cn_codec_tests $1
