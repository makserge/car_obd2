#!/bin/sh
# INV-4 for the firmware side, WP3 (2026-12-02) form (the real transmit is BUILT IN by owner decision):
#   1. EXACTLY ONE live call site of the TWAI transmit API (twai_node_transmit / twai_transmit) in components/ and main/
#      (comments stripped first, so a commented-out call does not count and a call hidden after code on a line does),
#      and it is inside hal_can_tx in components/hal_esp32s3/src/hal_esp32s3.c;
#   2. exactly ONE marker REAL-TX-ENABLED in that file, inside a comment, directly before the live call;
#   3. the hardware layer says so: #define HAL_REAL_TX_BUILT 1 (NORMAL mode allowed once the gate opens,
#      cn_hal_t.tx_disabled follows the fw-info record's TX_BUILT bit as well as the macro);
#   4. hal_can_tx is referenced nowhere but in hal_esp32s3.c (it is reachable only through cn_hal_t.can_tx).
# Disabling the transmit again (PIN_VERIFICATION.md "TX is commented out") means changing THIS script back to "ZERO
# live calls" on purpose. scripts/selftest_glue_invariants.sh proves the checks fail on mutations.
# TX_ROOT (default: the repository) points at the tree to check, so the selftest can run it on scratch copies.
ROOT=${TX_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}
HAL="$ROOT/components/hal_esp32s3/src/hal_esp32s3.c"
fail=0
bad() { echo "INV-4 FAIL: $1"; fail=1; }
[ -f "$HAL" ] || { bad "missing $HAL"; exit 1; }

# code FILE: the file with /* */ and // comments removed (line numbers kept)
code() {
    awk '
    { line = $0; out = ""
      while (length(line) > 0) {
        if (inb) {
          i = index(line, "*/")
          if (i == 0) { line = ""; break }
          line = substr(line, i + 2); inb = 0
        } else {
          a = index(line, "/*"); b = index(line, "//")
          if (b > 0 && (a == 0 || b < a)) { out = out substr(line, 1, b - 1); line = ""; break }
          if (a == 0) { out = out line; line = ""; break }
          out = out substr(line, 1, a - 1); line = substr(line, a + 2); inb = 1
        }
      }
      print out }' "$1"
}

# ---- 1. exactly ONE live transmit call, in the whole firmware tree, and it is inside hal_can_tx ----
live=0
live_in_hal=0
for f in $(find "$ROOT/components" "$ROOT/main" -type f \( -name '*.c' -o -name '*.h' \) 2>/dev/null); do
    n=$(code "$f" | grep -cE '(^|[^A-Za-z0-9_])(twai_node_transmit|twai_transmit)[ \t]*\(')
    if [ "$n" != "0" ]; then
        live=$((live + n))
        [ "$f" = "$HAL" ] && live_in_hal=$((live_in_hal + n))
    fi
done
[ "$live" = "1" ] || bad "$live live call site(s) of the TWAI transmit API (expected exactly ONE while the real transmit is built)"
[ "$live_in_hal" = "1" ] || bad "the one live transmit call must be in hal_esp32s3.c (found $live_in_hal there)"
body() {
    awk -v n="$2" '
    !p && $0 ~ ("^[A-Za-z].*[ *]" n "\\(") && $0 !~ /;[ \t]*$/ { p = 1 }
    p { print }
    p && $0 == "}" { exit }' "$1"
}
code "$HAL" > /tmp/check_hal_tx.$$.code 2>/dev/null
body /tmp/check_hal_tx.$$.code hal_can_tx | grep -qE '(^|[^A-Za-z0-9_])(twai_node_transmit|twai_transmit)[ \t]*\(' \
    || bad "the live transmit call must be inside hal_can_tx"
rm -f /tmp/check_hal_tx.$$.code

# ---- 2. exactly one marker, inside a comment, directly before the live call ----
m=$(grep -o 'REAL-TX-ENABLED' "$HAL" | wc -l | tr -d ' ')
[ "$m" = "1" ] || bad "expected exactly ONE REAL-TX-ENABLED marker in hal_esp32s3.c, found $m"
code "$HAL" | grep -q 'REAL-TX-ENABLED' && bad "the REAL-TX-ENABLED marker is not inside a comment"
# the marker's comment closes, then the very next statement(s) must be the live call: at most one blank/comment-only
# line of slack, no other statement in between.
awk '/REAL-TX-ENABLED/ {s = 1; next} s { n++; if (n > 6) exit; if ($0 ~ /twai_node_transmit\(s_node, &s_txf, 0\)/) { found = 1; exit } if ($0 !~ /^[ \t]*(\*|\/\*|$)/) { stmt++; if (stmt > 1) exit } } END { exit !found }' "$HAL" \
    || bad "the REAL-TX-ENABLED marker must be directly followed by the live call twai_node_transmit(s_node, &s_txf, 0)"
for f in $(find "$ROOT/components" "$ROOT/main" -type f \( -name '*.c' -o -name '*.h' \) 2>/dev/null); do
    [ "$f" = "$HAL" ] && continue
    grep -q 'REAL-TX-ENABLED' "$f" && bad "REAL-TX-ENABLED marker outside hal_esp32s3.c: $f"
done

# ---- 3. the hardware layer reports that it CAN transmit ----
[ "$(code "$HAL" | grep -cE '^#define HAL_REAL_TX_BUILT 1[ \t]*$')" = "1" ] || bad "hal_esp32s3.c must define HAL_REAL_TX_BUILT 1 exactly once"
code "$HAL" | grep -qE '^#define HAL_REAL_TX_BUILT [^1]' && bad "HAL_REAL_TX_BUILT is not 1"
# round-3 M2: an indented / spaced / second #define or any #undef after the fw-info record defeated the two lines above (the
# record kept TX_BUILT disagreeing with the actual behaviour). Now: exactly ONE directive that mentions the macro at all, and
# it is the canonical column-0 #define; no other file or build file may define it; the file must END with a _Static_assert on
# it (compile-time, after every possible redefinition) and the run-time refusal must also follow the fw-info record.
[ "$(code "$HAL" | grep -cE '^[ \t]*#[ \t]*(define|undef)[ \t]+HAL_REAL_TX_BUILT')" = "1" ] || bad "hal_esp32s3.c has an extra or indented #define / #undef of HAL_REAL_TX_BUILT (exactly one, canonical, column 0, is allowed)"
[ "$(code "$HAL" | grep -cE '^[ \t]*#[ \t]*(if|ifdef|ifndef|elif)[^/]*HAL_REAL_TX_BUILT')" = "0" ] || bad "conditional compilation on HAL_REAL_TX_BUILT in hal_esp32s3.c"
# round 4 (re-check I-a): the rules above are line based. #pragma push_macro / pop_macro and a directive spliced over two lines
# with a trailing backslash can hide a redefinition from them (the runtime refusal still holds through the fw-info record, but the
# text rule must not be bypassable): neither is allowed in hal_esp32s3.c, and push_macro / pop_macro nowhere in the firmware.
# (only a column-0 function-like macro definition, "#define NAME(args) ... \", may continue: its name is on the first line)
code "$HAL" | grep -E '^[ \t]*#.*\\[ \t]*$' | grep -vE '^#define [A-Za-z_][A-Za-z0-9_]*\(' | grep -q . && bad "hal_esp32s3.c has a preprocessor directive continued over several lines (a backslash at the end of a # line can hide a redefinition of HAL_REAL_TX_BUILT)"
grep -rqE 'push_macro|pop_macro' "$ROOT/components" "$ROOT/main" --include='*.c' --include='*.h' --include='*.inc' 2>/dev/null && bad "#pragma push_macro / pop_macro in the firmware sources (they can restore HAL_REAL_TX_BUILT around a redefinition)"
for f in $(find "$ROOT/components" "$ROOT/main" -type f \( -name '*.c' -o -name '*.h' -o -name '*.inc' \) 2>/dev/null); do
    [ "$f" = "$HAL" ] && continue
    code "$f" | grep -qE '^[ \t]*#[ \t]*(define|undef)[ \t]+HAL_REAL_TX_BUILT' && bad "HAL_REAL_TX_BUILT defined / undefined outside hal_esp32s3.c: $f"
done
if grep -rqE 'HAL_REAL_TX_BUILT' "$ROOT/CMakeLists.txt" "$ROOT/main/CMakeLists.txt" "$ROOT/components" --include=CMakeLists.txt --include='*.cmake' --include=Kconfig --include='Kconfig.projbuild' 2>/dev/null; then
    bad "HAL_REAL_TX_BUILT appears in a build file (a -D on the command line would redefine it)"
fi
[ "$(code "$HAL" | grep -cE '^_Static_assert\(HAL_REAL_TX_BUILT == 1, "[^"]*"\);[ \t]*$')" = "1" ] || bad "hal_esp32s3.c must hold exactly one _Static_assert(HAL_REAL_TX_BUILT == 1, \"...\");"
[ "$(code "$HAL" | grep -vE '^[ \t]*$' | tail -1 | grep -cE '^_Static_assert\(HAL_REAL_TX_BUILT == 1, "[^"]*"\);[ \t]*$')" = "1" ] || bad "the _Static_assert(HAL_REAL_TX_BUILT == 1, ...) must be the LAST code of hal_esp32s3.c (after every possible redefinition)"
code "$HAL" | grep -qE 'return HAL_REAL_TX_BUILT == 0 \|\| \(s_fw_info\.head\[24\] & 0x01u\) == 0u;' || bad "h_tx_disabled must follow the fw-info record's TX_BUILT bit as well as the macro"
code "$HAL" | grep -qE 's_hal\.tx_disabled *= *h_tx_disabled;' || bad "the HAL must register the tx_disabled hook"

# ---- 4. hal_can_tx only inside the hardware layer ----
c=$(grep -rn "hal_can_tx" "$ROOT/components" "$ROOT/main" --include=*.c --include=*.h | grep -v "hal_esp32s3.c" | wc -l)
[ "$c" = "0" ] || bad "hal_can_tx referenced outside hal_esp32s3.c"

[ $fail -eq 0 ] && echo "INV-4 firmware TWAI transmit check ok (exactly one live transmit call, inside hal_can_tx, one REAL-TX-ENABLED marker, HAL_REAL_TX_BUILT 1)"
exit $fail
