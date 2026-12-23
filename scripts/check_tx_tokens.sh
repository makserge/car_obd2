#!/bin/sh
# INV-4 AFTER MACRO EXPANSION (2026-11-19 review M5). The text checks (check_hal_tx.sh, check_tx_callers.sh, check_ota.sh)
# grep the raw source, so a token pasted by a macro (CAT(tw, ai_node_transmit)), a raw TWAI register write or a raw
# peripheral address slip through them. This check runs the C preprocessor over EVERY firmware source (components/*/src/*.c,
# main/*.c) against the host stand-ins of the IDF headers (test/fake_idf, mock and real configuration) and inspects only the
# lines that come from the source file itself AND from every repository header / .inc it pulls in (line markers; second
# review L1: a static inline in a repo header was invisible before), with comments already gone. Lines from the host IDF
# stand-ins (test/fake_idf) are not inspected (they declare the real API names on purpose):
#   1. no TWAI transmit / TX-register API token anywhere, the hardware layer included: twai_*transmit*, twai_hal_set_tx*,
#      twai_ll_set_cmd_*, twai_ll_set_tx*, twai_ll_format_frame*;
#   2. no raw TWAI peripheral address or register macro: 0x6002B000..0x6002BFFF, DR_REG_TWAI*, TWAI_*_REG;
#   3. outside components/hal_esp32s3/src/hal_esp32s3.c no twai_* identifier and no TWAI register block at all;
#   4. inside the hardware layer the TWAI register block appears only in the status read (twai_ll_get_status).
# A file that does not preprocess is a FAILURE, never a skip. Lint-level: it catches accidents and the evasions the review
# tried (token pasting, raw register stores); it cannot see code that computes addresses at run time or calls through
# function pointers (see OTA_DESIGN.md section 7 for what is and is not enforced).
# TX_ROOT (default: the repository) points at the tree to check.
ROOT=${TX_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}
CC=${CC:-gcc}
fail=0
bad() { echo "INV-4 FAIL (tokens): $1"; fail=1; }
command -v "$CC" >/dev/null 2>&1 || { bad "no host C compiler ($CC): the preprocessed TX token check cannot run"; exit 1; }
[ -d "$ROOT/test/fake_idf/include" ] || { bad "missing $ROOT/test/fake_idf (needed to preprocess the firmware sources)"; exit 1; }
HAL="$ROOT/components/hal_esp32s3/src/hal_esp32s3.c"
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_txtok_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
INC="-I$ROOT/test/fake_idf/include -I$ROOT/main"
for d in "$ROOT"/components/*/include; do INC="$INC -I$d"; done
TXAPI='(^|[^A-Za-z0-9_])(twai_[A-Za-z0-9_]*transmit[A-Za-z0-9_]*|twai_hal_set_tx[A-Za-z0-9_]*|twai_ll_set_cmd_[A-Za-z0-9_]*|twai_ll_set_tx[A-Za-z0-9_]*|twai_ll_format_frame[A-Za-z0-9_]*)([^A-Za-z0-9_]|$)'
RAW='0x6002[bB][0-9a-fA-F]{3}([^0-9a-fA-F]|$)|DR_REG_TWAI|(^|[^A-Za-z0-9_])TWAI_[A-Z0-9_]*_REG([^A-Za-z0-9_]|$)'
ANY='(^|[^A-Za-z0-9_])(twai_[A-Za-z0-9_]*|TWAI)([^A-Za-z0-9_]|$)'
BLK='(^|[^A-Za-z0-9_])TWAI([^A-Za-z0-9_]|$)'
# own.awk: the lines of the preprocessed file that come from the source itself or a repository header, literals blanked
cat > "$T/own.awk" <<'AWK'
/^# [0-9]+ "/ { cur = $3; gsub(/"/, "", cur)
               own = (cur == f) || (index(cur, root "/") == 1 && index(cur, root "/test/") != 1 && index(cur, root "/build/") != 1)
               next }
own {
    out = ""; st = 0; n = length($0)
    for (i = 1; i <= n; i++) {
        c = substr($0, i, 1)
        if (st == 0) {
            if (c == "\"") { st = 1; out = out "\"" } else if (c == "'") { st = 2; out = out "0" } else { out = out c }
        } else if (c == "\\") {
            i++
        } else if (st == 1 && c == "\"") {
            st = 0; out = out "\""
        } else if (st == 2 && c == "'") {
            st = 0
        }
    }
    print out
}
AWK
nf=0
# tok_check <file> <cfg> [extra -D flags]: preprocess one source and apply the rules above
tok_check() {
    f=$1; cfg=$2; shift 2
    nf=$((nf + 1))
    # shellcheck disable=SC2086
    if ! "$CC" -std=gnu11 -D_GNU_SOURCE -E "$@" -I"$ROOT/test/fake_idf/$cfg" $INC "$f" -o "$T/pp.i" 2>"$T/err"; then
        bad "$f does not preprocess ($cfg $*), so its tokens cannot be checked:"; head -3 "$T/err"; return
    fi
    if ! awk -v f="$f" -v root="$ROOT" -f "$T/own.awk" "$T/pp.i" > "$T/own"; then
        bad "cannot extract the own lines of $f ($cfg)"; return
    fi
    n_tx=$(grep -cE "$TXAPI" "$T/own")
    if [ "$f" = "$HAL" ]; then
        # WP3 (2026-12-02): the real transmit is built in hal_can_tx (exactly one live call; check_hal_tx.sh and
        # check_glue_invariants.sh pin its exact location). This layer only needs to see that no SECOND, macro-hidden
        # occurrence of the TX API token exists anywhere in the file after preprocessing.
        [ "$n_tx" = "1" ] || { bad "$f ($cfg $*) must hold exactly ONE TWAI transmit / TX-register API token after macro expansion (WP3: the real transmit is built), found $n_tx:"; grep -nE "$TXAPI" "$T/own" | head -5; }
    else
        [ "$n_tx" = "0" ] || { bad "$f ($cfg $*) uses the TWAI transmit / TX-register API after macro expansion:"; grep -nE "$TXAPI" "$T/own" | head -5; }
    fi
    if grep -nE "$RAW" "$T/own" > "$T/h"; then bad "$f ($cfg $*) holds a raw TWAI peripheral address / register macro:"; head -5 "$T/h"; fi
    if [ "$f" = "$HAL" ]; then
        if grep -nE "$BLK" "$T/own" | grep -v 'twai_ll_get_status' > "$T/h"; then
            bad "$f ($cfg) touches the TWAI register block outside the status read:"; head -5 "$T/h"
        fi
    elif grep -nE "$ANY" "$T/own" > "$T/h"; then
        bad "$f ($cfg $*) references the TWAI driver / registers (only the hardware layer may):"; head -5 "$T/h"
    fi
}
for cfg in cfg_mock cfg_real; do
    for f in "$ROOT"/components/*/src/*.c "$ROOT"/main/*.c; do
        [ -f "$f" ] || continue
        tok_check "$f" "$cfg"
    done
done
# the web UI code is compiled only with its options (CARNAV_WEB_UI, CARNAV_WEB_PERMANENT, default y since 2026-12-03): preprocess the
# glue / main sources and the web core WITH them on as well (the pin test of 2026-11-30 is gone, and with it its TWAI scan node)
WEBDEF="-DCONFIG_CARNAV_WEB_UI=1 -DCONFIG_CARNAV_WEB_PERMANENT=1 -DCONFIG_CARNAV_WEB_PARK_HOLD_MIN=300 -DCN_WEB_PERMANENT=1"
for f in "$ROOT"/main/*.c "$ROOT"/components/cn_web/src/*.c; do
    [ -f "$f" ] || continue
    # shellcheck disable=SC2086
    tok_check "$f" cfg_real $WEBDEF
done
[ "$nf" -gt 0 ] || bad "no firmware source found under $ROOT"
[ $fail -eq 0 ] && echo "INV-4 preprocessed token check ok ($nf preprocessed sources: no TWAI transmit / TX-register token, no raw TWAI address, TWAI only in the hardware layer's status read)"
exit $fail
