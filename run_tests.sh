#!/bin/sh
# Runs the host tests as soon as a host C compiler exists. Also usable through WSL:
#   wsl.exe -e sh -c "cd /mnt/c/dev/my/carnav-adapter-fw && sh run_tests.sh"
# Extra args are passed to the test binary (a substring filter, e.g. ./run_tests.sh inv07).
cd "$(dirname "$0")" || exit 2
CC=${CC:-}
if [ -z "$CC" ]; then
    for c in gcc cc clang; do
        if command -v "$c" >/dev/null 2>&1; then CC=$c; break; fi
    done
fi
[ -n "$CC" ] || { echo "no host C compiler (gcc/cc/clang) found"; exit 2; }
mkdir -p build
sh scripts/check_tx_callers.sh || exit 1
sh scripts/check_ble_deps.sh || exit 1
sh scripts/check_hal_tx.sh || exit 1
sh scripts/check_tx_tokens.sh || exit 1
sh scripts/check_pins.sh || exit 1
sh scripts/check_glue_invariants.sh || exit 1
sh scripts/selftest_glue_invariants.sh || exit 1
sh scripts/test_glue.sh || exit 1
sh scripts/check_elf_tx.sh || exit 1
sh scripts/test_codec.sh || exit 1
sh scripts/test_ota.sh || exit 1
sh test/poller/run.sh || exit 1
INC="-Icomponents/safety_core/include -Icomponents/mock_can/include -Icomponents/hal_esp32s3/include -Icomponents/ble_gatt/include -Itest"
$CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO \
    -DCN_SRC_DIR="\"$(pwd)/components/safety_core/src\"" $INC \
    components/safety_core/src/*.c components/mock_can/src/*.c test/*.c -o build/cn_tests || exit 1
./build/cn_tests "$@"
