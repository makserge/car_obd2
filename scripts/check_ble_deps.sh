#!/bin/sh
# INV-11: BLE and codec code can not create bus frames. Applies to every components/ble_* and
# components/cn_codec directory that exists (read only, never modified):
#   1. CMake REQUIRES / PRIV_REQUIRES must not name a CAN / ISO-TP / UDS / safety / mock component.
#   2. No source or header may reference the tx function or the gate / ISO-TP / HAL transmit API:
#      can_tx, twai_, cn_can_tx_gate_submit, cn_gate_*, cn_isotp_*, can_set_mode, hal_tx.
#   3. No include of the transmit-capable headers (cn_uds_gate.h, cn_isotp.h, cn_mock_can.h).
#   4. nm of the host-buildable objects: no undefined reference to those symbols.
# Fails if any of that is found. If no such component exists yet it says so (vacuous).
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CC=${CC:-gcc}
OUT="$ROOT/build/inv11"
rm -rf "$OUT"
mkdir -p "$OUT"
FORBID='can_tx|twai_|cn_can_tx_gate_submit|cn_gate_[a-z_]+|cn_isotp_[a-z_]+|can_set_mode|hal_tx|cn_fsm_request_permit'
found=0
fail=0
for d in "$ROOT"/components/ble_* "$ROOT"/components/cn_codec; do
    [ -d "$d" ] || continue
    found=1
    if [ -f "$d/CMakeLists.txt" ] && grep -Ei "safety_core|mock_can|can_hal|can_tx_gate|isotp|uds_client|poller|hal_esp32" "$d/CMakeLists.txt"; then
        echo "INV-11 FAIL: $d depends on a CAN component"
        fail=1
    fi
    hits=$(find "$d" -type f \( -name '*.c' -o -name '*.h' -o -name '*.cpp' -o -name '*.hpp' \) -print0 2>/dev/null |
        xargs -0 grep -nHE "(^|[^A-Za-z0-9_])($FORBID)" 2>/dev/null |
        grep -vE '^[^:]+:[0-9]+:[[:space:]]*(/\*|\*|//)')
    if [ -n "$hits" ]; then
        echo "INV-11 FAIL: $d references the tx function / gate / ISO-TP API:"
        echo "$hits"
        fail=1
    fi
    inc=$(find "$d" -type f \( -name '*.c' -o -name '*.h' \) -print0 2>/dev/null |
        xargs -0 grep -nE '#include *["<](cn_uds_gate|cn_isotp|cn_mock_can)\.h' 2>/dev/null)
    if [ -n "$inc" ]; then
        echo "INV-11 FAIL: $d includes a transmit-capable header:"
        echo "$inc"
        fail=1
    fi
    if command -v nm >/dev/null 2>&1; then
        incs="-I$ROOT/components/safety_core/include"
        for i in "$d"/include "$d"/*/include; do
            [ -d "$i" ] && incs="$incs -I$i"
        done
        for src in $(find "$d" -name '*.c' 2>/dev/null); do
            obj="$OUT/$(basename "$d")_$(basename "$src" .c).o"
            if "$CC" -std=c11 -c $incs "$src" -o "$obj" 2>/dev/null; then
                if nm "$obj" | tr -d '\r' | grep -E " U ($FORBID)\$"; then
                    echo "INV-11 FAIL (nm): $obj references a transmit symbol"
                    fail=1
                fi
            fi
        done
    fi
done
if [ $found -eq 0 ]; then
    echo "INV-11 check: no ble_*/cn_codec component yet (vacuous)"
    exit 0
fi
[ $fail -eq 0 ] && echo "INV-11 check ok (cmake deps, source scan, includes, nm)"
exit $fail
