#!/bin/sh
# INV-4 (strong form): the gate is the only transmitter.
#  1. Text: no `can_tx` token (call, alias, address-of, "can_tx (" with a space) and no `twai_transmit`
#     outside the allowed places: the gate source, cn_hal.h, hal_* components (they fill the table and
#     own the TX shim), mock_can, test/, scripts/. Applies to the WHOLE repo (components/*, main/, ...).
#  2. Compile-time poisoning: every core source except cn_uds_gate.c, and every non-hal / non-mock
#     component source that builds on the host, is compiled with poisoned copy of cn_hal.h.
#     A use of the HAL tx member then fails to compile. Sources needing target headers are skipped here
#     and covered by (1).
#  3. Symbols (nm on the host objects): only the gate object may define cn_can_tx_gate_submit; no object
#     may reference twai_transmit / __real_twai_transmit / __wrap_twai_transmit.
# The HAL tx function is injected through a function pointer, so nm alone cannot see the call: (2) closes
# that hole at compile time, (1) at text level. On target add -Wl,--wrap=twai_transmit (see README).
ROOT=$(cd "$(dirname "$0")/.." && pwd)
CC=${CC:-gcc}
OUT="$ROOT/build/inv4"
rm -rf "$OUT"
mkdir -p "$OUT"
fail=0
GATE_SRC="$ROOT/components/safety_core/src/cn_uds_gate.c"

# ---- 1. text over the whole repo ----
files=$(find "$ROOT" -type f \( -name '*.c' -o -name '*.h' -o -name '*.cpp' -o -name '*.hpp' -o -name '*.S' \) \
    -not -path "$ROOT/build/*" -not -path "$ROOT/test/*" -not -path "$ROOT/scripts/*" \
    -not -path "$ROOT/components/mock_can/*" -not -path "$ROOT/components/hal_*/*" \
    -not -path "$ROOT/managed_components/*" -not -path "$ROOT/.git/*")
for f in $files; do
    case "$f" in
        "$GATE_SRC"|"$ROOT/components/safety_core/include/cn_hal.h") continue;;
    esac
    hits=$(grep -nE '(^|[^A-Za-z0-9_])can_tx([^A-Za-z0-9_]|$)|twai_transmit' "$f" | grep -vE '^[0-9]+:[[:space:]]*(/\*|\*|//)')
    if [ -n "$hits" ]; then
        echo "INV-4 FAIL (text): $f references the HAL tx function / twai_transmit:"
        echo "$hits"
        fail=1
    fi
done
n=$(grep -c 'hal->can_tx(' "$GATE_SRC")
if [ "$n" != "1" ]; then
    echo "INV-4 FAIL: the gate has $n direct transmit calls (expected 1)"
    fail=1
fi
fn=$(awk '/cn_can_tx_gate_submit\(cn_gate_t/ {inside=1} /^}/ {inside=0} inside && /hal->can_tx\(/ {c++} END {print c+0}' "$GATE_SRC")
if [ "$fn" != "1" ]; then
    echo "INV-4 FAIL: the transmit call is not inside cn_can_tx_gate_submit"
    fail=1
fi

# ---- 2. compile-time poisoning ----
# poisoned copy of the core headers: the HAL tx member is renamed, so any `->can_tx` use fails to compile
POI="$OUT/poison_inc"
mkdir -p "$POI"
cp "$ROOT"/components/safety_core/include/*.h "$POI"/
sed -i "s/\bcan_tx\b/cn_forbidden_can_tx_member/g" "$POI/cn_hal.h"
INCS="-I$POI"
for d in "$ROOT"/components/*/include; do
    case "$d" in */safety_core/include) continue;; esac
    INCS="$INCS -I$d"
done
REALINCS=""
for d in "$ROOT"/components/*/include; do REALINCS="$REALINCS -I$d"; done
poison_one() {
    src=$1
    obj="$OUT/$(basename "$(dirname "$(dirname "$src")")")_$(basename "$src" .c).o"
    log=$("$CC" -std=c11 -c $INCS "$src" -o "$obj" 2>&1)
    rc=$?
    if [ $rc -ne 0 ]; then
        if echo "$log" | grep -q "can_tx"; then
            echo "INV-4 FAIL (poison): $src uses the HAL tx member:"
            echo "$log" | grep can_tx | head -3
            fail=1
        elif [ -d "$ROOT/test/fake_idf/include" ]; then
            # 2026-11-19 (review M5): the IDF-side sources (ble_gatt.c, main.c, ota_glue.c) are poison-compiled against the
            # host stand-ins of the IDF headers (test/fake_idf), mock and real configuration, instead of "text check only"
            for cfg in cfg_mock cfg_real; do
                # shellcheck disable=SC2086
                log=$("$CC" -std=gnu11 -D_GNU_SOURCE -c -I"$ROOT/test/fake_idf/$cfg" -I"$ROOT/test/fake_idf/include" $INCS \
                      -I"$ROOT/main" "$src" -o "${obj%.o}_$cfg.o" 2>&1)
                if [ $? -ne 0 ]; then
                    if echo "$log" | grep -q "can_tx"; then
                        echo "INV-4 FAIL (poison, $cfg): $src uses the HAL tx member:"
                        echo "$log" | grep can_tx | head -3
                    else
                        echo "INV-4 FAIL: $src builds neither for the target headers nor against test/fake_idf ($cfg):"
                        echo "$log" | head -3
                    fi
                    fail=1
                fi
            done
        else
            echo "INV-4 note: $src does not build on the host (needs target headers): text check only"
        fi
    fi
}
for src in "$ROOT"/components/safety_core/src/*.c; do
    [ "$src" = "$GATE_SRC" ] && continue
    poison_one "$src"
done
for d in "$ROOT"/components/*/; do
    case "$d" in
        */safety_core/|*/mock_can/|*/hal_*/) continue;;
    esac
    for src in $(find "$d" -name '*.c' 2>/dev/null); do poison_one "$src"; done
done
if [ -d "$ROOT/main" ]; then
    for src in $(find "$ROOT/main" -name '*.c' 2>/dev/null); do poison_one "$src"; done
fi

# ---- 3. symbols ----
if command -v nm >/dev/null 2>&1; then
    "$CC" -std=c11 -c $REALINCS "$GATE_SRC" -o "$OUT/zz_gate_real.o" || fail=1
    if ! nm "$OUT/zz_gate_real.o" | tr -d '\r' | grep -q ' T cn_can_tx_gate_submit$'; then
        echo "INV-4 FAIL (nm): the gate object does not define cn_can_tx_gate_submit"
        fail=1
    fi
    for o in "$OUT"/*.o; do
        case "$o" in */zz_gate_real.o) continue;; esac
        if nm "$o" 2>/dev/null | tr -d '\r' | grep -qE ' [TtDd] cn_can_tx_gate_submit$'; then
            echo "INV-4 FAIL (nm): $o defines cn_can_tx_gate_submit"
            fail=1
        fi
        if nm "$o" 2>/dev/null | tr -d '\r' | grep -qE ' U (twai_transmit|__real_twai_transmit|__wrap_twai_transmit)$'; then
            echo "INV-4 FAIL (nm): $o references twai_transmit"
            fail=1
        fi
    done
else
    echo "INV-4 note: nm not found, symbol check skipped"
fi
[ $fail -eq 0 ] && echo "INV-4 check ok (text over the whole repo, poisoned compile, nm)"
exit $fail
