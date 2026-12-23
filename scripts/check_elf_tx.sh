#!/bin/sh
# INV-4 on the LINKED firmware (round-2 LOW-6 "no --wrap link check", 2026-11-18 form): while the real transmit is
# commented out, the built ELF must not contain the TWAI transmit API at all (the linker drops an unreferenced
# twai_node_transmit with -ffunction-sections / --gc-sections; a symbol present means something references it).
# What it can see: the public entry points twai_node_transmit / twai_transmit / twai_transmit_v2 (and any
# twai_node_transmit* / twai_transmit* variant). What it cannot see: the on-chip driver's internal transmit routines
# (_node_queue_tx, twai_hal_set_tx_buffer_and_transmit) are always linked because the driver's node vtable and its ISR
# reference them; a call into them through the node's function pointers is only excluded by the source checks
# (check_hal_tx.sh, check_tx_tokens.sh: only the hardware layer holds the node, and it has no transmit call).
# Usage: sh scripts/check_elf_tx.sh [--strict] [path/to/carnav_adapter.elf]   (default dist/carnav_adapter.elf)
# Needs an nm for the Xtensa ELF: NM=..., else the user-supplied toolchain path below.
#   default:  no ELF or no nm -> says so and exits 0 (developer machines without the IDF toolchain)
#   --strict: no ELF or no nm is a FAILURE (exit 1); tools/ota_sign.py sign always runs it this way (review M5)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
STRICT=0
if [ "$1" = "--strict" ]; then STRICT=1; shift; fi
[ "${CN_ELF_STRICT:-0}" = 1 ] && STRICT=1
ELF=${1:-$ROOT/dist/carnav_adapter.elf}
NM=${NM:-/c/dev/esp/xtensa-esp-elf/xtensa-esp-elf/bin/xtensa-esp32s3-elf-nm.exe}
if [ ! -x "$NM" ] && ! command -v "$NM" >/dev/null 2>&1; then
    NM=/mnt/c/dev/esp/xtensa-esp-elf/xtensa-esp-elf/bin/xtensa-esp32s3-elf-nm.exe
fi
missing() {
    if [ $STRICT -eq 1 ]; then echo "INV-4 FAIL (ELF, strict): $1"; exit 1; fi
    echo "check_elf_tx: $1 (skipped; --strict makes this a failure)"; exit 0
}
[ -f "$ELF" ] || missing "no ELF at $ELF"
[ -x "$NM" ] || command -v "$NM" >/dev/null 2>&1 || missing "no nm for the ELF found (set NM=...)"
# a Windows nm (.exe through WSL interop) cannot open /mnt/c/... paths: hand it the Windows form of the path
NMELF=$ELF
case "$NM" in *.exe) command -v wslpath >/dev/null 2>&1 && NMELF=$(wslpath -w "$ELF" 2>/dev/null || echo "$ELF");; esac
raw=$("$NM" "$NMELF" 2>/dev/null) || { echo "INV-4 FAIL (ELF): $NM cannot read $ELF"; exit 1; }
# round-3 M1: the Windows nm.exe ends every line with CR LF. A `$`-anchored grep under Linux (WSL) never matched such a line,
# so this check passed vacuously. The CRs are stripped before anything is matched (self test: scripts/selftest_checks.sh).
syms=$(printf '%s\n' "$raw" | tr -d '\r')
[ -n "$syms" ] || { echo "INV-4 FAIL (ELF): no symbols in $ELF (stripped?): the check would prove nothing"; exit 1; }
hits=$(printf '%s\n' "$syms" | grep -E ' (twai_node_transmit|twai_transmit)[A-Za-z0-9_]*$')
if [ -n "$hits" ]; then
    echo "INV-4 FAIL (ELF): the firmware links the TWAI transmit API although the transmit is commented out:"
    echo "$hits"
    exit 1
fi
echo "INV-4 ELF check ok: no twai_node_transmit / twai_transmit symbol in $(basename "$ELF")"
exit 0
