#!/bin/sh
# Host test of components/cn_poller (separate from the main runner).
# Usage: sh test/poller/run.sh [filter] [sanitize]    (CC=gcc by default)
ROOT=$(cd "$(dirname "$0")/../.." && pwd)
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
[ "$2" = "sanitize" ] && SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
sh scripts/check_poller_tx.sh || exit 1
sh scripts/selftest_poller_tx.sh || exit 1
$CC -std=c11 -O1 -g -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wconversion -Wshadow -Werror $SAN -DCN_TEST_USE_STDIO \
    -Icomponents/safety_core/include -Icomponents/mock_can/include -Icomponents/cn_codec/include \
    -Icomponents/cn_poller/include -Icomponents/cn_poller/mock -Icomponents/hal_esp32s3/include -Itest -Itest/poller \
    components/safety_core/src/*.c components/mock_can/src/*.c components/cn_codec/src/*.c \
    components/cn_poller/src/*.c components/cn_poller/mock/cn_poller_mock_table.c main/real_dtab.c \
    test/cn_test.c test/poller/penv.c test/poller/test_poller.c -o build/cn_poller_tests || exit 1
./build/cn_poller_tests $1
