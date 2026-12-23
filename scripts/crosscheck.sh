#!/bin/sh
# Cross-compile every source and test file to object files with the RISC-V GCC (no execution).
# Usage: scripts/crosscheck.sh [analyzer]     (RVCC may be set in the environment)
# Needs only the compiler binary; it never runs anything from the toolchain folder except gcc.
RVCC=${RVCC:-/c/dev/esp/idf-toolchain/idf/tools/riscv32-esp-elf/esp-14.2.0_20260121/riscv32-esp-elf/bin/riscv32-esp-elf-gcc.exe}
ROOT=$(cd "$(dirname "$0")/.." && pwd)
OUT=${OUT:-$ROOT/build/rv}
mkdir -p "$OUT"
FLAGS="-c -std=c11 -Wall -Wextra -Wconversion -Wshadow -Werror -Os -march=rv32imac -mabi=ilp32"
if [ "$1" = "analyzer" ]; then FLAGS="$FLAGS -fanalyzer"; fi
INC="-I$ROOT/components/safety_core/include -I$ROOT/components/mock_can/include -I$ROOT/components/hal_esp32s3/include -I$ROOT/components/ble_gatt/include -I$ROOT/components/cn_ota/include -I$ROOT/test"
fail=0
for f in "$ROOT"/components/safety_core/src/*.c "$ROOT"/components/mock_can/src/*.c "$ROOT"/components/cn_ota/src/*.c "$ROOT"/test/*.c; do
    o="$OUT/$(basename "$f" .c).o"
    if ! "$RVCC" $FLAGS $INC "$f" -o "$o"; then
        echo "FAILED: $f"
        fail=1
    fi
done
[ $fail -eq 0 ] && echo "crosscheck: all files compiled (not executed)"
exit $fail
