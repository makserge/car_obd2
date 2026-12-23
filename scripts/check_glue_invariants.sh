#!/bin/sh
# MED-A, second layer. Since 2026-11-18 the glue (hal_esp32s3.c, ble_gatt.c, main.c) is ALSO compiled on the host against
# recording fakes of the IDF / NimBLE API and tested for behaviour (scripts/test_glue.sh, test/glue/). This script stays as
# an extra, cheap layer: it greps the comment-stripped glue for the invariants that the review's mutations broke. It is TEXT
# matching only and can be fooled; the behavioural tests are the real check. Every check below is proven to FAIL on a
# mutation by scripts/selftest_glue_invariants.sh.
#
# GLUE_ROOT (default: the repository) points at the tree to check, so the selftest can run it on scratch copies.
ROOT=${GLUE_ROOT:-$(cd "$(dirname "$0")/.." && pwd)}
HAL="$ROOT/components/hal_esp32s3/src/hal_esp32s3.c"
BLE="$ROOT/components/ble_gatt/src/ble_gatt.c"
MAIN="$ROOT/main/main.c"
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_glue_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
fail=0
bad() { echo "GLUE FAIL: $1"; fail=1; }

for f in "$HAL" "$BLE" "$MAIN"; do
    [ -f "$f" ] || { bad "missing $f"; exit 1; }
done

# code FILE: the file with comments removed (line numbers kept)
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
# body CODEFILE FUNC: the function definition (from its signature line at column 0 to the closing brace at column 0)
body() {
    awk -v n="$2" '
    !p && $0 ~ ("^[A-Za-z].*[ *]" n "\\(") && $0 !~ /;[ \t]*$/ { p = 1 }
    p { print }
    p && $0 == "}" { exit }' "$1"
}
count() { grep -cE "$1" "$2" 2>/dev/null || true; }   # count matching lines (0 if none)

code "$HAL" > "$T/hal.c"; code "$BLE" > "$T/ble.c"; code "$MAIN" > "$T/main.c"
LOOP='(^|[^A-Za-z0-9_])(while|for|do|goto)([^A-Za-z0-9_]|$)'

need_body() {   # need_body <codefile> <func> <outfile>
    body "$1" "$2" > "$3"
    [ -s "$3" ] || bad "function $2 not found (the checks below cannot run)"
}

# ---- 1. BLK-2: the RX callback calls the driver receive exactly once, no loop --------------------------------------
need_body "$T/hal.c" on_rx_done "$T/b_rx_done"
need_body "$T/hal.c" rx_parse "$T/b_rx_parse"
[ "$(count 'cn_rx_callback_step *\(' "$T/b_rx_done")" = 1 ] || bad "on_rx_done must call cn_rx_callback_step exactly once"
grep -qE "$LOOP" "$T/b_rx_done" && bad "on_rx_done contains a loop (BLK-2: exactly ONE receive per callback)"
grep -qE 'twai_node_receive_from_isr' "$T/b_rx_done" && bad "on_rx_done calls the driver receive directly (must go through cn_rx_callback_step)"
[ "$(count 'twai_node_receive_from_isr *\(' "$T/b_rx_parse")" = 1 ] || bad "rx_parse must call twai_node_receive_from_isr exactly once"
grep -qE "$LOOP" "$T/b_rx_parse" && bad "rx_parse contains a loop"
[ "$(count 'twai_node_receive_from_isr *\(' "$T/hal.c")" = 1 ] || bad "twai_node_receive_from_isr must appear exactly once in hal_esp32s3.c"

# ---- 2. no GPIO is driven that is not TX, the guarded standby pin or the guarded divider-enable pin ------------------
# every gpio_* call that changes a pin takes one of the allowed pin macros (or the button config struct)
grep -nE 'gpio_(set_level|set_direction|hold_en|hold_dis|reset_pin|set_pull_mode|pullup_en|pulldown_en|set_intr_type|isolate_pad|sleep_)[a-z_]* *\(' "$T/hal.c" "$T/ble.c" "$T/main.c" \
    | grep -vE 'gpio_[a-z_]+ *\( *(BOARD_CAN_TX_GPIO|BOARD_CAN_STBY_GPIO|BOARD_V12_DIV_ENABLE_GPIO|BOARD_BUTTON_GPIO) *[,)]' \
    > "$T/gpio_bad.txt"
[ -s "$T/gpio_bad.txt" ] && { bad "a gpio_* call drives a pin that is not TX, standby, divider enable or button:"; cat "$T/gpio_bad.txt"; }
grep -nE 'gpio_get_level *\(' "$T/hal.c" | grep -v 'BOARD_BUTTON_GPIO' | grep -q . && bad "gpio_get_level on a pin other than the button"
# standby and divider-enable pin code only inside "#if <MACRO> >= 0" (and for standby also not in mock builds is checked by the HAL itself)
guard_check() {   # guard_check <MACRO>
    awk -v m="$1" '
    /^[ \t]*#[ \t]*if/ { d++; g[d] = (index($0, m " >= 0") > 0); e[d] = g[d]; next }
    /^[ \t]*#[ \t]*else/ { if (d > 0) e[d] = 0; next }
    /^[ \t]*#[ \t]*elif/ { if (d > 0) e[d] = 0; next }
    /^[ \t]*#[ \t]*endif/ { if (d > 0) d--; next }
    /^[ \t]*#[ \t]*define/ { next }
    index($0, m) > 0 && $0 ~ /gpio_/ {
        ok = 0
        for (i = 1; i <= d; i++) if (e[i]) ok = 1
        if (!ok) { print FILENAME ":" NR ": " $0 }
    }' "$T/hal.c"
}
for m in BOARD_CAN_STBY_GPIO BOARD_V12_DIV_ENABLE_GPIO; do
    guard_check "$m" > "$T/guard.txt"
    [ -s "$T/guard.txt" ] && { bad "a gpio_* call on $m outside an '#if $m >= 0' block (the pin is -1 = not used):"; cat "$T/guard.txt"; }
done
[ "$(grep -cE 'gpio_[a-z_]+ *\(' "$T/ble.c" "$T/main.c" | awk -F: '{s += $2} END {print s + 0}')" = 0 ] || bad "ble_gatt.c or main.c call a gpio_* function (only the HAL may touch pins)"

# ---- 3. HIGH-3 / MED-6: no GATT attribute is reachable before the link is the single bonded identity -----------------
# 2026-11-19: the three OTA service callbacks follow the same rule (OTA_PROTOCOL.md section 3)
for fn in acc_dev acc_sta acc_ctl acc_ota_ctl acc_ota_data acc_ota_info; do
    need_body "$T/ble.c" "$fn" "$T/b_$fn"
    l=$(grep -nE 'link_ok *\(' "$T/b_$fn" | head -1 | cut -d: -f1)
    r=$(grep -nE 'acc_read_buf *\(|ble_hs_mbuf_to_flat *\(|cn_ctl_parse *\(|on_request|memcpy *\(|ble_gap_terminate *\(|ota_flat *\(|s_cfg\.ota_' "$T/b_$fn" | head -1 | cut -d: -f1)
    [ -n "$l" ] || bad "$fn does not call link_ok()"
    if [ -n "$l" ] && [ -n "$r" ] && [ "$l" -gt "$r" ]; then bad "$fn reads or writes before it calls link_ok()"; fi
done
need_body "$T/ble.c" link_ok "$T/b_link_ok"
grep -qE 's_secure' "$T/b_link_ok" || bad "link_ok() does not test s_secure"
grep -qE 'conn *== *s_conn' "$T/b_link_ok" || bad "link_ok() does not compare the connection handle"
# the link becomes secure in exactly one place: link_set(<conn>, true, ...) inside on_enc_change, after 'if (ok)'
[ "$(count 's_secure *= *true' "$T/ble.c")" = 0 ] || bad "s_secure = true written directly (only link_set(..., true, ...) in on_enc_change may make a link secure)"
[ "$(count 'link_set *\([^,]*, *true' "$T/ble.c")" = 1 ] || bad "link_set(..., true, ...) must appear exactly once (in on_enc_change)"
[ "$(count 's_secure *= *secure;' "$T/ble.c")" = 1 ] || bad "link_set must be the only writer of s_secure = secure"
need_body "$T/ble.c" on_enc_change "$T/b_enc"
grep -qE 'link_set *\([^,]*, *true' "$T/b_enc" || bad "link_set(..., true, ...) is not inside on_enc_change"
awk '/^    if \(ok\)/ {seen = 1} /link_set *\([^,]*, *true/ { if (!seen) exit 1 }' "$T/b_enc" || bad "link_set(..., true, ...) is not guarded by 'if (ok)'"
# round-3 LOW-6: a link change is written and posted inside the link lock
need_body "$T/ble.c" link_set "$T/b_ls"
grep -qE 'portENTER_CRITICAL *\( *&s_lmux *\)' "$T/b_ls" || bad "link_set must write and post the link state inside portENTER_CRITICAL(&s_lmux) (LOW-6)"
need_body "$T/ble.c" report_link "$T/b_rl"
grep -qE 'portENTER_CRITICAL *\( *&s_lmux *\)' "$T/b_rl" || bad "report_link must read and post inside portENTER_CRITICAL(&s_lmux) (LOW-6)"
# round-3 LOW-7: an unauthenticated central inside the window is held only CN_PAIR_UNENC_HOLD_MS
need_body "$T/ble.c" guard_cb "$T/b_guard"
grep -qE 'cn_pair_unenc_hold_ok *\(' "$T/b_guard" || bad "guard_cb must limit how long an unauthenticated central stays in the window (cn_pair_unenc_hold_ok, LOW-7)"
[ "$(count 'ble_addr_cmp\(&peers\[0\], &d\.peer_id_addr\) == 0' "$T/b_enc")" -ge 2 ] || bad "on_enc_change must compare the peer identity with the stored bond in BOTH branches"
grep -qE 'nb *== *1' "$T/b_enc" || bad "on_enc_change must require exactly one bond when a bond existed"
grep -oE 'access_cb *= *[a-z_]+' "$T/ble.c" | sed 's/.*= *//' | sort -u | grep -vxE 'acc_dev|acc_sta|acc_ctl|acc_ota_ctl|acc_ota_data|acc_ota_info' | grep -q . && bad "a GATT characteristic uses an access callback that is not checked here"
[ "$(count 'link_ok *\(' "$T/ble.c")" -ge 7 ] || bad "link_ok must guard every access callback"

# ---- 4. HIGH-2 + WP3 (2026-12-02): the TX frame is a static; EXACTLY ONE live transmit call, inside hal_can_tx, named &s_txf ---
grep -qE '^static twai_frame_t s_txf;' "$T/hal.c" || bad "the TX frame s_txf must be a file-scope static"
grep -qE '^static uint8_t s_txbuf\[8\];' "$T/hal.c" || bad "the TX payload buffer s_txbuf must be a file-scope static"
need_body "$T/hal.c" hal_can_tx "$T/b_tx"
body "$HAL" hal_can_tx > "$T/b_tx_raw"
[ "$(count '(twai_node_transmit|twai_transmit) *\(' "$T/b_tx")" = 1 ] || bad "hal_can_tx must hold exactly ONE live TWAI transmit call (WP3: the real transmit is built)"
[ "$(grep -o 'REAL-TX-ENABLED' "$HAL" | wc -l | tr -d ' ')" = 1 ] || bad "exactly ONE REAL-TX-ENABLED marker must be in hal_esp32s3.c"
grep -q 'REAL-TX-ENABLED' "$T/b_tx_raw" || bad "the REAL-TX-ENABLED marker must be inside hal_can_tx"
grep -q 'REAL-TX-ENABLED' "$T/hal.c" && bad "the REAL-TX-ENABLED marker must be inside a comment"
grep -qE 'twai_node_transmit *\( *s_node, *&s_txf, *0 *\)' "$T/b_tx" || bad "the live transmit must be given &s_txf (the static frame) and a zero timeout"
grep -qE 's_txf.buffer *= *s_txbuf' "$T/b_tx" || bad "s_txf.buffer must point to the static s_txbuf"
[ "$(count 'cn_txslot_release *\(' "$T/b_tx")" = 1 ] || bad "hal_can_tx must release the TX slot on exactly one path (the failed-transmit path; success releases it in on_tx_done)"
tail -2 "$T/b_tx" | head -1 | grep -qE '^[ \t]*return 0;[ \t]*$' || bad "hal_can_tx must end (just before the closing brace) with 'return 0;' on the path after a successful transmit"
[ "$(code "$HAL" | grep -cE '^#define HAL_REAL_TX_BUILT 1[ \t]*$')" = 1 ] || bad "HAL_REAL_TX_BUILT must be defined as 1 (WP3: TX is built)"
need_body "$T/hal.c" h_can_set_mode "$T/b_sm"
grep -qE 'm == CN_CAN_NORMAL && h_tx_disabled\(ctx\)' "$T/b_sm" || bad "h_can_set_mode must refuse NORMAL mode while the transmit is commented out"
grep -qE 's_hal.tx_disabled *= *h_tx_disabled;' "$T/hal.c" || bad "the HAL must register the tx_disabled hook"
need_body "$T/hal.c" h_tx_disabled "$T/b_td"
grep -qE 'return HAL_REAL_TX_BUILT == 0 \|\| \(s_fw_info\.head\[24\] & 0x01u\) == 0u;' "$T/b_td" || bad "h_tx_disabled must follow the fw-info record's TX_BUILT bit as well as the macro (round-3 M2)"
[ "$(count 'twai_frame_t +[A-Za-z_]' "$T/hal.c")" = 2 ] || bad "unexpected twai_frame_t objects: only s_txf (static) and the local RX frame in rx_parse may exist"
grep -qE 'twai_frame_t' "$T/b_rx_parse" || bad "the only local twai_frame_t must be the RX frame in rx_parse"
need_body "$T/hal.c" node_destroy "$T/b_nd"
grep -qE 'cn_txslot_release *\(' "$T/b_nd" || bad "node_destroy must release the TX slot"
need_body "$T/hal.c" on_tx_done "$T/b_txd"
grep -qE 'cn_txslot_release *\(' "$T/b_txd" || bad "on_tx_done must release the TX slot"
grep -qE 'cn_txslot_try_acquire *\(' "$T/b_tx" || bad "hal_can_tx must take the TX slot before writing the frame"

# ---- 5. INV-4 (WP3, 2026-12-02): EXACTLY ONE live call of the TWAI transmit API in the glue, and it is in hal.c --------
[ "$(count 'twai_node_transmit *\(|twai_transmit *\(' "$T/hal.c")" = 1 ] || bad "hal_esp32s3.c must hold exactly ONE live TWAI transmit call (WP3: the real transmit is built)"
[ "$(count 'twai_node_transmit *\(|twai_transmit *\(' "$T/ble.c")$(count 'twai_node_transmit *\(|twai_transmit *\(' "$T/main.c")" = 00 ] || bad "ble_gatt.c or main.c call the TWAI transmit API"

# ---- 6. HIGH-3: por comes from the reset reason, never a literal ---------------------------------------------------
grep -nE '(por|power_on_reset)[ ]*=[ ]*(true|1)([^A-Za-z0-9_]|$)' "$T/main.c" "$T/ble.c" | grep -q . && bad "a literal por/power_on_reset = true in main.c or ble_gatt.c"
[ "$(count 'bool por *= *hal_is_power_on_reset *\( *\)' "$T/main.c")" = 1 ] || bad "main.c must derive por from hal_is_power_on_reset() exactly once"
[ "$(count '\.power_on_reset *= *por[ ,}]' "$T/main.c")" = 1 ] || bad "main.c must pass por (and only por) as power_on_reset"
need_body "$T/hal.c" hal_is_power_on_reset "$T/b_por"
grep -qE 'esp_reset_reason *\( *\) *== *ESP_RST_POWERON' "$T/b_por" || bad "hal_is_power_on_reset must compare esp_reset_reason() with ESP_RST_POWERON"
grep -qE 'ESP_RST_POWERON' "$T/main.c" && bad "main.c must not interpret reset reasons itself"

# ---- 7. MED-B: the bond store is wiped with ble_store_clear, never with a NULL key ---------------------------------
grep -nE 'ble_store_util_delete_all *\([^)]*, *NULL *\)' "$T/ble.c" | grep -q . && bad "ble_store_util_delete_all with a NULL key (NULL dereference in the NimBLE store, panic)"
need_body "$T/ble.c" bonds_clear_all "$T/b_wipe"
grep -qE 'ble_store_clear *\( *\)' "$T/b_wipe" || bad "bonds_clear_all must call ble_store_clear()"
grep -qE 'bond_count' "$T/b_wipe" || bad "bonds_clear_all must re-count the bonds after the wipe"
[ "$(count 'bonds_clear_all *\(' "$T/ble.c")" -ge 4 ] || bad "bonds_clear_all must be used by on_sync, advertise and ble_gatt_delete_bond"
need_body "$T/ble.c" on_sync "$T/b_sync"
grep -qE 'cn_pair_sync_result *\(' "$T/b_sync" || bad "on_sync must decide through cn_pair_sync_result (fail closed)"

# ---- 8. HIGH-1: the fast path is the first thing app_main does, and an unknown ADC reading never counts as valid ------
need_body "$T/main.c" app_main "$T/b_app"
fp=$(grep -nE 'hal_wake_fast_path *\(' "$T/b_app" | head -1 | cut -d: -f1)
es=$(grep -nE 'hal_early_silent *\(' "$T/b_app" | head -1 | cut -d: -f1)
hi=$(grep -nE 'hal_init *\(' "$T/b_app" | head -1 | cut -d: -f1)
if [ -z "$fp" ] || [ -z "$es" ] || [ -z "$hi" ] || [ "$fp" -gt "$es" ] || [ "$fp" -gt "$hi" ]; then bad "app_main must call hal_wake_fast_path() before hal_early_silent() and hal_init()"; fi
grep -qE 'bi.hv_wake_confirmed *= *hv_confirmed' "$T/b_app" || bad "app_main must hand the fast-path result to the core (bi.hv_wake_confirmed)"
need_body "$T/hal.c" hal_wake_fast_path "$T/b_fp"
grep -qE '^ *bool valid = hal_adc_read_v12\(&mv\);' "$T/b_fp" || bad "the fast path must use the ADC read result as is (bool valid = hal_adc_read_v12(&mv))"
grep -nE '\|\| *(true|1)([^A-Za-z0-9_]|$)' "$T/hal.c" "$T/ble.c" "$T/main.c" | grep -q . && bad "a '|| true' in the glue (a check that can never fail)"
grep -qE 'CN_WAKE_FP_WAKE' "$T/b_fp" || bad "the fast path must act on CN_WAKE_FP_WAKE"
grep -qE 'esp_deep_sleep_start' "$T/b_fp" || bad "the fast path must go back to deep sleep"

# ---- 9. LOW-1 / LOW-2 / MED-C glue --------------------------------------------------------------------------------------
grep -qE 'hal_get[(][)] *-> *reset_request' "$T/main.c" && bad "the mock build must not use the real reset hook (it drives the standby pin)"
need_body "$T/hal.c" h_reset_request "$T/b_rst"
h=$(grep -nE 'hold_quiet_pins *\(' "$T/b_rst" | head -1 | cut -d: -f1); r=$(grep -nE 'esp_restart *\(' "$T/b_rst" | head -1 | cut -d: -f1)
if [ -z "$h" ] || [ -z "$r" ] || [ "$h" -gt "$r" ]; then bad "h_reset_request must hold TXD (hold_quiet_pins) before esp_restart"; fi
grep -qE 'wake_summary *= *h_wake_summary' "$T/hal.c" || bad "the HAL must register the wake_summary hook (MED-C back-off)"
need_body "$T/hal.c" sleep_period_us "$T/b_per"
grep -qE 'cn_wbo_period_s *\(' "$T/b_per" || bad "sleep_period_us must use the back-off period (cn_wbo_period_s)"
grep -qE 'cn_wbo_on_voltage *\(' "$T/b_fp" || bad "the fast path must feed its voltage sample to the back-off (cn_wbo_on_voltage)"
grep -qE 'cn_hwovr_observe *\(' "$T/b_rx_done" || bad "on_rx_done must sample the hardware overrun status (LOW-4)"
need_body "$T/main.c" cb_auth_failure "$T/b_auth"
grep -qE 'cn_fsm_post_ble_auth_failure *\(' "$T/b_auth" || bad "a BLE auth failure must reach Status last_error (cn_fsm_post_ble_auth_failure, round-2 LOW-10)"
need_body "$T/main.c" owner_task "$T/b_owner"
grep -qE 'hal_dlog_print *\(' "$T/b_owner" || bad "the owner task must print the debug log (hal_dlog_print)"

# ---- 10. 2026-12-09f (review 09e B1'): the replace window after a wake needs a physical rise of V12, never a bare "voltage confirmed" ---------------
grep -qE 'replace_wake_opens *= *cn_replace_wake_rule *\([^;]*hal_wake_rise_confirmed *\( *\)' "$T/b_app" || bad "app_main must give replace_wake_opens through cn_replace_wake_rule(..., hal_wake_rise_confirmed()) (a rest voltage of 13.2 V is no car wake)"
grep -qE 'cn_vrise_wake_step *\(' "$T/b_fp" || bad "the fast path must decide the wake rise with cn_vrise_wake_step (RTC low latch + 14.0 V)"
grep -qE 'cn_vrise_step *\(' "$T/b_owner" || bad "the owner task must run the V12 rise edge (cn_vrise_step)"
# ---- 11. 2026-12-09g (review 09f S-d): the replace window is opened ONLY by the owner task (V12 rise / car state edge), never by an HTTP route, a BLE opcode or a timer ----
n_all=$(count '(^|[^A-Za-z0-9_])ble_gatt_open_replace_window *\(' "$T/main.c")
n_own=$(count '(^|[^A-Za-z0-9_])ble_gatt_open_replace_window *\(' "$T/b_owner")
[ "$n_all" = "$n_own" ] || bad "ble_gatt_open_replace_window is called in main.c outside owner_task ($n_all calls, $n_own in owner_task)"
[ "$(count '(^|[^A-Za-z0-9_])ble_gatt_open_replace_window *\(' "$T/hal.c")" = 0 ] || bad "hal_esp32s3.c must not call ble_gatt_open_replace_window"
grep -E '(^|[^A-Za-z0-9_])ble_gatt_open_replace_window *\(' "$T/ble.c" | grep -vE '^void +ble_gatt_open_replace_window *\(' | grep -q . && bad "ble_gatt.c must not call ble_gatt_open_replace_window itself (only the definition)"
for f in $(grep -rlE 'ble_gatt_open_replace_window' --include='*.c' "$ROOT/main" "$ROOT/components" 2>/dev/null); do   # only files that mention it are comment-stripped
    case "$f" in "$HAL"|"$BLE"|"$MAIN") continue;; esac
    code "$f" | grep -qE '(^|[^A-Za-z0-9_])ble_gatt_open_replace_window *\(' && bad "ble_gatt_open_replace_window is called from $f (only owner_task in main.c may open the replace window)"
done
# ---- 12. 2026-12-10h: the RX wake (the flow control leaves within about 1 ms) and the web jobs (INV-11: no web input creates a CAN frame) --------------------
# RX wake: the interrupt only notifies the owner task (no frame is sent from there), after the wake decision; the owner task arms it only through
# hal_rx_wake_arm, waits for the notification in exactly one place (bounded), runs only the two bus steps and disarms it again.
[ "$(count 'vTaskNotifyGiveFromISR *\(' "$T/hal.c")" = 1 ] || bad "hal_esp32s3.c must hold exactly ONE vTaskNotifyGiveFromISR (the RX wake in on_rx_done)"
grep -qE 'vTaskNotifyGiveFromISR *\(' "$T/b_rx_done" || bad "on_rx_done must wake the owner task (vTaskNotifyGiveFromISR)"
grep -qE 'if \(cn_rxwake_on_frame *\(&s_rxwake\) && s_owner != NULL\) \{' "$T/b_rx_done" || bad "the RX wake must follow the wake decision cn_rxwake_on_frame (armed only while a request is outstanding)"
need_body "$T/hal.c" hal_rx_wake_arm "$T/b_wa"
grep -qE 'cn_rxwake_arm *\(&s_rxwake, on\)' "$T/b_wa" || bad "hal_rx_wake_arm must arm / disarm exactly as it is told (cn_rxwake_arm(&s_rxwake, on))"
[ "$(count '(^|[^A-Za-z0-9_])cn_rxwake_arm *\(' "$T/hal.c")" = 1 ] || bad "cn_rxwake_arm must be called only from hal_rx_wake_arm"
[ "$(count '(^|[^A-Za-z0-9_])ulTaskNotifyTake *\(' "$T/main.c")" = 1 ] || bad "main.c must wait for the RX notification in exactly one place"
[ "$(count '(^|[^A-Za-z0-9_])ulTaskNotifyTake *\(' "$T/b_owner")" = 1 ] || bad "the RX notification wait must be inside owner_task"
grep -qE 'for \(unsigned early = 0; early < 64u; early\+\+\) \{' "$T/b_owner" || bad "the early wake loop of owner_task must be bounded (at most 64 rounds per 100 ms)"
grep -qE '\(void\)hal_rx_wake_arm\(false\);' "$T/b_owner" || bad "owner_task must disarm the RX wake after the wait"
grep -qE 'hal_rx_wake_arm\(cn_gate_outstanding\(&g_fsm\.gate\)\)' "$T/b_owner" || bad "owner_task must arm the RX wake only while the gate says a request is outstanding"
# the early rounds run the two bus steps and nothing else: between the notification wait and the disarm only cn_fsm_tick / cn_poller_step
awk '/ulTaskNotifyTake *\(/ {f = 1} f && /\(void\)hal_rx_wake_arm\(false\);/ {exit} f && /[A-Za-z_0-9]+ *\(/ {print}' "$T/b_owner" | grep -oE '[A-Za-z_0-9]+ *\(' | tr -d ' (' | sort -u | grep -vxE 'ulTaskNotifyTake|cn_fsm_tick|cn_poller_step|hal_rx_wake_arm|cn_gate_outstanding|xTaskGetTickCount|if|for|while' > "$T/early.txt"
[ -s "$T/early.txt" ] && { bad "the early rounds of owner_task call more than the two bus steps:"; cat "$T/early.txt"; }
# web jobs: the poller jobs start ONLY in owner_task (the BLE handling and cn_webjob_step); the web hooks only leave flags / mailbox posts
for fn in cn_poller_cells_start cn_poller_dtc_start; do
    n_all=$(count "(^|[^A-Za-z0-9_])$fn *\\(" "$T/main.c")
    n_own=$(count "(^|[^A-Za-z0-9_])$fn *\\(" "$T/b_owner")
    [ "$n_all" = "$n_own" ] || bad "$fn is called in main.c outside owner_task ($n_all calls, $n_own in owner_task): a web hook must never start a bus job"
done
[ "$(count '(^|[^A-Za-z0-9_])cn_webjob_step *\(' "$T/main.c")" = 1 ] && [ "$(count '(^|[^A-Za-z0-9_])cn_webjob_step *\(' "$T/b_owner")" = 1 ] || bad "cn_webjob_step must be called exactly once, from owner_task"
need_body "$T/main.c" web_poll_hook "$T/b_wph"
need_body "$T/main.c" web_job_hook "$T/b_wjh"
grep -qE 'cn_webjob_step|cn_poller_|cn_isotp_|cn_gate_|hal_|cn_fsm_tick|can_tx' "$T/b_wph" && bad "web_poll_hook must only post to the core mailbox (cn_fsm_post_web_poll*)"
grep -E 'cn_[a-z_]+ *\(|hal_[a-z_]+ *\(' "$T/b_wjh" | grep -vE 'cn_webjob_request_(cells|dtc) *\(' | grep -q . && bad "web_job_hook must only leave a flag (cn_webjob_request_*): no core, gate, poller or HAL call"
[ $fail -eq 0 ] && echo "glue invariants ok (text checks of hal_esp32s3.c, ble_gatt.c, main.c; the behavioural layer is scripts/test_glue.sh)"
exit $fail
