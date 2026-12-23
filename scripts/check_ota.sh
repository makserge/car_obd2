#!/bin/sh
# OTA safety invariants (OTA_DESIGN.md section 9). Part of `make test`; scripts/selftest_ota_checks.sh proves every rule
# fails on a mutation of a scratch copy. Text checks on comment-stripped code, the same checks on the PREPROCESSED code (so a
# token built by a macro is seen), host compiles + nm of the OTA core and of the glue, and a host helper that runs the
# tree's own verifier and key table (scripts/ota_keycheck.c). These are LINT-LEVEL guards against accidents and against the
# evasions a reviewer tried; they are not a proof (a determined author of signed code can always hide behaviour from text
# and symbol checks). A missing compiler / nm is a FAILURE, never a skip.
#   OTA-1  the OTA code cannot reach the CAN transmit path (no CAN / gate / ISO-TP / FSM / HAL (hal_*) / TWAI reference or
#          header in components/cn_ota or main/ota_glue.*, before AND after macro expansion, no raw TWAI address, no
#          ESP-IDF header in the portable core, no CAN component in its CMake, nm of the host-built core: only
#          memcpy/memset/memcmp + OTA-core symbols undefined, nm of the host-built glue: only an allowlist of IDF calls)
#   OTA-2  no path bypasses the signature check (flash opened only in do_begin AFTER cn_ota_sig_check; sig_ok set once
#          there; activation only in do_finish AFTER sig_ok, SHA-256 and fw-info checks; Ed25519 called once with its result
#          deciding and cn_ota_sig_check returning OK on no other path; cn_ed25519_verify returns success only from its final
#          comparison, after the S, R and A checks (canonical, small order); esp_ota_* / raw flash writes only in
#          main/ota_glue.c, boot switch once in fl_activate; no bypass switch)
#   OTA-3  tx_enabled is refused (header flag and fw-info TX_BUILT, unconditional: the exact condition lines), and the
#          image's TX_BUILT bit is HAL_REAL_TX_BUILT
#   OTA-4  production key table: no public TEST key (id >= 0xF0 or its bytes), no duplicate id, empty slots all zero, every
#          used slot a key that decodes canonically and is not all-zero / of small order (ota_keycheck.c); the glue passes
#          cn_ota_prod_keys; no private key file in the repository; test-key text only under test/ and tools/
#   OTA-5  partition table and rollback: factory + ota_0 + ota_1 (= CN_OTA_SLOT_SIZE) + otadata, nvs unchanged, fits 4 MB,
#          no overlap, 4 KB alignment (64 KB for apps), nothing below 0x9000, CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y, custom
#          table, no eFuse anti-rollback
#   OTA-6  wiring: polling refused during a session, the self-test counts HAL transmit refusals (plain assignment) and takes
#          BLE health from ble_gatt_health (host synced only in on_sync), the image is confirmed and the anti-rollback floor
#          raised only inside ota_glue_selftest_step, a failed self-test rolls back through the HAL reset hook
#   OTA-7  CONTRACT v3 interlocks: FINISH runs cn_ota_interlock_session before anything is finalised, REBOOT and the delayed
#          restart only after it; chunks bounded by the session's MTU-derived chunk_max; with
#          CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP the sleep entry resets instead while an image is pending / activated
# OTA_ROOT (default: the repository) points at the tree to check (the self test uses scratch copies).
ROOT=${OTA_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}
CC=${CC:-gcc}
fail=0
bad() { echo "OTA FAIL: $1"; fail=1; }
CORE="$ROOT/components/cn_ota"
OC="$CORE/src/cn_ota.c"
KEYS="$CORE/src/cn_ota_keys.c"
GLUE="$ROOT/main/ota_glue.c"
MAIN="$ROOT/main/main.c"
ED="$CORE/src/cn_ed25519.c"
BLE="$ROOT/components/ble_gatt/src/ble_gatt.c"
for f in "$OC" "$KEYS" "$ED" "$GLUE" "$ROOT/main/ota_glue.h" "$MAIN" "$BLE" "$ROOT/partitions.csv" "$ROOT/sdkconfig.defaults" \
         "$ROOT/scripts/ota_keycheck.c"; do
    [ -f "$f" ] || { bad "missing $f"; exit 1; }
done
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_ota_chk_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT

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
# body FILE FUNC OUT: the comment-stripped definition of FUNC (signature line to the closing brace in column 0)
body() {
    code "$1" | awk -v fn="$2" '
        !inside && $0 ~ ("^[a-zA-Z].*[ *]" fn "\\(") && $0 !~ /;[ \t]*$/ { inside = 1 }
        inside { print }
        inside && /^}/ { exit }' > "$3"
    [ -s "$3" ] || bad "function $2 not found in $1"
}
cnt() { grep -cE "$1" "$2" | tr -d ' '; }
firstline() { grep -nE "$1" "$2" | head -1 | cut -d: -f1; }
lastline() { grep -nE "$1" "$2" | tail -1 | cut -d: -f1; }
command -v "$CC" >/dev/null 2>&1 || { bad "no host C compiler ($CC): the OTA checks cannot run"; exit 1; }
command -v nm >/dev/null 2>&1 || { bad "no nm: the OTA symbol checks cannot run"; exit 1; }
[ -d "$ROOT/test/fake_idf/include" ] || { bad "missing $ROOT/test/fake_idf (needed to preprocess / compile the glue)"; exit 1; }
OTAINC="-I$ROOT/test/fake_idf/include -I$ROOT/test/fake_idf/cfg_mock -I$ROOT/main"
for d in "$ROOT"/components/*/include; do OTAINC="$OTAINC -I$d"; done
# own.awk: the lines of a preprocessed file that come from the source itself or a repository header (second review L1),
# string / char literals blanked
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

# ---------------------------------------------------------------- OTA-1 isolation from the CAN side
FORBID='(^|[^A-Za-z0-9_])(can_tx|twai[A-Za-z0-9_]*|TWAI[A-Za-z0-9_]*|cn_can_tx_gate_submit|cn_gate_[a-z_]+|cn_isotp_[a-z_]+|can_set_mode|hal_[a-z0-9_]+|cn_hal_[a-z0-9_]+|cn_fsm_[a-z_]+|cn_mock_[a-z_]+|cn_poller_[a-z_]+|cn_hal_t|g_hal|s_hal)([^A-Za-z0-9_]|$)'
FINC='#include *[<"](cn_hal|cn_uds_gate|cn_isotp|cn_adapter_fsm|cn_car_awake|cn_mock_can|cn_poller|cn_dtab|hal_esp32s3|board_config|esp_twai[a-z_]*|driver/twai|soc/[a-z0-9_/]+|hal/[a-z0-9_/]+)\.h'
RAWADDR='0x6002[bB][0-9a-fA-F]{3}([^0-9a-fA-F]|$)|DR_REG_TWAI'
for f in $(find "$CORE" -type f \( -name '*.c' -o -name '*.h' \)) "$GLUE" "$ROOT/main/ota_glue.h"; do
    code "$f" > "$T/c"
    if grep -nE "$FORBID" "$T/c" > "$T/h"; then bad "$f references the CAN side:"; cat "$T/h"; fi
    if grep -nE "$FINC" "$T/c" > "$T/h"; then bad "$f includes a CAN-side header:"; cat "$T/h"; fi
    if grep -nE "$RAWADDR" "$T/c" > "$T/h"; then bad "$f holds a raw TWAI peripheral address:"; cat "$T/h"; fi
done
# the same after macro expansion (CAT(tw, ai_node_transmit), aliases): own lines of the preprocessed sources
for f in "$CORE"/src/*.c "$GLUE"; do
    # shellcheck disable=SC2086
    if ! "$CC" -std=gnu11 -D_GNU_SOURCE -E $OTAINC "$f" -o "$T/pp.i" 2>"$T/err"; then
        bad "$f does not preprocess against the host IDF stand-ins (an unknown header?):"; head -3 "$T/err"; continue
    fi
    awk -v f="$f" -v root="$ROOT" -f "$T/own.awk" "$T/pp.i" > "$T/own" || { bad "cannot extract the own lines of $f"; continue; }
    if grep -nE "$FORBID" "$T/own" > "$T/h"; then bad "$f references the CAN side after macro expansion:"; head -5 "$T/h"; fi
    if grep -nE "$RAWADDR" "$T/own" > "$T/h"; then bad "$f holds a raw TWAI address after macro expansion:"; head -5 "$T/h"; fi
done
# the glue, compiled on the host against the IDF stand-ins: every outside symbol it uses is on this allowlist
GLUE_ALLOW='cn_ota_[a-z0-9_]+|cn_sha(256|512)_[a-z0-9_]+|ble_gatt_notify_ota|esp_ota_(abort|begin|end|write|get_next_update_partition|get_running_partition|get_state_partition|mark_app_invalid_rollback|mark_app_valid_cancel_rollback|set_boot_partition)|esp_restart|esp_task_wdt_(add|reset)|esp_timer_(get_time|create|start_once|stop)|fake_(log|crit_enter|crit_exit)|nvs_(open|close|commit|get_u32|set_u32)|xQueue(Create|Receive|Send)|xTaskCreate|memcpy|memset|memcmp|__stack_chk_fail|_GLOBAL_OFFSET_TABLE_'
# shellcheck disable=SC2086
if "$CC" -std=gnu11 -D_GNU_SOURCE -O1 -c $OTAINC "$GLUE" -o "$T/glue.o" 2>"$T/err"; then
    nm -u "$T/glue.o" | tr -d '\r' | awk '{print $NF}' | grep -vxE "$GLUE_ALLOW" > "$T/u"
    [ -s "$T/u" ] && { bad "main/ota_glue.c uses a symbol outside its allowlist (HAL, TWAI, CAN side?):"; cat "$T/u"; }
else
    bad "main/ota_glue.c does not compile against the host IDF stand-ins:"; head -5 "$T/err"
fi
for f in $(find "$CORE" -type f \( -name '*.c' -o -name '*.h' \)); do
    if code "$f" | grep -nE '#include *[<"](esp_|freertos/|nvs|driver/|hal/|soc/|host/|nimble/|sdkconfig)' > "$T/h"; then
        bad "$f (portable core) includes a platform header:"; cat "$T/h"
    fi
done
grep -Ei 'REQUIRES.*(safety_core|mock_can|hal_esp32|cn_poller|twai|ble_gatt|cn_codec)' "$CORE/CMakeLists.txt" && bad "components/cn_ota/CMakeLists.txt requires a CAN-side / BLE component"
if true; then
    for s in "$CORE"/src/*.c; do
        o="$T/$(basename "$s" .c).o"
        if "$CC" -std=c11 -O1 -c -I"$CORE/include" "$s" -o "$o" 2>"$T/err"; then
            nm -u "$o" | tr -d '\r' | awk '{print $NF}' | grep -vxE 'memcpy|memset|memcmp|__stack_chk_fail|_GLOBAL_OFFSET_TABLE_|cn_[a-z0-9_]+' > "$T/u"
            [ -s "$T/u" ] && { bad "$s references an outside symbol:"; cat "$T/u"; }
            nm -u "$o" | tr -d '\r' | awk '{print $NF}' | grep -E '^cn_' | grep -vE '^cn_(ota|sha256|sha512|ed25519)_' > "$T/u2"
            [ -s "$T/u2" ] && { bad "$s references a cn_* symbol outside the OTA core:"; cat "$T/u2"; }
        else
            bad "$s does not build on the host:"; cat "$T/err"
        fi
    done
fi

# ---------------------------------------------------------------- OTA-2 no signature bypass
code "$OC" > "$T/oc"
[ "$(cnt 'flash\.begin *\(' "$T/oc")" = 1 ] || bad "cn_ota.c must open the flash (flash.begin) exactly once"
[ "$(cnt 'flash\.activate *\(' "$T/oc")" = 1 ] || bad "cn_ota.c must activate (flash.activate) exactly once"
[ "$(cnt 'flash\.write *\(' "$T/oc")" = 1 ] || bad "cn_ota.c must write the flash (flash.write) exactly once"
[ "$(cnt 'sig_ok *= *true' "$T/oc")" = 1 ] || bad "sig_ok = true must appear exactly once"
body "$OC" do_begin "$T/b_begin"
lsig=$(firstline 'err *= *cn_ota_sig_check *\(' "$T/b_begin")
lfb=$(firstline 'flash\.begin *\(' "$T/b_begin")
lok=$(firstline 'sig_ok *= *true' "$T/b_begin")
[ -n "$lsig" ] || bad "do_begin does not run cn_ota_sig_check"
[ -n "$lfb" ] || bad "flash.begin is not inside do_begin"
[ -n "$lok" ] || bad "sig_ok = true is not inside do_begin"
if [ -n "$lsig" ] && [ -n "$lfb" ] && [ "$lsig" -gt "$lfb" ]; then bad "do_begin opens the flash before the signature check"; fi
if [ -n "$lsig" ] && [ -n "$lok" ] && [ "$lsig" -gt "$lok" ]; then bad "do_begin sets sig_ok before the signature check"; fi
awk -v a="$lsig" -v b="$lfb" 'NR > a && NR < b && /if \(err != CN_OTA_OK\)/ {f = 1} END {exit !f}' "$T/b_begin" || bad "do_begin does not stop on a failed signature check before flash.begin"
grep -qE '^[ \t]*if \(err == CN_OTA_OK && \(\(h\.flags & CN_OTA_FLAG_MOCK\) != 0u\) != o->cfg\.mock_build\) \{' "$T/b_begin" || bad "do_begin must refuse a header whose MOCK flag differs from this build (CN_OTA_ERR_MOCK_MISMATCH, round-3 L5)"
awk '/CN_OTA_FLAG_MOCK/ {m = NR} /err = CN_OTA_ERR_MOCK_MISMATCH;/ {e = NR} /err = cn_ota_sig_check *\(/ {s = NR} END {exit !(m && e && s && e > m && s > e)}' "$T/b_begin" || bad "the mock / real check must come before the signature check and set CN_OTA_ERR_MOCK_MISMATCH"
body "$OC" do_finish "$T/b_fin"
lact=$(firstline 'flash\.activate *\(' "$T/b_fin")
[ -n "$lact" ] || bad "flash.activate is not inside do_finish"
for p in '!o->sig_ok' 'memcmp\(dig, o->hdr\.sha256' 'fw_check\(o\)' 'flash\.finish *\('; do
    l=$(firstline "$p" "$T/b_fin")
    if [ -z "$l" ]; then bad "do_finish lacks the check '$p'";
    elif [ -n "$lact" ] && [ "$l" -gt "$lact" ]; then bad "do_finish activates before the check '$p'"; fi
done
awk '/err == CN_OTA_OK/ {g = NR} /flash\.activate *\(/ {if (g == 0) exit 1; exit 0}' "$T/b_fin" || bad "flash.activate is not guarded by err == CN_OTA_OK"
[ "$(cnt 'cn_ed25519_verify *\(' "$T/oc")" = 1 ] || bad "cn_ed25519_verify must be called exactly once"
body "$OC" cn_ota_sig_check "$T/b_sig"
grep -qE 'cn_ed25519_verify *\(.*\? *CN_OTA_OK *: *CN_OTA_ERR_SIGNATURE' "$T/b_sig" || bad "cn_ota_sig_check must return CN_OTA_ERR_SIGNATURE when cn_ed25519_verify fails"
[ "$(cnt 'CN_OTA_OK' "$T/b_sig")" = 1 ] || bad "cn_ota_sig_check may return CN_OTA_OK only from the cn_ed25519_verify result (a second OK path is a bypass)"
grep -E 'CN_OTA_OK' "$T/b_sig" | grep -qvE 'cn_ed25519_verify *\(' && bad "cn_ota_sig_check: CN_OTA_OK outside the cn_ed25519_verify line"
# cn_ed25519_verify: success only from the final comparison, after S < L, R canonical / not small order, A decoded strictly
body "$ED" cn_ed25519_verify "$T/b_ev"
grep -E '(^|[^A-Za-z0-9_])return([^A-Za-z0-9_]|$)' "$T/b_ev" | grep -vE '^[ \t]*return false;[ \t]*$' > "$T/r"
[ "$(wc -l < "$T/r" | tr -d ' ')" = 1 ] && grep -qE '^[ \t]*return !bytes_neq32\(sig, t\);[ \t]*$' "$T/r" || { bad "cn_ed25519_verify may return anything but false only from its final comparison 'return !bytes_neq32(sig, t);':"; cat "$T/r"; }
lsm=$(firstline 'scalarmult\(p, q, h\)' "$T/b_ev")
for p in 'if \(!scalar_canonical\(&sig\[32\]\)\) \{' 'if \(!y_canonical\(sig\) \|\| small_order_encoding\(sig\)\) \{' 'if \(!pub_decode\(q, pub\)\) \{'; do
    l=$(firstline "$p" "$T/b_ev")
    if [ -z "$l" ]; then bad "cn_ed25519_verify lacks the check '$p'";
    elif [ -z "$lsm" ] || [ "$l" -gt "$lsm" ]; then bad "cn_ed25519_verify: '$p' is not before the point arithmetic"; fi
done
body "$ED" pub_decode "$T/b_pd"
grep -qE 'if \(!y_canonical\(pub\) \|\| unpackneg\(q, pub\) != 0\) \{' "$T/b_pd" || bad "pub_decode must refuse a non-canonical or undecodable A"
grep -qE '^[ \t]*return !point_small_order\(q\);' "$T/b_pd" || bad "pub_decode must refuse an A of small order"
body "$ED" point_small_order "$T/b_so"
[ "$(cnt '^[ \t]*padd\(q, q\);' "$T/b_so")" = 3 ] || bad "point_small_order must double three times ([8]P)"
body "$ED" unpackneg "$T/b_un"
grep -qE 'if \(!neq25519\(r\[0\], gf0\) && \(p\[31\] >> 7\) != 0u\) \{' "$T/b_un" || bad "unpackneg must refuse x = 0 with the sign bit set"
body "$ED" cn_ed25519_pubkey_ok "$T/b_pk"
grep -qE 'pub_decode\(q, pub\)' "$T/b_pk" || bad "cn_ed25519_pubkey_ok must use pub_decode"
# esp_ota_* and raw flash writes only in the glue
for f in $(find "$ROOT/components" "$ROOT/main" -type f \( -name '*.c' -o -name '*.h' \) 2>/dev/null); do
    [ "$f" = "$GLUE" ] && continue
    if code "$f" | grep -nE '(^|[^A-Za-z0-9_])(esp_ota_(begin|write|write_with_offset|end|set_boot_partition|mark_app_valid_cancel_rollback)|esp_partition_(write|write_raw|erase_range)|esp_flash_write|esp_flash_erase_region|spi_flash_write|spi_flash_erase_range) *\(' > "$T/h"; then
        bad "$f writes flash / switches the boot image outside main/ota_glue.c:"; cat "$T/h"
    fi
done
code "$GLUE" > "$T/g"
[ "$(cnt 'esp_ota_set_boot_partition *\(' "$T/g")" = 1 ] || bad "esp_ota_set_boot_partition must appear exactly once (fl_activate)"
[ "$(cnt 'esp_ota_begin *\(' "$T/g")" = 1 ] || bad "esp_ota_begin must appear exactly once (fl_begin)"
body "$GLUE" fl_activate "$T/b_act"
grep -qE 'esp_ota_set_boot_partition *\(' "$T/b_act" || bad "esp_ota_set_boot_partition is not inside fl_activate"
body "$GLUE" fl_begin "$T/b_fb"
grep -qE 'p *== *run' "$T/b_fb" || bad "fl_begin must refuse the running partition"
grep -qE 'esp_ota_begin *\(' "$T/b_fb" || bad "esp_ota_begin is not inside fl_begin"
for f in $(find "$ROOT/components" "$ROOT/main" -type f \( -name '*.c' -o -name '*.h' -o -name 'Kconfig*' -o -name 'CMakeLists.txt' \) 2>/dev/null) "$ROOT/sdkconfig.defaults"; do
    if code "$f" | grep -niE '(SKIP|NO|BYPASS|IGNORE|DISABLE)_?(OTA_)?SIG|UNSIGNED_OTA|OTA_UNSIGNED|ALLOW_UNSIGNED|INSECURE_OTA|OTA_INSECURE' > "$T/h"; then
        bad "$f has a signature bypass switch:"; cat "$T/h"
    fi
done

# ---------------------------------------------------------------- OTA-3 tx_enabled refusal
body "$OC" cn_ota_hdr_check "$T/b_hc"
awk '/CN_OTA_FLAG_TX_ENABLED\) != 0u/ {f = NR} f && NR == f + 1 && /return CN_OTA_ERR_TX_ENABLED;/ {ok = 1} END {exit !ok}' "$T/b_hc" || bad "cn_ota_hdr_check must return CN_OTA_ERR_TX_ENABLED when the header flag is set"
[ "$(cnt '^[ \t]*if \(\(h->flags & CN_OTA_FLAG_TX_ENABLED\) != 0u\) \{[ \t]*$' "$T/b_hc")" = 1 ] || bad "the tx_enabled refusal must be unconditional: exactly 'if ((h->flags & CN_OTA_FLAG_TX_ENABLED) != 0u) {' (no extra condition, no key exception)"
[ "$(cnt 'CN_OTA_FLAG_TX_ENABLED' "$T/b_hc")" = 1 ] || bad "cn_ota_hdr_check uses CN_OTA_FLAG_TX_ENABLED more than once"
body "$OC" fw_check "$T/b_fw"
awk '/CN_OTA_FWI_TX_BUILT\) != 0u/ {f = NR} f && NR == f + 1 && /return CN_OTA_ERR_FWINFO;/ {ok = 1} END {exit !ok}' "$T/b_fw" || bad "fw_check must refuse an image whose fw-info says TX_BUILT"
[ "$(cnt '^[ \t]*if \(\(flags & CN_OTA_FWI_TX_BUILT\) != 0u\) \{[ \t]*$' "$T/b_fw")" = 1 ] || bad "the fw-info TX_BUILT refusal must be unconditional: exactly 'if ((flags & CN_OTA_FWI_TX_BUILT) != 0u) {'"
HAL="$ROOT/components/hal_esp32s3/src/hal_esp32s3.c"
code "$HAL" | grep -qE '^#define HAL_FWI_FLAGS \(\(unsigned\)\(HAL_REAL_TX_BUILT \? 1u : 0u\)' || bad "the fw-info TX_BUILT bit must be derived from HAL_REAL_TX_BUILT"
[ "$(code "$HAL" | grep -cE '0x43, 0x4E, 0x46, 0x57, 0x49, 0x4E, 0x46, 0x4F, 0xA5, 0x5A, 0xC3, 0x3C, 0x96, 0x69, 0x0F, 0xF0')" = 1 ] || bad "exactly one fw-info record (plain magic) must be in hal_esp32s3.c"
for f in $(find "$ROOT/components" "$ROOT/main" -type f \( -name '*.c' -o -name '*.h' \) 2>/dev/null); do
    [ "$f" = "$HAL" ] && continue
    code "$f" | grep -qiE '0x43, *0x4E, *0x46, *0x57, *0x49, *0x4E, *0x46, *0x4F, *0xA5' && bad "a second plain fw-info magic in $f (an image must hold exactly one)"
done
# round-3 M2: the hardware layer is host-compiled (mock and real stand-in config): its final _Static_assert(HAL_REAL_TX_BUILT == 0)
# fails the compile when the macro was redefined anywhere (an indented #undef / #define after the fw-info record passed every
# text check); the release gate (tools/ota_sign.py) runs this script, so such an image cannot be signed.
for cfgd in cfg_mock cfg_real; do
    # shellcheck disable=SC2086
    if ! "$CC" -std=gnu11 -D_GNU_SOURCE -O1 -Wall -Wextra -Wshadow -Wno-unused-function -c -I"$ROOT/test/fake_idf/$cfgd" $OTAINC "$HAL" -o "$T/hal_$cfgd.o" 2>"$T/err"; then
        bad "hal_esp32s3.c does not compile against the host IDF stand-ins ($cfgd); a redefinition of HAL_REAL_TX_BUILT trips its final _Static_assert:"; head -4 "$T/err"
    fi
done

# ---------------------------------------------------------------- OTA-4 keys
# A slot may wrap over several lines (the key ceremony prints the 32 bytes in two rows): the table is joined to one line before
# the slots are cut out, so the format of the file does not matter, only its content (2026-12-03).
code "$KEYS" | tr '\n\r' '  ' | grep -oE '\{ *0x[0-9a-fA-F]+ *, *\{[^}]*\} *\}' > "$T/slots"
[ "$(wc -l < "$T/slots" | tr -d ' ')" = 2 ] || bad "cn_ota_keys.c must define exactly two key slots ({ id, { key } }, the key may wrap over lines)"
ids=""
while IFS= read -r line; do
    id=$(echo "$line" | sed -E 's/^\{ *(0x[0-9a-fA-F]+).*/\1/')
    dec=$(printf '%d' "$id")
    key=$(echo "$line" | sed -E 's/^\{ *0x[0-9a-fA-F]+ *, *\{([^}]*)\}.*/\1/' | tr -d ' ')
    if [ "$dec" -ge 240 ]; then bad "production key slot uses a TEST key id ($id)"; fi
    if [ "$dec" = 0 ]; then
        echo "$key" | grep -qE '^(0|0x0+)?(,0x0+)*$' || bad "an empty slot (id 0) must hold an all-zero key"
    else
        echo "$key" | awk -F, '{exit (NF == 32) ? 0 : 1}' || bad "key id $id must have 32 key bytes"
        case " $ids " in *" $dec "*) bad "duplicate key id $id";; esac
        ids="$ids $dec"
    fi
done < "$T/slots"
TK="$ROOT/test/ota/vectors/testkeys.hex"
if [ -f "$TK" ]; then
    hex=$(grep -v '^#' "$TK" | tr -d '\n\r ')
    for k in $(echo "$hex" | cut -c3-66) $(echo "$hex" | cut -c69-132); do
        k8=$(echo "$k" | cut -c1-16)
        pat=$(echo "$k8" | sed -E 's/(..)/0x\1, */g; s/, \*$//')
        for f in $(find "$ROOT/components" "$ROOT/main" -type f 2>/dev/null); do
            if grep -qiE "$pat|$k8" "$f"; then bad "a public TEST key appears in production code: $f"; fi
        done
    done
else
    bad "missing $TK (needed to detect test keys)"
fi
for f in $(find "$ROOT/components" "$ROOT/main" -type f \( -name '*.c' -o -name '*.h' \) 2>/dev/null); do
    code "$f" | grep -qiE 'testkeys|PUBLIC TEST KEY' && bad "test-key material referenced in production code: $f"
done
[ "$(cnt '\.keys *= *cn_ota_prod_keys;' "$T/g")" = 1 ] || bad "the glue must pass cn_ota_prod_keys to the OTA core"
[ "$(grep -rhE '\.keys *=' "$ROOT/components" "$ROOT/main" --include=*.c 2>/dev/null | grep -vcE '\.keys *= *cn_ota_prod_keys;')" = 0 ] || bad "another key table is assigned in production code"
priv=$(grep -rlIE 'CARNAV-OTA-ED25519-PRIVATE-KEY' "$ROOT" 2>/dev/null | grep -vE '/tools/ota_sign\.py$|/scripts/|\.md$|/build/|/__pycache__/')
[ -z "$priv" ] || bad "a private key file is inside the repository: $priv"
# every used slot must hold a key that decodes canonically and is not of small order; the verifier must behave
if "$CC" -std=c11 -O1 -I"$CORE/include" "$ROOT/scripts/ota_keycheck.c" "$KEYS" "$OC" "$ED" "$CORE/src/cn_sha2.c" \
        -o "$T/keycheck" 2>"$T/err"; then
    "$T/keycheck" > "$T/kc.txt" 2>&1 || { bad "key table / verifier behaviour (scripts/ota_keycheck.c):"; cat "$T/kc.txt"; }
else
    bad "scripts/ota_keycheck.c does not build against this tree:"; head -5 "$T/err"
fi

# ---------------------------------------------------------------- OTA-5 partitions + rollback
SD="$ROOT/sdkconfig.defaults"
grep -qx 'CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y' "$SD" || bad "sdkconfig.defaults must set CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y"
grep -qx 'CONFIG_PARTITION_TABLE_CUSTOM=y' "$SD" || bad "sdkconfig.defaults must use the custom partition table"
grep -qx 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"' "$SD" || bad "the custom partition table must be partitions.csv"
grep -qE '^CONFIG_PARTITION_TABLE_SINGLE_APP=y' "$SD" && bad "single-app partition table still selected"
grep -qE '^CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y' "$SD" && bad "eFuse anti-rollback is irreversible: owner decision, not enabled by default"
grep -qx 'CONFIG_ESPTOOLPY_FLASHSIZE_4MB=y' "$SD" || bad "flash size assumption changed (4 MB expected)"
# round-3 M3: the task watchdog must reset the chip (IDF default: it only prints), and the panic handler must reboot
grep -qx 'CONFIG_ESP_TASK_WDT_EN=y' "$SD" || bad "sdkconfig.defaults must enable the task watchdog (CONFIG_ESP_TASK_WDT_EN=y)"
# round 4 N3: without CONFIG_ESP_TASK_WDT_INIT the TWDT is never initialised: esp_task_wdt_add() fails and PANIC=y has no effect
grep -qx 'CONFIG_ESP_TASK_WDT_INIT=y' "$SD" || bad "sdkconfig.defaults must set CONFIG_ESP_TASK_WDT_INIT=y (otherwise the task watchdog is never initialised and watches no task)"
grep -qx 'CONFIG_ESP_TASK_WDT_PANIC=y' "$SD" || bad "sdkconfig.defaults must set CONFIG_ESP_TASK_WDT_PANIC=y (a watchdog timeout must reset the chip so that a hung owner task rolls a pending image back)"
grep -qx 'CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y' "$SD" || bad "sdkconfig.defaults must set CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y (a panic reboots, it does not halt)"
tw=$(grep -E '^CONFIG_ESP_TASK_WDT_TIMEOUT_S=[0-9]+$' "$SD" | cut -d= -f2)
{ [ -n "$tw" ] && [ "$tw" -ge 2 ] && [ "$tw" -le 20 ]; } || bad "CONFIG_ESP_TASK_WDT_TIMEOUT_S must be set and between 2 and 20 s (is '$tw')"
# L7: when the release gate (or a developer) names the sdkconfig the build really used, the same rules hold for it
if [ -n "${OTA_SDKCONFIG:-}" ]; then
    if [ ! -f "$OTA_SDKCONFIG" ]; then bad "OTA_SDKCONFIG $OTA_SDKCONFIG is not a file"; else
        EF=$(tr -d '\r' < "$OTA_SDKCONFIG")
        for k in CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE CONFIG_ESP_TASK_WDT_EN CONFIG_ESP_TASK_WDT_INIT CONFIG_ESP_TASK_WDT_PANIC \
                 CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT CONFIG_PARTITION_TABLE_CUSTOM CONFIG_ESPTOOLPY_FLASHSIZE_4MB; do
            printf '%s\n' "$EF" | grep -qx "$k=y" || bad "the effective sdkconfig ($OTA_SDKCONFIG) lacks $k=y"
        done
        etw=$(printf '%s\n' "$EF" | grep -E '^CONFIG_ESP_TASK_WDT_TIMEOUT_S=[0-9]+$' | cut -d= -f2)
        { [ -n "$etw" ] && [ "$etw" -ge 2 ] && [ "$etw" -le 20 ]; } || bad "CONFIG_ESP_TASK_WDT_TIMEOUT_S of the effective sdkconfig must be set and between 2 and 20 s (is '$etw')"
        printf '%s\n' "$EF" | grep -qx 'CONFIG_PARTITION_TABLE_CUSTOM_FILENAME="partitions.csv"' || bad "the effective sdkconfig does not use partitions.csv"
        printf '%s\n' "$EF" | grep -qE '^CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y' && bad "the effective sdkconfig enables eFuse anti-rollback"
        printf '%s\n' "$EF" | grep -qE '^CONFIG_PARTITION_TABLE_SINGLE_APP=y' && bad "the effective sdkconfig selects the single-app table"
        printf '%s\n' "$EF" | grep -qE '^CONFIG_CARNAV_MOCK_CAN=y' || printf '%s\n' "$EF" | grep -qE '^# CONFIG_CARNAV_MOCK_CAN is not set' || bad "the effective sdkconfig has no CONFIG_CARNAV_MOCK_CAN choice (was it generated by this project?)"
    fi
fi
slot=$(grep -oE 'CN_OTA_SLOT_SIZE +0x[0-9a-fA-F]+' "$CORE/include/cn_ota.h" | awk '{print $2}')
awk -F, -v slot="$slot" '
    function hexnum(h,   i, c, v) { h = tolower(h); if (substr(h, 1, 2) != "0x") return h + 0
        v = 0; for (i = 3; i <= length(h); i++) { c = index("0123456789abcdef", substr(h, i, 1)) - 1; v = v * 16 + c }
        return v }
    BEGIN { np = 0 }
    /^[ \t]*#/ || NF < 5 { next }
    { for (i = 1; i <= NF; i++) gsub(/[ \t]/, "", $i)
      name[$3] = $1; off[$3] = hexnum($4); size[$3] = hexnum($5); end = off[$3] + size[$3]; if (end > max) max = end
      po[np] = hexnum($4); ps[np] = hexnum($5); pt[np] = $2; pn[np] = $1; np++ }
    END {
      e = 0
      for (i = 0; i < np; i++) for (j = i + 1; j < np; j++) if (po[j] < po[i]) {
          t = po[i]; po[i] = po[j]; po[j] = t; t = ps[i]; ps[i] = ps[j]; ps[j] = t
          t = pt[i]; pt[i] = pt[j]; pt[j] = t; t = pn[i]; pn[i] = pn[j]; pn[j] = t }
      for (i = 0; i < np; i++) {
        if (po[i] % 4096 != 0 || ps[i] % 4096 != 0) { print "OTA FAIL: partition " pn[i] " is not 4 KB aligned"; e = 1 }
        if (pt[i] == "app" && po[i] % 65536 != 0) { print "OTA FAIL: app partition " pn[i] " is not 64 KB aligned"; e = 1 }
        if (i == 0 && po[i] < 36864) { print "OTA FAIL: partition " pn[i] " overlaps the bootloader / partition table (< 0x9000)"; e = 1 }
        if (i > 0 && po[i - 1] + ps[i - 1] > po[i]) { print "OTA FAIL: partitions " pn[i - 1] " and " pn[i] " overlap"; e = 1 }
      }
      if (!("factory" in size)) { print "OTA FAIL: partitions.csv has no factory app"; e = 1 }
      if (!("ota_0" in size) || !("ota_1" in size)) { print "OTA FAIL: partitions.csv needs ota_0 and ota_1"; e = 1 }
      if (!("ota" in size) || size["ota"] != 8192) { print "OTA FAIL: partitions.csv needs otadata (data, ota, 0x2000)"; e = 1 }
      if (size["ota_0"] != hexnum(slot) || size["ota_1"] != hexnum(slot)) { print "OTA FAIL: OTA slot size differs from CN_OTA_SLOT_SIZE " slot; e = 1 }
      if (off["nvs"] != 36864 || size["nvs"] != 24576) { print "OTA FAIL: nvs must stay at 0x9000, 0x6000 (bonds survive)"; e = 1 }
      if (max > 4194304) { print "OTA FAIL: partitions exceed 4 MB"; e = 1 }
      exit e }' "$ROOT/partitions.csv" || fail=1

# ---------------------------------------------------------------- OTA-6 wiring
body "$MAIN" handle_request "$T/b_hr"
grep -qE 'ota_glue_busy *\(\)' "$T/b_hr" || bad "handle_request must refuse poll profiles during an OTA session (ota_glue_busy)"
body "$MAIN" ota_selftest "$T/b_st"
grep -qE '^[ \t]*in\.can_tx_attempts = hal_tx_refused_count\(\);[ \t]*$' "$T/b_st" || bad "the self-test must count the HAL's transmit refusals: exactly 'in.can_tx_attempts = hal_tx_refused_count();'"
[ "$(code "$MAIN" | grep -cE 'can_tx_attempts')" = 1 ] || bad "can_tx_attempts is written more than once in main.c"
grep -qE '^[ \t]*ble_gatt_health\(&bh\);' "$T/b_st" || bad "the self-test must take BLE health from ble_gatt_health (not from 'ble_gatt_start returned OK')"
for p in 'in\.ble_synced = bh\.synced;' 'in\.ble_adv_ms = bh\.adv_ms;' 'in\.ble_secure_seen = bh\.secure_seen;'; do
    grep -qE "^[ \t]*$p[ \t]*\$" "$T/b_st" || bad "ota_selftest must assign '$p' from ble_gatt_health"
done
[ "$(code "$MAIN" | grep -cE 'in\.ble_(synced|adv_ms|secure_seen) *=')" = 3 ] || bad "the BLE self-test inputs are assigned elsewhere too"
code "$BLE" > "$T/ble"
[ "$(cnt 's_synced = true;' "$T/ble")" = 1 ] || bad "ble_gatt.c must set s_synced in exactly one place"
body "$BLE" on_sync "$T/b_os"
grep -qE 's_synced = true;' "$T/b_os" || bad "the BLE host is 'synced' only inside on_sync"
grep -qE 'ota_glue_selftest_step *\(' "$T/b_st" || bad "ota_selftest must call ota_glue_selftest_step"
body "$MAIN" ota_env_post "$T/b_env"
grep -qE 'cn_fsm_post_profile *\(&g_fsm, *0\)' "$T/b_env" || bad "polling must be forced OFF while a session runs (ota_env_post)"
[ "$(cnt 'esp_ota_mark_app_valid_cancel_rollback *\(' "$T/g")" = 1 ] || bad "the image must be confirmed in exactly one place"
body "$GLUE" ota_glue_selftest_step "$T/b_gs"
grep -qE 'esp_ota_mark_app_valid_cancel_rollback *\(' "$T/b_gs" || bad "the confirmation is not inside ota_glue_selftest_step"
grep -qE 'nvs_set_u32 *\(h, *OTA_NVS_MIN' "$T/b_gs" || bad "the anti-rollback floor is not raised in ota_glue_selftest_step"
[ "$(cnt 'nvs_set_u32 *\(h, *OTA_NVS_MIN' "$T/g")" = 1 ] || bad "the anti-rollback floor is written in more than one place"
lfail=$(firstline 'CN_OTA_SELFTEST_FAIL' "$T/b_gs")
lval=$(firstline 'esp_ota_mark_app_valid_cancel_rollback' "$T/b_gs")
if [ -n "$lfail" ] && [ -n "$lval" ] && [ "$lfail" -gt "$lval" ]; then bad "ota_glue_selftest_step confirms before handling FAIL"; fi
linv=$(firstline 'esp_ota_mark_app_invalid_rollback\(\)' "$T/b_gs")
lrb=$(firstline '^[ \t]*s_reboot\(\);' "$T/b_gs")
if [ -z "$linv" ] || [ -z "$lrb" ] || [ "$lrb" -lt "$linv" ]; then bad "a failed self-test must mark the image invalid and restart through the HAL reset hook (s_reboot)"; fi
grep -qE 'esp_ota_mark_app_invalid_rollback_and_reboot' "$T/g" && bad "the rollback must not use esp_ota_mark_app_invalid_rollback_and_reboot (plain esp_restart, TXD not held)"

# ---------------------------------------------------------------- OTA-7 CONTRACT v3: FINISH / REBOOT interlocks, MTU, sleep
grep -qE '^[ \t]*bool win = o->window_open && \(int32_t\)\(now - o->window_end_ms\) < 0;' "$T/b_fin" || bad "do_finish must evaluate the window including its expiry"
lil=$(firstline '^[ \t]*uint16_t il = cn_ota_interlock_commit\(win, e\);' "$T/b_fin")
if [ -z "$lil" ]; then bad "do_finish must run cn_ota_interlock_commit(win, e)";
else
    for p in 'cn_sha256_final' 'flash\.finish *\(' 'flash\.activate *\(' 'CN_OTA_ST_VERIFYING'; do
        l=$(firstline "$p" "$T/b_fin")
        if [ -z "$l" ] || [ "$l" -lt "$lil" ]; then bad "do_finish: '$p' comes before the interlock check"; fi
    done
    awk -v a="$lil" 'NR == a + 1 && /^[ \t]*if \(il != CN_OTA_OK\) \{[ \t]*$/ {i = 1} NR > a + 1 && NR <= a + 4 && i && /^[ \t]*return;/ {r = 1} END {exit !(i && r)}' "$T/b_fin" || bad "do_finish must stop (return) when the interlock check fails"
fi
body "$OC" cn_ota_on_control "$T/b_oc"
[ "$(cnt 'reboot_due = true;' "$T/oc")" = 1 ] || bad "o->reboot_due = true must appear exactly once"
awk '/^[ \t]*bool win = o->window_open && \(int32_t\)\(now - o->window_end_ms\) < 0;/ {w = NR}
     /^[ \t]*uint16_t il = cn_ota_interlock_commit\(win, e\);/ {l = NR}
     /^[ \t]*if \(il != CN_OTA_OK\) \{/ {g = NR}
     /reboot_due = true;/ {ok = (w > 0 && l > w && g > l && NR > g && NR - l < 10); exit}
     END {exit !ok}' "$T/b_oc" || bad "REBOOT must be accepted only after cn_ota_interlock_commit(win, e) passed (window incl. expiry)"
body "$OC" cn_ota_reboot_due "$T/b_rd"
lrd=$(firstline 'cn_ota_interlock_commit\(win, e\)' "$T/b_rd")
lrt=$(firstline 'return true;' "$T/b_rd")
if [ -z "$lrd" ] || [ -z "$lrt" ] || [ "$lrt" -lt "$lrd" ]; then bad "cn_ota_reboot_due must re-check the interlocks before it returns true"; fi
grep -qE 'if \(il != CN_OTA_OK\) \{' "$T/b_rd" || bad "cn_ota_reboot_due must cancel when the interlocks fail"
body "$OC" cn_ota_interlock_session "$T/b_is"
for p in 'if \(!window_open\) \{' 'if \(v12_low\(e, CN_OTA_V12_ABORT_MV\)\) \{' 'if \(bus_active\(e\)\) \{'; do
    grep -qE "$p" "$T/b_is" || bad "cn_ota_interlock_session lacks '$p'"
done
# second review M1 (v3.1): FINISH / REBOOT / restart need V12 >= CN_OTA_V12_MIN_MV, which sits above the core's undervoltage level
body "$OC" cn_ota_interlock_commit "$T/b_ic"
grep -qE 'uint16_t il = cn_ota_interlock_session\(window_open, e\);' "$T/b_ic" || bad "cn_ota_interlock_commit must start with the session interlocks"
body "$OC" cn_ota_interlock_begin "$T/b_ib"
# 2026-12-04: no 13 V "car running" refusal, no core-asleep / bus-quiet requirement in any interlock (user decision); only bus_active (gate / polling)
for f in b_is b_ic b_ib; do
    grep -qE 'v12_running|V12_RUNNING|CN_OTA_V12_MAX|e->core_asleep|bus_quiet|car_awake|bus_rate' "$T/$f" && bad "the OTA interlocks must not refuse on a V12 upper limit, the car awake, foreign traffic or a non-quiet bus (removed 2026-12-04): $f"
done
body "$OC" cn_ota_window_close_reason "$T/b_wc"
grep -qE 'v12|core_asleep|bus_quiet|car_awake|bus_rate' "$T/b_wc" && bad "cn_ota_window_close_reason must close the window only for bus_active"
grep -qE 'if \(bus_active\(e\)\) \{' "$T/b_wc" || bad "cn_ota_window_close_reason must close the window for bus_active"
grep -qE 'if \(v12_low\(e, CN_OTA_V12_MIN_MV\)\) \{' "$T/b_is" && bad "the session interlock uses the abort floor CN_OTA_V12_ABORT_MV, not the begin floor"
grep -qE '^static bool v12_running' "$OC" && bad "v12_running must not exist (no V12 upper gate)"
grep -qE 'if \(v12_low\(e, CN_OTA_V12_MIN_MV\)\) \{' "$T/b_ic" || bad "cn_ota_interlock_commit must refuse V12 below CN_OTA_V12_MIN_MV"
grep -qE 'if \(v12_low\(e, CN_OTA_V12_MIN_MV\)\) \{' "$T/b_ib" || bad "BEGIN must refuse V12 below CN_OTA_V12_MIN_MV"
code "$MAIN" | grep -qE '^_Static_assert\(CN_OTA_V12_MIN_MV >= CN_V_UV_SLEEP_MV,' || bad "main.c must assert CN_OTA_V12_MIN_MV >= CN_V_UV_SLEEP_MV"
code "$MAIN" | grep -qE '^_Static_assert\(CN_OTA_V12_ABORT_MV >= CN_V_UV_SLEEP_MV,' || bad "main.c must assert CN_OTA_V12_ABORT_MV >= CN_V_UV_SLEEP_MV"
# the same numerically here (the assert only fires in a firmware build, not in make test)
uvs=$(grep -oE '^#define CN_V_UV_SLEEP_MV +[0-9]+' "$ROOT/components/safety_core/include/cn_config.h" | awk '{print $3}')
vmin=$(grep -oE '^#define CN_OTA_V12_MIN_MV +[0-9]+' "$CORE/include/cn_ota.h" | awk '{print $3}')
vab=$(grep -oE '^#define CN_OTA_V12_ABORT_MV +[0-9]+' "$CORE/include/cn_ota.h" | awk '{print $3}')
if [ -z "$uvs" ] || [ -z "$vmin" ] || [ -z "$vab" ] || [ "$vmin" -ne "$uvs" ] || [ "$vab" -lt "$uvs" ]; then
    bad "OTA V12 floor ($vmin mV) must equal the core undervoltage level ($uvs mV) (2026-12-04: no margin) and the abort level ($vab mV) must be >= it"
fi
# second review M2: no quiet / requested deep sleep while a session exists
# round 3 (M3, L4, L8): the hold is set once per owner loop, immediately BEFORE cn_fsm_tick, from the bounded ota_glue_hold_awake()
grep -qE 'cn_fsm_set_hold_awake' "$T/b_env" && bad "ota_env_post must not set the hold (it is set at the top of the owner loop, before cn_fsm_tick)"
[ "$(code "$MAIN" | grep -c 'cn_fsm_set_hold_awake')" = 1 ] || bad "cn_fsm_set_hold_awake must be called in exactly one place of main.c (the owner loop)"
body "$MAIN" owner_task "$T/b_ot0"
lhold=$(firstline '^[ \t]*cn_fsm_set_hold_awake\(&g_fsm, ota_glue_hold_awake\(\)\);' "$T/b_ot0")
ltick=$(firstline '^[ \t]*cn_fsm_tick\(&g_fsm\);' "$T/b_ot0")
{ [ -n "$lhold" ] && [ -n "$ltick" ] && [ "$ltick" = $((lhold + 1)) ]; } || bad "the owner loop must hold the core awake with 'cn_fsm_set_hold_awake(&g_fsm, ota_glue_hold_awake());' on the line right before cn_fsm_tick(&g_fsm)"
body "$GLUE" ota_glue_hold_awake "$T/b_hold"
for p in 's_begin_q' 'OTA_BEAT_STALE_MS' 'OTA_HOLD_MAX_MS' 's_beat_ms' 's_pending && now < CN_OTA_SELFTEST_DEADLINE_MS'; do
    grep -qE "$p" "$T/b_hold" || bad "ota_glue_hold_awake lacks '$p' (the hold must be bounded: heartbeat, session limit, trial deadline; a queued BEGIN counts)"
done
# round 4 N1 / N2: the heartbeat is read before the clock and its age is clamped; a new session (serial) restarts the hold
grep -qE 'ser != s_hold_ser' "$T/b_hold" || bad "ota_glue_hold_awake must restart the hold when the OTA task's session serial changes (back-to-back sessions)"
grep -qE 'if \(age < 0\)' "$T/b_hold" || bad "ota_glue_hold_awake must clamp a heartbeat that is newer than its own clock reading (no unsigned wrap)"
lbeat=$(firstline 'beat = s_beat_ms;' "$T/b_hold")
lnow=$(firstline 'uint32_t now = now_ms\(\);' "$T/b_hold")
{ [ -n "$lbeat" ] && [ -n "$lnow" ] && [ "$lbeat" -lt "$lnow" ]; } || bad "ota_glue_hold_awake must read the OTA heartbeat BEFORE the clock (beat = s_beat_ms; ... now = now_ms();)"
body "$GLUE" ota_glue_ble_ctl "$T/b_bc"
[ "$(cnt 's_begin_q\+\+;' "$T/b_bc")" = 1 ] || bad "ota_glue_ble_ctl must count a queued BEGIN (s_begin_q++) before it queues the write"
body "$GLUE" ota_step "$T/b_os2"
awk '/publish\(&e, now\);/ {p = NR} /s_begin_q--;/ {if (!d) d = NR} END {exit !(p && d && d > p)}' "$T/b_os2" || bad "ota_step must release the queued-BEGIN count only after publish() (s_busy shows the session first)"
grep -qE 's_beat_ms = now;' "$T/g" || bad "publish() must refresh the OTA task heartbeat (s_beat_ms)"
grep -qE 's_sess_serial\+\+;' "$T/g" || bad "publish() must bump the session serial for every new session (round 4 N2)"
# round 4 N3: no esp_task_wdt_add() result may be ignored; a failure must reach the self-test
nwa=$(cnt 'esp_task_wdt_add *\(' "$T/g")
nwr=$(cnt 'ota_glue_wdt_report\("[A-Za-z ]+", esp_task_wdt_add\(NULL\)\);' "$T/g")
{ [ "$nwa" = 1 ] && [ "$nwr" = 1 ]; } || bad "ota_glue.c: its esp_task_wdt_add(NULL) result must go through ota_glue_wdt_report() (not ignored)"
code "$MAIN" > "$T/m_code"
nwa=$(cnt 'esp_task_wdt_add *\(' "$T/m_code")
nwr=$(cnt 'ota_glue_wdt_report\("[A-Za-z ]+", esp_task_wdt_add\(NULL\)\);' "$T/m_code")
{ [ "$nwa" = 1 ] && [ "$nwr" = 1 ]; } || bad "main.c: the esp_task_wdt_add(NULL) result must go through ota_glue_wdt_report() (not ignored)"
body "$GLUE" ota_glue_selftest_step "$T/b_sts"
grep -qE 'CN_OTA_SELFTEST_PASS && s_wdt_fail' "$T/b_sts" || bad "ota_glue_selftest_step must fail a PASS when a task could not be subscribed to the task watchdog (s_wdt_fail)"
body "$GLUE" ota_glue_wdt_report "$T/b_wr"
grep -qE 's_wdt_fail = true;' "$T/b_wr" || bad "ota_glue_wdt_report must remember a failed subscription (s_wdt_fail = true)"
# round 3 M3: independent rollback timer of a PENDING_VERIFY image
body "$GLUE" wd_cb "$T/b_wd"
grep -qE 'esp_ota_mark_app_invalid_rollback *\(\)' "$T/b_wd" || bad "the rollback timer callback must mark the image invalid"
grep -qE 'esp_restart *\(\);' "$T/b_wd" || bad "the rollback timer callback must restart plainly when the owner task does not (stage 2)"
grep -qE 's_pending && !s_confirming' "$T/b_wd" || bad "the rollback timer must only act on a pending image that is not being confirmed"
body "$GLUE" wd_arm "$T/b_wa"
grep -qE 'esp_timer_start_once *\(s_wd_timer, us\)' "$T/b_wa" || bad "wd_arm must start the rollback timer"
grep -qE 'CN_OTA_SELFTEST_DEADLINE_MS \+ OTA_WD_MARGIN_MS' "$T/b_wa" || bad "the rollback timer must fire at the self-test deadline plus a margin"
code "$GLUE" | grep -qE '^#define OTA_WD_MARGIN_MS [0-9]+u$' || bad "OTA_WD_MARGIN_MS must be a plain number"
body "$GLUE" ota_glue_start "$T/b_gst"
awk '/^[ \t]*if \(s_pending\) \{/ {i = NR} i && NR == i + 1 && /wd_arm\(\);/ {ok = 1} END {exit !ok}' "$T/b_gst" || bad "ota_glue_start must arm the rollback timer when the running image is PENDING_VERIFY (if (s_pending) { wd_arm(); })"
lw=$(firstline 'wd_arm\(\);' "$T/b_gst")
lp=$(firstline 'cn_ota_fwinfo_parse' "$T/b_gst")
{ [ -n "$lw" ] && [ -n "$lp" ] && [ "$lw" -lt "$lp" ]; } || bad "ota_glue_start must record the trial state and arm the rollback timer BEFORE the fw-info parse (round-3 I3)"
grep -qE 'go = !s_wd_fired;' "$T/b_gs" || bad "ota_glue_selftest_step must not confirm an image the rollback timer already condemned"
grep -qE 'esp_timer_stop *\(s_wd_timer\)' "$T/b_gs" || bad "a confirmed image must stop the rollback timer"
FSM="$ROOT/components/safety_core/src/cn_adapter_fsm.c"
body "$FSM" step_asleep "$T/b_sa"
grep -qE 'if \(f->sleep_requested && !f->hold_awake\) \{' "$T/b_sa" || bad "a requested sleep must wait while the core is held awake"
grep -qE 'if \(quiet >= limit && !f->hold_awake\) \{' "$T/b_sa" || bad "the quiet sleep must wait while the core is held awake"
# second review L2: the OTA restart is only posted; the owner task (the HAL's single owner) runs the reset hook
body "$MAIN" ota_reboot "$T/b_or"
grep -qE 'reset_request|esp_restart' "$T/b_or" && bad "ota_reboot (OTA task) must only post the restart, not run the HAL reset hook"
body "$MAIN" owner_task "$T/b_ot"
grep -qE '^[ \t]*ota_reset_if_requested\(\);' "$T/b_ot" || bad "the owner task must execute the posted OTA restart"
body "$MAIN" ota_reset_if_requested "$T/b_rr"
grep -qE 'g_hal\.reset_request\(g_hal\.ctx\);' "$T/b_rr" || bad "the posted OTA restart must use the HAL reset hook"
body "$GLUE" ota_step "$T/b_st2"
awk '/s_reboot\(\);/ {r = NR} /esp_restart\(\);/ {e = NR} /} else \{/ {el = NR} END {exit !(r && e && el && el > r && e > el)}' "$T/b_st2" || bad "ota_step must not restart itself after posting the restart (esp_restart only without a hook)"
# second review L3: the queue holds a full window at the smallest MTU
code "$GLUE" | grep -qE '^#define OTA_Q_DEPTH \(\(CN_OTA_WINDOW_BYTES \+ CN_OTA_CHUNK_MIN_SESSION - 1u\) / CN_OTA_CHUNK_MIN_SESSION \+ 4u\)' || bad "OTA_Q_DEPTH must hold a full window of the smallest chunks (MTU 196) plus Control writes"
# second review L4: cumulative advertising time, structural OTA service check
body "$BLE" adv_set "$T/b_as"
grep -qE 's_adv_total \+= ' "$T/b_as" || bad "the advertising time must be cumulative (a connection must not reset it)"
grep -qE '^[ \t]*in\.ota_service_ok = bh\.ota_service && info_ok;' "$T/b_st" || bad "the self-test must check the OTA service structurally"
body "$OC" cn_ota_selftest_eval "$T/b_se"
grep -qE 'in->ota_service_ok' "$T/b_se" || bad "cn_ota_selftest_eval must require ota_service_ok"
body "$OC" bus_active "$T/b_ba"
grep -qE '^[ \t]*return e->gate_open \|\| e->polling;$' "$T/b_ba" || bad "bus_active must be exactly 'gate_open || polling' (2026-12-04)"
[ "$(grep -c 'return' "$T/b_ba")" = 1 ] || bad "bus_active must have a single return"
body "$OC" cn_ota_on_data "$T/b_od"
grep -qE 'n - CN_OTA_CHUNK_PREFIX > o->chunk_max' "$T/b_od" || bad "cn_ota_on_data must bound a chunk by the session's chunk_max (MTU-derived)"
grep -qE 'CN_OTA_CHUNK_MAX' "$T/b_od" && bad "cn_ota_on_data must not use the fixed CN_OTA_CHUNK_MAX"
body "$OC" resp "$T/b_rp"
grep -qE 'wr16\(&b\[12\], o->ctl_chunk_max\);' "$T/b_rp" || bad "RESP must report the chunk_max of the answered command's MTU"
[ "$(cnt 'o->chunk_max = cn_ota_chunk_max\(mtu\);' "$T/b_begin")" = 2 ] || bad "do_begin must set the session chunk_max from the MTU (new session and resume)"
grep -qE 'cn_ota_reboot_due\(&s_ota, &e, now\)' "$T/g" || bad "the OTA task must pass the current environment to cn_ota_reboot_due"
body "$GLUE" ota_glue_reset_instead_of_sleep "$T/b_ris"
grep -qE '^[ \t]*return s_pending \|\| s_activated;' "$T/b_ris" || bad "ota_glue_reset_instead_of_sleep must be 'return s_pending || s_activated;'"
grep -qE 's_activated = true;' "$T/b_act" || bad "fl_activate must record the activation (s_activated)"
if grep -qx 'CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP=y' "$SD"; then
    body "$MAIN" real_sleep "$T/b_rs"
    lr=$(firstline 'if \(ota_glue_reset_instead_of_sleep\(\) && g_hal\.reset_request != NULL\) \{' "$T/b_rs")
    lh=$(firstline 'g_hal\.reset_request\(ctx\);' "$T/b_rs")
    ls=$(firstline 's_hal_sleep\(ctx, timer_wake\);' "$T/b_rs")
    if [ -z "$lr" ] || [ -z "$lh" ] || [ -z "$ls" ] || [ "$lh" -lt "$lr" ] || [ "$ls" -lt "$lh" ]; then
        bad "with CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP=y the sleep entry (real_sleep) must reset through the HAL hook while ota_glue_reset_instead_of_sleep() (review M4)"
    fi
fi

[ $fail -eq 0 ] && echo "OTA invariants ok (isolation from CAN TX incl. preprocessed tokens and glue symbols, no signature bypass, strict Ed25519, tx_enabled refused, production keys, partitions + rollback, wiring, CONTRACT v3 interlocks / MTU / sleep)"
exit $fail
