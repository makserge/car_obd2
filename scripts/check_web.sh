#!/bin/sh
# Web UI invariants (OTA_WEB_DESIGN.md, owner additions 2026-11-30). Lint-level guards like check_ota.sh (text checks on
# comment-stripped code + a host compile with an nm allowlist); scripts/selftest_web_checks.sh proves every rule fails on a mutation.
#   WEB-1  the web code (components/cn_web, main/ota_web.*) cannot reach the CAN side: no CAN / gate / ISO-TP / FSM / HAL / TWAI
#          reference or header, no ESP-IDF header in the portable core
#   WEB-2  flash only through cn_ota: no esp_ota_* / partition / flash / NVS call in the web code, and the web code never calls the
#          cn_ota state machine itself (only the OTA task does, through ota_glue_web_*); the glue's web messages run cn_ota with
#          nothing but a link override, activation stays in ota_glue.c
#   WEB-3  window rules: opening uses cn_ota_interlock_begin, ticking cn_ota_interlock_session, at most 10 min, 3 wrong tokens,
#          constant-time token compare, token wiped when the window ends, WPA2 only in the windowed mode, 1 station
#   WEB-4  log: quiet (OFF) after every init, secrets scrubbed on the way in and when shown, the RTC debug log is only read
#   WEB-5  every HTTP request passes cn_web_handle / cn_web_upload_check / cn_web_raw_update_check (Host, Origin, token); the whole
#          feature is behind the Kconfig option CARNAV_WEB_UI (default y since 2026-12-03) and nothing of it is compiled without it
#   WEB-6  host compile of the portable sources: undefined symbols are libc + cn_ota / cn_codec only
#   WEB-8  the web page REQUESTS one batch of read-only reads (POST /api/poll, 2 s server rate limit, /api/poll/stop) only through the
#          on_poll callback; main.c turns it into the core mailbox post; the page loops every 2.5 s only while Start is on and stops
#          with the page; no other route, no transmit path
#   WEB-7  permanent mode (owner decisions 2026-12-03, OTA_WEB_DESIGN.md section 8): CN_WEB_PERMANENT only from its Kconfig option;
#          the AP is open only on an empty owner passphrase and only in the permanent glue; V12 low closes it before anything else;
#          the park hold is bounded; the raw update is gated (Host / Origin, car parked = cn_ota_interlock_commit) before a byte is
#          read, re-checked per block (cn_ota_interlock_session) and before the boot switch, and reaches the flash only through
#          ota_glue_web_raw_*; NVS in the web glue only in psk_load / psk_store (namespace "cn_web")
# WEB_ROOT (default: the repository) points at the tree to check (the self test uses scratch copies).
ROOT=${WEB_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}
CC=${CC:-gcc}
fail=0
bad() { echo "WEB FAIL: $1"; fail=1; }
WEB="$ROOT/components/cn_web"
GLUEW="$ROOT/main/ota_web.c"
GLUE="$ROOT/main/ota_glue.c"
for f in "$WEB/include/cn_web.h" "$WEB/src/cn_web_core.c" "$WEB/src/cn_web_log.c" "$WEB/src/cn_web_http.c" "$WEB/src/cn_web_up.c" \
         "$GLUEW" "$ROOT/main/ota_web.h" "$GLUE" "$ROOT/main/main.c" "$ROOT/main/Kconfig.projbuild" "$ROOT/main/CMakeLists.txt"; do
    [ -f "$f" ] || { bad "missing $f"; exit 1; }
done
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_web_chk_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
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
nostr() { sed -E 's/"(\\.|[^"\\])*"/""/g'; }          # blank string literals (the CAN / flash words may appear in strings)
body() {
    code "$1" | awk -v fn="$2" '
        !inside && $0 ~ ("^[a-zA-Z].*[ *]" fn "\\(") && $0 !~ /;[ \t]*$/ { inside = 1 }
        inside { print }
        inside && /^}/ { exit }' > "$3"
    [ -s "$3" ] || bad "function $2 not found in $1"
}

# ---------------------------------------------------------------- WEB-1 / WEB-2 isolation
FORBID='(^|[^A-Za-z0-9_])(can_tx|twai[A-Za-z0-9_]*|TWAI[A-Za-z0-9_]*|cn_can_tx_gate_submit|cn_gate_[a-z_]+|cn_isotp_[a-z_]+|can_set_mode|hal_[a-z0-9_]+|cn_hal_[a-z0-9_]+|cn_fsm_[a-z_]+|cn_mock_[a-z_]+|cn_poller_[a-z_]+|cn_hal_t|g_hal|s_hal|cn_car_awake_[a-z_]+)([^A-Za-z0-9_]|$)'
FINC='#include *[<"](cn_hal|cn_uds_gate|cn_isotp|cn_adapter_fsm|cn_car_awake|cn_mock_can|cn_poller|cn_dtab|hal_esp32s3|board_config|cn_dlog|esp_twai[a-z_]*|driver/twai|soc/[a-z0-9_/]+|hal/[a-z0-9_/]+)\.h'
FLASH='(^|[^A-Za-z0-9_])(esp_ota_[a-z_]+|esp_partition_[a-z_]+|esp_flash_[a-z_]+|spi_flash_[a-z_]+|nvs_[a-z_]+|Update|esp_image_[a-z_]+|esp_restart|esp_system_abort)([^A-Za-z0-9_]|$)'
OTACORE='(^|[^A-Za-z0-9_])(cn_ota_on_control|cn_ota_on_data|cn_ota_open_window|cn_ota_close_window|cn_ota_tick|cn_ota_init|cn_ota_reboot_due)\('
# psk_load / psk_store (the owner WiFi passphrase) and woff_load / woff_store (the owner switch, BLE Control 0x24, 2026-12-09d) of ota_web.c are the only NVS users of the web code: their lines are
# blanked before the FLASH rule (every other nvs_ / esp_ota_ / flash / restart token there still fails it)
nopsk() { awk '/^static (void|int|bool) (psk_(load|store)|woff_(load|store))\(/ {skip = 1} skip && /^}/ {skip = 0; print ""; next} { print skip ? "" : $0 }'; }
for f in $(find "$WEB" -type f \( -name '*.c' -o -name '*.h' \)) "$GLUEW" "$ROOT/main/ota_web.h"; do
    code "$f" | nostr | nopsk > "$T/c"
    if grep -nE "$FORBID" "$T/c" > "$T/h"; then bad "$f references the CAN side:"; cat "$T/h"; fi
    if grep -nE "$FINC" "$T/c" > "$T/h"; then bad "$f includes a CAN-side header:"; cat "$T/h"; fi
    if grep -nE "$FLASH" "$T/c" > "$T/h"; then bad "$f touches flash / partitions / NVS / restart (only cn_ota via ota_glue.c may):"; cat "$T/h"; fi
    if grep -nE "$OTACORE" "$T/c" > "$T/h"; then bad "$f calls the cn_ota state machine directly (only the OTA task in ota_glue.c does):"; cat "$T/h"; fi
done
for f in $(find "$WEB" -type f \( -name '*.c' -o -name '*.h' \)); do
    code "$f" | nostr > "$T/c"
    if grep -nE '#include *[<"](esp_|freertos/|driver/|nvs|lwip/|soc/|hal/)' "$T/c" > "$T/h"; then bad "$f (portable core) includes an ESP-IDF header:"; cat "$T/h"; fi
done
grep -qE 'REQUIRES cn_codec cn_ota' "$WEB/CMakeLists.txt" || bad "cn_web must require only cn_codec and cn_ota"
grep -E 'REQUIRES|PRIV_REQUIRES' "$WEB/CMakeLists.txt" | grep -qE 'safety_core|hal_|mock_can|cn_poller|ble_gatt' && bad "cn_web must not require a CAN-side component"
# the glue: the web messages reach cn_ota only through web_msg (a link override and nothing else), activation stays in fl_activate
code "$GLUE" > "$T/g"
body "$GLUE" web_msg "$T/b_wm"
grep -qE 'ew\.link_connected = true;' "$T/b_wm" && grep -qE 'ew\.link_secure = true;' "$T/b_wm" || bad "web_msg must run cn_ota with the web transport_ok (link override) as its only change to the environment"
grep -qE 'if \(s_web_owner\) \{' "$T/b_wm" || bad "web_msg must feed chunks only into a session the web transport opened (s_web_owner)"
grep -qE 's_web_owner && \(op == CN_OTA_OP_ABORT \|\| op == CN_OTA_OP_FINISH\)' "$T/b_wm" || bad "web ABORT / FINISH must need s_web_owner"
[ "$(grep -cE 'esp_ota_set_boot_partition' "$T/g")" = 1 ] || bad "ota_glue.c: esp_ota_set_boot_partition must stay exactly once (fl_activate)"
body "$GLUE" ota_glue_web_ctl "$T/b_wc"
grep -qE 'cn_ota_ctl_wellformed\(b, n\) != 0u' "$T/b_wc" || bad "ota_glue_web_ctl must check the Control message is well-formed"
grep -qE 'op != CN_OTA_OP_BEGIN && op != CN_OTA_OP_ABORT && op != CN_OTA_OP_FINISH && op != CN_OTA_OP_REBOOT' "$T/b_wc" || bad "ota_glue_web_ctl may only post BEGIN / ABORT / FINISH / REBOOT"

# ---------------------------------------------------------------- WEB-3 window rules
CORE="$WEB/src/cn_web_core.c"
code "$CORE" > "$T/core"
body "$CORE" cn_webwin_open "$T/b_open"
grep -qE 'cn_ota_interlock_begin\(gate_open, env\)' "$T/b_open" || bad "cn_webwin_open must apply the BEGIN interlocks of cn_ota (cn_ota_interlock_begin(gate_open, env))"
grep -qE 'free_heap < CN_WEB_MIN_HEAP' "$T/b_open" || bad "cn_webwin_open must refuse low memory"
li=$(grep -nE 'cn_ota_interlock_begin' "$T/b_open" | head -1 | cut -d: -f1)
ls_=$(grep -nE 'w->st = CN_WEB_ON;' "$T/b_open" | head -1 | cut -d: -f1)
{ [ -n "$li" ] && [ -n "$ls_" ] && [ "$li" -lt "$ls_" ]; } || bad "cn_webwin_open must run the interlocks BEFORE it turns the window ON"
body "$CORE" cn_webwin_tick "$T/b_tick"
grep -qE 'cn_ota_interlock_session\(true, env\)' "$T/b_tick" || bad "cn_webwin_tick must apply the session interlocks of cn_ota (bus active / car awake / V12)"
grep -qE '!gate_open' "$T/b_tick" || bad "cn_webwin_tick must close the window when its gate closes"
grep -qE 'CN_WEB_CLOSE_EXPIRED' "$T/b_tick" || bad "cn_webwin_tick must close the window on expiry"
code "$WEB/include/cn_web.h" > "$T/hdr"
grep -qE '^#define CN_WEB_WINDOW_MS +\(10u \* 60u \* 1000u\)' "$T/hdr" || bad "the WiFi window must be at most 10 minutes (CN_WEB_WINDOW_MS)"
grep -qE '^#define CN_WEB_MAX_BAD_TOKENS +3u' "$T/hdr" || bad "3 wrong tokens must lock the window (CN_WEB_MAX_BAD_TOKENS 3)"
grep -qE '^#define CN_WEB_MIN_HEAP +100000u' "$T/hdr" || bad "CN_WEB_MIN_HEAP must stay 100000"
grep -qE '^#define CN_WEB_HOST_IP +"192\.168\.4\.1"' "$T/hdr" || bad "the only accepted Host is 192.168.4.1"
body "$CORE" cn_webwin_token_check "$T/b_tok"
grep -qE 'strcmp|memcmp|strncmp|bcmp' "$T/b_tok" && bad "the token compare must be constant time (no strcmp / memcmp)"
grep -qE 'diff \|= c \^' "$T/b_tok" || bad "the token compare must accumulate the difference over every byte"
grep -qE 'CN_WEB_CLOSE_LOCKOUT' "$T/b_tok" || bad "a wrong-token count at the limit must close the window (LOCKOUT)"
body "$CORE" wipe "$T/b_wipe"
grep -qE 'memset\(w->token, 0, sizeof w->token\);' "$T/b_wipe" && grep -qE 'memset\(w->pw, 0, sizeof w->pw\);' "$T/b_wipe" || bad "wipe() must clear both the token and the passphrase"
body "$CORE" cn_webwin_close "$T/b_cl"
grep -qE 'wipe\(w\);' "$T/b_cl" || bad "a lockout must wipe the credentials at once"
body "$CORE" cn_webwin_tick "$T/b_tk2"
grep -qE 'wipe\(w\);' "$T/b_tk2" || bad "the credentials must be wiped when the window ends"
body "$CORE" cn_web_authorize "$T/b_auth"
grep -qE '!host_ok\(rq->host\)' "$T/b_auth" || bad "cn_web_authorize must check the Host"
grep -qE '!origin_ok\(rq->origin\)' "$T/b_auth" || bad "cn_web_authorize must check the Origin"
grep -qE 'cn_webwin_token_check\(w, rq->token, now\)' "$T/b_auth" || bad "cn_web_authorize must check the token"
grep -qE 'post && w->st != CN_WEB_ON' "$T/b_auth" || bad "a mutating request must be refused unless the window is ON"
code "$GLUEW" > "$T/w"
grep -qE 'WIFI_AUTH_WPA2_PSK' "$T/w" || bad "the SoftAP must be WPA2-PSK"
# owner decision 2026-12-03: open only in the permanent glue and only on an empty owner passphrase; the windowed mode is WPA2 only
[ "$(grep -cE 'WIFI_AUTH_OPEN' "$T/w")" = 1 ] || bad "WIFI_AUTH_OPEN must appear exactly once (the permanent mode's empty-passphrase case)"
grep -qE "^    wc\.ap\.authmode = pw\[0\] == '\\\\0' \? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;" "$T/w" || bad "the open AP must be exactly: wc.ap.authmode = pw[0] == (NUL) ? WIFI_AUTH_OPEN : WIFI_AUTH_WPA2_PSK;"
awk '/WIFI_AUTH_OPEN/ {exit !(p1 ~ /^#ifdef CN_WEB_PERMANENT/ || p2 ~ /^#ifdef CN_WEB_PERMANENT/)} {p2 = p1; p1 = $0}' "$T/w" || bad "the open AP must sit right inside '#ifdef CN_WEB_PERMANENT'"
grep -qE '^    wc\.ap\.authmode = WIFI_AUTH_WPA2_PSK; ' "$T/w" || bad "the windowed mode must keep 'wc.ap.authmode = WIFI_AUTH_WPA2_PSK;'"
grep -qE 'max_connection = 1;' "$T/w" || bad "the SoftAP must allow exactly one station"
grep -qE 'WIFI_MODE_AP\)' "$T/w" || bad "WiFi must run in AP mode"
grep -qE 'WIFI_MODE_(STA|APSTA)|esp_wifi_connect' "$T/w" && bad "no STA mode in v1"
grep -qE 'esp_https|mbedtls' "$T/w" && bad "no HTTPS in v1"

# ---------------------------------------------------------------- WEB-4 log
LOGC="$WEB/src/cn_web_log.c"
body "$LOGC" cn_weblog_init "$T/b_li"
grep -qE 'l->level = CN_WL_OFF;' "$T/b_li" || bad "cn_weblog_init must start quiet (level OFF)"
code "$WEB/src/cn_web_http.c" > "$T/h"
body "$WEB/src/cn_web_http.c" cn_web_init "$T/b_wi"
grep -qE 'cn_weblog_init\(&w->log\);' "$T/b_wi" || bad "cn_web_init must start the log quiet"
body "$LOGC" push "$T/b_push"
grep -qE 'cn_weblog_scrub\(l, buf, sizeof buf\)' "$T/b_push" || bad "every stored log line must be scrubbed"
body "$LOGC" passes "$T/b_pass"
grep -qE 'l->level != CN_WL_OFF' "$T/b_pass" || bad "level OFF must capture and display nothing"
code "$LOGC" > "$T/lc"
grep -qE 'cn_dlog_(push|next|reset|open|seal)' "$T/lc" && bad "the web log must only READ the core debug log"
grep -qE 'hal_log_get|hal_log_written' "$T/w" && bad "ota_web.c must not read the HAL directly (main.c passes the read-only source)"
body "$GLUEW" on_level "$T/b_ol"
grep -qE 'esp_log_level_set\("\*", m\)' "$T/b_ol" || bad "the web log level must go through esp_log_level_set (RAM only)"
grep -qE 'esp_log_level_set\("\*", s_log_default\)' "$T/w" || bad "the log level must return to the boot default when the window ends"

# ---------------------------------------------------------------- WEB-5 every request is authorised, everything behind the option
body "$GLUEW" h_any "$T/b_ha"
grep -qE 'cn_web_handle\(&s_web, &rq' "$T/b_ha" || bad "h_any must route through cn_web_handle (Host / Origin / token)"
body "$GLUEW" h_upload "$T/b_hu"
grep -qE 'cn_web_upload_check\(&s_web, rq' "$T/b_hu" || bad "h_upload must pass cn_web_upload_check before reading the body"
li=$(grep -nE 'cn_web_upload_check' "$T/b_hu" | head -1 | cut -d: -f1)
lr=$(grep -nE 'httpd_req_recv' "$T/b_hu" | head -1 | cut -d: -f1)
{ [ -n "$li" ] && [ -n "$lr" ] && [ "$li" -lt "$lr" ]; } || bad "h_upload must authorise BEFORE it reads the body"
[ "$(grep -cE 'httpd_register_uri_handler' "$T/w")" = 1 ] || bad "exactly one registration site (the wildcard handler h_any)"
grep -qE '\.handler = h_any' "$T/w" || bad "the only URI handler must be h_any"
grep -qE 'ota_glue_web_(ctl|data)' "$T/w" || bad "the upload must reach cn_ota through ota_glue_web_ctl / ota_glue_web_data"
code "$ROOT/main/Kconfig.projbuild" > "$T/kc"
awk '/config CARNAV_WEB_PERMANENT/ {f = 1; next} f && /depends on/ {print; exit} f && /^ *config / {exit}' "$T/kc" | grep -qE 'depends on CARNAV_WEB_UI' || bad "CARNAV_WEB_PERMANENT must depend on CARNAV_WEB_UI"
grep -qE 'if\(CN_WEB_UI\)' "$ROOT/main/CMakeLists.txt" && grep -qE 'CONFIG_CARNAV_WEB_UI=y\$' "$ROOT/main/CMakeLists.txt" || bad "main/CMakeLists.txt must add ota_web.c only when the sdkconfig of the build says CONFIG_CARNAV_WEB_UI=y"
awk '/if\(CN_WEB_UI\)/ {f = 1} f && /ota_web\.c/ {ok = 1} /endif/ {f = 0} END {exit !ok}' "$ROOT/main/CMakeLists.txt" || bad "ota_web.c must be listed inside the if(CN_WEB_UI) block"
[ "$(grep -c 'ota_web\.c' "$ROOT/main/CMakeLists.txt")" = 1 ] || bad "ota_web.c must be named exactly once in main/CMakeLists.txt (inside the if(CN_WEB_UI) block)"
awk '/#include "ota_web\.h"/ {if (prev !~ /CONFIG_CARNAV_WEB_UI/) exit 1} {prev = $0} END {exit 0}' "$GLUE" || bad "ota_glue.c includes ota_web.h outside CONFIG_CARNAV_WEB_UI"
awk '/#include "ota_web\.h"/ {if (prev !~ /CONFIG_CARNAV_WEB_UI/ && prev !~ /cn_web\.h/) exit 1} {prev = $0} END {exit 0}' "$ROOT/main/main.c" || bad "main.c includes ota_web.h outside CONFIG_CARNAV_WEB_UI"
# the option must not change anything in the default build: no web symbol is referenced outside an #ifdef CONFIG_CARNAV_WEB_UI
for f in "$GLUE" "$ROOT/main/main.c"; do
    awk -v file="$f" '
        /^#ifdef CONFIG_CARNAV_WEB_UI/ { depth = 1; next }
        /^#if/ && depth > 0 { depth++ }
        /^#endif/ && depth > 0 { depth--; next }
        depth == 0 && /(ota_web_|cn_web_|cn_webwin_|cn_weblog_|ota_glue_web_|s_web_owner|web_msg|web_post|g_web_)/ { print file ":" NR ": " $0; bad = 1 }
        END { exit bad }' "$f" > "$T/o" || { bad "$f uses web code outside #ifdef CONFIG_CARNAV_WEB_UI:"; head -5 "$T/o"; }
done

# ---------------------------------------------------------------- WEB-6 host compile of the portable sources
ALLOW='cn_web[a-z_0-9]*|cn_ota_[a-z0-9_]+|cn_sha(256|512)_[a-z0-9_]+|cn_sig_[a-z_]+|cn_sigstore_[a-z_]+|cn_get_u(16|32)|cn_put_u(16|32)|memcpy|memset|memcmp|strlen|strcmp|strncmp|strncpy|strchr|strcpy|snprintf|vsnprintf|__stack_chk_fail|_GLOBAL_OFFSET_TABLE_|__snprintf_chk|__vsnprintf_chk|__memcpy_chk|__memset_chk|__strcpy_chk|__strncpy_chk|cn_effective_state|cn_age_100ms'
# the windowed and the permanent build (the portable core decides by its runtime flag; the macro must not change that)
for defs in "" "-DCN_WEB_PERMANENT=1"; do
for f in "$WEB"/src/*.c; do
    # shellcheck disable=SC2086
    if "$CC" -std=c11 -O1 -Wall -Wextra -Wconversion -Wshadow -Werror $defs -I"$WEB/include" -I"$ROOT/components/cn_ota/include" \
          -I"$ROOT/components/cn_codec/include" -c "$f" -o "$T/o.o" 2>"$T/err"; then
        nm -u "$T/o.o" | tr -d '\r' | awk '{print $NF}' | grep -vxE "$ALLOW" > "$T/u"
        [ -s "$T/u" ] && { bad "$f ($defs) uses a symbol outside the allowlist (libc / cn_ota / cn_codec):"; cat "$T/u"; }
    else
        bad "$f ($defs) does not compile on the host:"; head -5 "$T/err"
    fi
done
done

# ---------------------------------------------------------------- WEB-7 permanent mode
grep -rnE '#define +CN_WEB_PERMANENT|-DCN_WEB_PERMANENT' "$ROOT/components" "$ROOT/main" > "$T/h" && { bad "CN_WEB_PERMANENT may only come from components/cn_web/CMakeLists.txt (Kconfig CARNAV_WEB_PERMANENT):"; cat "$T/h"; }
[ "$(grep -cE 'CN_WEB_PERMANENT=1' "$WEB/CMakeLists.txt")" = 1 ] || bad "components/cn_web/CMakeLists.txt must define CN_WEB_PERMANENT exactly once"
awk '/if\(CONFIG_CARNAV_WEB_PERMANENT\)/ {f = 1} f && /CN_WEB_PERMANENT=1/ {ok = 1} /endif/ {f = 0} END {exit !ok}' "$WEB/CMakeLists.txt" || bad "CN_WEB_PERMANENT must be defined only inside if(CONFIG_CARNAV_WEB_PERMANENT)"
body "$CORE" perm_tick "$T/b_pt"
lv=$(grep -nE 'if \(cn_web_v12_low\(env\)\) \{' "$T/b_pt" | head -1 | cut -d: -f1)
lo=$(grep -nE 'w->st = CN_WEB_ON;' "$T/b_pt" | head -1 | cut -d: -f1)
{ [ -n "$lv" ] && [ -n "$lo" ] && [ "$lv" -lt "$lo" ]; } || bad "perm_tick must close on low V12 (cn_web_v12_low) before anything can turn the AP on"
grep -qE '\(uint32_t\)\(now - w->awake_ms\) >= w->hold_ms' "$T/b_pt" || bad "perm_tick must end the park hold after hold_ms"
body "$CORE" cn_web_v12_low "$T/b_vl"
grep -qE 'e->v12_mv < CN_OTA_V12_ABORT_MV' "$T/b_vl" || bad "cn_web_v12_low must use the 12.0 V level of cn_ota (CN_OTA_V12_ABORT_MV)"
body "$CORE" cn_web_raw_interlock "$T/b_ri"
{ grep -qE 'cn_ota_interlock_commit\(true, e\)' "$T/b_ri" && grep -qE 'cn_ota_interlock_session\(true, e\)' "$T/b_ri"; } || bad "cn_web_raw_interlock must be cn_ota_interlock_commit / cn_ota_interlock_session"
body "$WEB/src/cn_web_http.c" cn_web_raw_update_check "$T/b_rc"
grep -qE 'cn_web_authorize\(&w->win, rq, false, now\)' "$T/b_rc" || bad "the raw update must pass cn_web_authorize (Host / Origin, AP on)"
grep -qE 'cn_web_raw_interlock\(env, true\)' "$T/b_rc" || bad "the raw update must be refused unless the car is parked (cn_web_raw_interlock(env, true))"
grep -qE 'if \(!w->win\.permanent\) \{' "$T/b_rc" || bad "the raw update must not exist in the windowed mode"
body "$GLUEW" h_raw_update "$T/b_hr"
li=$(grep -nE 'cn_web_raw_update_check\(&s_web, rq, &env, now_ms\(\), &why\)' "$T/b_hr" | head -1 | cut -d: -f1)
lr=$(grep -nE 'httpd_req_recv' "$T/b_hr" | head -1 | cut -d: -f1)
{ [ -n "$li" ] && [ -n "$lr" ] && [ "$li" -lt "$lr" ]; } || bad "h_raw_update must pass cn_web_raw_update_check BEFORE it reads the body"
grep -qE 'cn_web_raw_interlock\(&env, false\)' "$T/b_hr" || bad "h_raw_update must re-check the session interlock on every block"
lc=$(grep -nE 'cn_web_raw_interlock\(&env, true\)' "$T/b_hr" | head -1 | cut -d: -f1)
lf=$(grep -nE 'ota_glue_web_raw_finish\(\)' "$T/b_hr" | head -1 | cut -d: -f1)
{ [ -n "$lc" ] && [ -n "$lf" ] && [ "$lc" -lt "$lf" ]; } || bad "h_raw_update must re-check the commit interlock before the boot switch (ota_glue_web_raw_finish)"
grep -qE 'cn_webwin_set_permanent\(&s_web\.win' "$T/w" || bad "the permanent glue must set the core's permanent mode"
grep -qE 'ota_glue_set_web_hold\(hold\);' "$T/w" || bad "the permanent glue must hold the core awake while the AP is wanted"
grep -qE 'hold = want \|\| cn_webwin_sleep_hold\(' "$T/w" || bad "the permanent glue hold must be the AP wanted OR the page-close hold (cn_webwin_sleep_hold, 10v)"
for fn in psk_load psk_store woff_load woff_store; do
    body "$GLUEW" $fn "$T/b_$fn"
    grep -E 'nvs_open\(' "$T/b_$fn" | grep -vqE 'nvs_open\(WEB_NVS_NS,' && bad "$fn must open only the web namespace (WEB_NVS_NS)"
done
grep -qE '^#define WEB_NVS_NS "cn_web"$' "$T/w" || bad "the web NVS namespace must be cn_web"

# ---------------------------------------------------------------- WEB-8 the web page may REQUEST one batch of read-only reads (2026-12-04)
# Deliberate rule: Start / Stop on the page = POST /api/poll (+ /stop). The only way from the web code to the core is the callback
# on_poll(ctx, mode); main.c turns it into the core's mailbox post (cn_fsm_post_web_poll: any task, no CAN call). The web code itself
# stays free of every transmit / gate / FSM symbol (WEB-1 above); the core's gates and interlocks decide whether anything is sent.
HTTP="$WEB/src/cn_web_http.c"
body "$HTTP" cn_web_handle "$T/b_hd"
grep -qE 'strcmp\(p, "/api/poll"\) == 0 \|\| strcmp\(p, "/api/poll/stop"\) == 0 \|\|' "$T/b_hd" || bad "/api/poll and /api/poll/stop must be listed as POST-only routes (api_post)"
[ "$(grep -cE 'on_poll\(' "$T/b_hd")" = 1 ] || bad "cn_web_handle must call on_poll exactly once (the poll route)"
grep -qE 'w->on_poll\(w->ctx, mode\);' "$T/b_hd" || bad "the poll route must call on_poll(ctx, mode) and nothing else"
awk '/api\/poll"\) == 0 \|\| strcmp\(p, "\/api\/poll\/stop"\) == 0\) \{/ {f = 1} f && /w->on_poll\(/ {ok = 1} !f && /w->on_poll\(/ {bad = 1} END {exit !(ok && !bad)}' "$T/b_hd" || bad "on_poll may only be called inside the /api/poll route"
grep -qE 'start && w->have_poll && \(uint32_t\)\(now - w->last_poll_ms\) < CN_WEB_POLL_MIN_MS' "$T/b_hd" || bad "a start within CN_WEB_POLL_MIN_MS of the previous one must be answered busy (server side rate limit)"
grep -qE '"\{\\"ok\\":true,\\"busy\\":true\}"' "$T/b_hd" || bad "the rate limited answer must be {\"ok\":true,\"busy\":true}"
rl=$(grep -nE 'CN_WEB_POLL_MIN_MS' "$T/b_hd" | head -1 | cut -d: -f1)
cb=$(grep -nE 'w->on_poll\(w->ctx, mode\);' "$T/b_hd" | head -1 | cut -d: -f1)
{ [ -n "$rl" ] && [ -n "$cb" ] && [ "$rl" -lt "$cb" ]; } || bad "the rate limit must be checked BEFORE the callback is invoked"
grep -qE '^#define CN_WEB_POLL_MIN_MS +2000u' "$WEB/include/cn_web.h" || bad "CN_WEB_POLL_MIN_MS must stay 2000u"
grep -qE 'if \(is_static \|\| api_get\) && !get|\(api_post && !post\)|if \(api_post && !post\)' "$T/b_hd" || bad "api_post routes must refuse any method but POST"
grep -rnE 'on_poll' "$WEB/src" "$GLUEW" 2>/dev/null | grep -v 'cn_web_http.c' | grep -vE '^[^:]*ota_web\.c' > "$T/h" && { bad "on_poll may only be used by cn_web_http.c and the glue ota_web.c:"; cat "$T/h"; }
body "$GLUEW" on_poll "$T/b_op"
[ "$(grep -cE 's_poll_hook\(mode\);' "$T/b_op")" = 1 ] && [ "$(grep -oE '[a-z_]+\(' "$T/b_op" | wc -l)" -le 2 ] || bad "ota_web.c on_poll must only call the poll hook"
[ "$(grep -cE '^[ \t]*s_web\.on_poll = on_poll;' "$T/w")" = 1 ] || bad "ota_web.c must wire s_web.on_poll = on_poll exactly once"
code "$ROOT/main/main.c" > "$T/mc"
body "$ROOT/main/main.c" web_poll_hook "$T/b_wp"
grep -qE '^        cn_fsm_post_web_poll_chg\(&g_fsm\);$' "$T/b_wp" && grep -qE '^        cn_fsm_post_web_poll\(&g_fsm, mode == CN_WEB_POLL_DASH\);$' "$T/b_wp" && [ "$(grep -oE '[a-z_]+\(' "$T/b_wp" | wc -l)" -eq 3 ] || bad "web_poll_hook must be exactly the two mailbox posts cn_fsm_post_web_poll_chg(&g_fsm) / cn_fsm_post_web_poll(&g_fsm, mode == CN_WEB_POLL_DASH) (a mode that is neither is a stop)"
grep -qE '^[ \t]*ota_web_set_poll_hook\(web_poll_hook\);' "$T/mc" || bad "main.c must register web_poll_hook with ota_web_set_poll_hook"
[ "$(grep -cE 'cn_fsm_post_web_poll\(' "$T/mc")" = 1 ] && [ "$(grep -cE 'cn_fsm_post_web_poll_chg\(' "$T/mc")" = 1 ] || bad "cn_fsm_post_web_poll / cn_fsm_post_web_poll_chg must each be called from exactly one place in main.c (web_poll_hook)"
# the page: the loop runs every 2.5 s, only while Start is on, stops with the page; no other timer; no route but the known ones
HTML="$WEB/src/cn_web_html.c"
code "$HTML" > "$T/pg"
grep -qF "setTimeout(ptick,2500)" "$T/pg" || bad "the page must repeat POST /api/poll every 2.5 s (setTimeout(ptick,2500))"
grep -qF "if(!pon)return;pq(true)" "$T/pg" || bad "the page loop must run only while Start is on (pon)"
grep -qF "addEventListener('pagehide',pend)" "$T/pg" || bad "closing the page must stop the batch requests (pagehide)"
grep -qF "addEventListener('visibilitychange',function(){if(document.hidden)pend()})" "$T/pg" || bad "a hidden page must stop the batch requests (visibilitychange, 10p)"
grep -qF "if(document.hidden){pend();return}if(!pon)return;pq(true)" "$T/pg" || bad "the page loop must not post /api/poll while the page is hidden (10p)"
grep -qF "'/api/poll/stop'" "$T/pg" || bad "the page must be able to send /api/poll/stop"
grep -qE "id='ps'.*id='pt'" "$T/pg" || bad "the page must have the Start and Stop buttons"
grep -qE "only while a batch runs" "$T/pg" || bad "the page must say the data come from the car only while the batch runs"
grep -qE 'setInterval' "$T/pg" && bad "the page must not use setInterval (the poll loop has its own on / off flag)"
grep -oE "'/api/[a-z/]+" "$T/pg" | sort -u | grep -vxE "'/api/(status|values|log|log/cfg|log/set|log/clear|log/download|close|poll|poll/stop|cells|cells/check|dtc|job/cancel|ota/upload|ota/reboot|wifi/psk|bond/release)" > "$T/h" && { bad "the page uses a route outside the known list:"; cat "$T/h"; }
grep -qE "never starts" "$T/pg" && bad "stale text: the page does start a batch of read-only reads now (only through POST /api/poll)"

# ---------------------------------------------------------------- WEB-10 EV parity: profile choice, cell check, fault codes (2026-12-10h)
# Rules: a web input only SELECTS from a fixed list (INV-11): the poll profile (dash / chg), the ECU index (0 / 1 / 2) and the two job kinds. The route checks
# the value (400, nothing forwarded), then the car state (cn_web_car_awake: owner decision 2026-12-10), then the rate (2 s / 5 s), and only then calls the hook.
# The glue hook only leaves a flag (cn_webjob_request_*); the poller jobs are started by the owner task. The web code has no CAN path (WEB-1).
grep -qE 'strcmp\(p, "/api/cells/check"\) == 0 \|\| post_dtc \|\|' "$T/b_hd" || bad "/api/cells/check and POST /api/dtc must be listed as POST-only routes (api_post)"
grep -qE 'bool post_dtc = dtc_path && post;' "$T/b_hd" || bad "the fault-code write route must be POST /api/dtc only (a GET is the read-only last result)"
body "$HTTP" web_car_awake "$T/b_wca"
grep -qE 'return w->have_env && cn_web_car_awake\(&w->env\);' "$T/b_wca" || bad "web_car_awake must be have_env && cn_web_car_awake(&w->env) (nothing is asked of a car that is not awake)"
[ "$(grep -cE 'qenum\(' "$T/b_hd")" = 2 ] || bad "cn_web_handle must read exactly two query choices through qenum (p= and ecu=)"
grep -qE 'static const char \*const pw\[2\] = \{ "dash", "chg" \};' "$T/b_hd" || bad "the poll profile list must be exactly dash, chg"
grep -qE 'static const char \*const ew\[3\] = \{ "0", "1", "2" \};' "$T/b_hd" || bad "the ECU list must be exactly 0, 1, 2"
grep -qE 'if \(pc < 0\) \{' "$T/b_hd" || bad "a bad ?p= value must be refused (400) before anything is forwarded"
grep -qE 'if \(ei <= 0\) \{' "$T/b_hd" || bad "a bad or missing ?ecu= must be refused (400) before anything is forwarded"
[ "$(grep -cE 'on_job\(' "$T/b_hd")" = 1 ] || bad "cn_web_handle must call on_job exactly once (the cell check / fault-code route)"
grep -qE 'w->on_job\(w->ctx, cells \? CN_WEB_JOB_CELLS : CN_WEB_JOB_DTC, ecu\);' "$T/b_hd" || bad "the job route must call on_job(ctx, CN_WEB_JOB_CELLS | CN_WEB_JOB_DTC, ecu) and nothing else"
awk '/strcmp\(p, "\/api\/cells\/check"\) == 0 \|\| post_dtc\) \{/ {f = 1} f && /w->on_job\(/ {ok = 1} !f && /w->on_job\(/ {bad = 1} END {exit !(ok && !bad)}' "$T/b_hd" || bad "on_job may only be called inside the cell check / fault-code route"
va=$(grep -nE 'int ei = qenum\(' "$T/b_hd" | head -1 | cut -d: -f1)
aw=$(grep -nE '^        if \(!web_car_awake\(w\)\) \{$' "$T/b_hd" | head -1 | cut -d: -f1)
rl=$(grep -nE 'if \(have && \(uint32_t\)\(now - last\) < \(cells \? CN_WEB_CELLS_MIN_MS : CN_WEB_DTC_MIN_MS\)\) \{' "$T/b_hd" | head -1 | cut -d: -f1)
jc=$(grep -nE 'w->on_job\(' "$T/b_hd" | head -1 | cut -d: -f1)
{ [ -n "$va" ] && [ -n "$aw" ] && [ -n "$rl" ] && [ -n "$jc" ] && [ "$va" -lt "$aw" ] && [ "$aw" -lt "$rl" ] && [ "$rl" -lt "$jc" ]; } || bad "the job route must check the value, then the car state, then the rate, BEFORE it calls on_job"
pa=$(grep -nE 'int pc = qenum\(' "$T/b_hd" | head -1 | cut -d: -f1)
pw=$(grep -nE 'if \(!web_car_awake\(w\)\) \{ ' "$T/b_hd" | head -1 | cut -d: -f1)
pr=$(grep -nE 'w->on_poll\(w->ctx, mode\);' "$T/b_hd" | head -1 | cut -d: -f1)
{ [ -n "$pa" ] && [ -n "$pw" ] && [ -n "$pr" ] && [ "$pa" -lt "$pw" ] && [ "$pw" -lt "$pr" ]; } || bad "the Charge batch (?p=chg) must check the value and the car state BEFORE it calls on_poll"
grep -qE '^#define CN_WEB_CELLS_MIN_MS +2000u' "$WEB/include/cn_web.h" || bad "CN_WEB_CELLS_MIN_MS must stay 2000u"
grep -qE '^#define CN_WEB_DTC_MIN_MS +5000u' "$WEB/include/cn_web.h" || bad "CN_WEB_DTC_MIN_MS must stay 5000u"
grep -rnE 'on_job' "$WEB/src" "$GLUEW" 2>/dev/null | grep -v 'cn_web_http.c' | grep -vE '^[^:]*ota_web\.c' > "$T/h" && { bad "on_job may only be used by cn_web_http.c and the glue ota_web.c:"; cat "$T/h"; }
body "$GLUEW" on_job "$T/b_oj"
[ "$(grep -cE 'return s_job_hook != NULL \? s_job_hook\(kind, ecu\) : CN_WEB_JOB_NO_POLLER;' "$T/b_oj")" = 1 ] && [ "$(grep -oE '[a-z_]+\(' "$T/b_oj" | wc -l)" -le 2 ] || bad "ota_web.c on_job must only call the job hook"
[ "$(grep -cE '^[ \t]*s_web\.on_job = on_job;' "$T/w")" = 1 ] || bad "ota_web.c must wire s_web.on_job = on_job exactly once"
body "$ROOT/main/main.c" web_job_hook "$T/b_wj"
grep -qE 'cn_webjob_request_cells\(&g_wjob\)' "$T/b_wj" && grep -qE 'cn_webjob_request_dtc\(&g_wjob, ecu\)' "$T/b_wj" || bad "web_job_hook must hand the request to cn_webjob_request_cells / cn_webjob_request_dtc (a flag for the owner task)"
grep -oE '[a-z_0-9]+\(' "$T/b_wj" | sort -u | grep -vxE 'web_job_hook\(|cn_webjob_request_cells\(|cn_webjob_request_dtc\(|ota_glue_busy\(|ota_glue_pending_verify\(|ota_web_busy\(' > "$T/h" && { bad "web_job_hook calls something it must not (it only leaves a flag):"; cat "$T/h"; }
grep -qE '^[ \t]*ota_web_set_job_hook\(web_job_hook\);' "$T/mc" || bad "main.c must register web_job_hook with ota_web_set_job_hook"
# 2026-12-10l: POST /api/job/cancel (the Stop button, an ECU switch, leaving the section): no input, always allowed, only stops work
grep -qF "'/api/job/cancel'" "$T/pg" || bad "the page must be able to cancel the web job (/api/job/cancel)"
body "$HTTP" cn_web_handle "$T/b_hd2"
awk '/strcmp\(p, "\/api\/job\/cancel"\) == 0\) \{/ {f = 1; next} f && /^    }$/ {f = 0} f' "$T/b_hd2" > "$T/b_cc"
[ -s "$T/b_cc" ] && grep -qE 'w->on_cancel\(w->ctx\);' "$T/b_cc" || bad "the cancel route must call on_cancel(ctx)"
grep -qE 'on_job|on_poll|rq->query|rq->body|web_car_awake|cn_web_ota|ota_ctl' "$T/b_cc" && bad "the cancel route must take no input, start nothing and need no car state (it only stops work)"
[ "$(grep -cE 'w->on_cancel\(' "$T/b_hd2")" = 1 ] || bad "cn_web_handle must call on_cancel exactly once"
grep -rnE 'on_cancel' "$WEB/src" "$GLUEW" 2>/dev/null | grep -v 'cn_web_http.c' | grep -vE '^[^:]*ota_web\.c' > "$T/h" && { bad "on_cancel may only be used by cn_web_http.c and the glue ota_web.c:"; cat "$T/h"; }
body "$GLUEW" on_cancel "$T/b_oc"
grep -qF 's_job_hook(CN_WEB_JOB_CANCEL, 0u)' "$T/b_oc" && [ "$(grep -oE '[a-z_]+\(' "$T/b_oc" | wc -l)" -le 2 ] || bad "ota_web.c on_cancel must only call the job hook with CN_WEB_JOB_CANCEL"
[ "$(grep -cE '^[ 	]*s_web\.on_cancel = on_cancel;' "$T/w")" = 1 ] || bad "ota_web.c must wire s_web.on_cancel = on_cancel exactly once"
awk '/kind == CN_WEB_JOB_CANCEL/ {f = 1} f {print} f && /^    }$/ {exit}' "$T/b_wj" > "$T/b_wc"
grep -qE 'cn_webjob_request_dtc\(&g_wjob, CN_WJ_ECU_CANCEL\)' "$T/b_wc" || bad "web_job_hook must hand CN_WEB_JOB_CANCEL to cn_webjob_request_dtc(&g_wjob, CN_WJ_ECU_CANCEL) (a flag for the owner task)"
# the page: the cell check loop of the app (2.1 s between requests, 12 chunks, 150 s) and the only new routes
grep -qF "Math.max(0,2100-" "$T/pg" || bad "the page must keep 2.1 s between the chunk requests of the cell check"
grep -qF "ck.n>=12||" "$T/pg" || bad "the page must end the cell check after 12 chunks"
grep -qF ">150000)" "$T/pg" || bad "the page must end the cell check after 150 s"
grep -qF "'/api/dtc?ecu='+k.e" "$T/pg" || bad "the fault-code request must be /api/dtc?ecu=<button number>"
grep -qF "'?p=chg'" "$T/pg" || bad "the page must ask for the charging profile only as ?p=chg"

# ---------------------------------------------------------------- WEB-9 owner switch (BLE Control 0x24, 2026-12-09d)
# The switch reaches the web code only as a request left by the owner task (ota_web_set_owner_mode); the web task applies it through the pure
# cn_web_owner_apply with the upload / OTA guard. No HTTP route and no page code may change it (a visitor of the open AP must not lock the owner out).
body "$GLUEW" ota_web_set_owner_mode "$T/b_om"
{ grep -qE '^    s_owner_req = mode;' "$T/b_om" && [ "$(grep -oE '[a-z_]+\(' "$T/b_om" | wc -l)" -le 1 ]; } || bad "ota_web_set_owner_mode must only leave the request (s_owner_req = mode)"
grep -qE 'cn_web_owner_apply\(&s_web\.win, now, oreq, s_up_busy \|\| ota_glue_busy\(\)\)' "$T/w" || bad "the owner switch must be applied through cn_web_owner_apply with the upload / OTA busy guard"
grep -nE 'cn_webwin_set_owner|cn_web_owner_apply|owner_off|woff' "$WEB/src/cn_web_http.c" "$WEB/src/cn_web_html.c" "$WEB/src/cn_web_up.c" > "$T/h" && { bad "the HTTP / page code must not touch the owner switch:"; cat "$T/h"; }
grep -cE 'ota_web_set_owner_mode\(' "$ROOT/main/main.c" | grep -qx 1 || bad "main.c must call ota_web_set_owner_mode from exactly one place (handle_request, case CN_CTL_OP_SET_WEB)"

# ---------------------------------------------------------------- WEB-11 (10w) the firmware side of a reopen is measured: a successful AP start stores its duration (web.ap_start_ms)
grep -qE '^                    s_web\.win\.ap_start_ms = start_took;' "$GLUEW" || bad "a successful AP start must store its duration in s_web.win.ap_start_ms (10w diagnostics)"

[ $fail -eq 0 ] && echo "web invariants ok (no CAN path, flash only through cn_ota, window / token / lockout rules, quiet scrubbed log, every request authorised, everything behind CARNAV_WEB_UI)"
exit $fail
