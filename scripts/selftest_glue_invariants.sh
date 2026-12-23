#!/bin/sh
# MED-A: proof that every check of check_glue_invariants.sh FAILS on a mutation. Works on scratch copies of the three glue
# files only; the repository is never modified. A mutation that does not change the file is itself a failure (the
# selftest would otherwise "prove" nothing).
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_gst_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
fail=0
H=components/hal_esp32s3/src/hal_esp32s3.c
B=components/ble_gatt/src/ble_gatt.c
M=main/main.c

fresh() {
    rm -rf "$T/t"
    mkdir -p "$T/t/components/hal_esp32s3/src" "$T/t/components/ble_gatt/src" "$T/t/main"
    for f in $H $B $M; do cp "$ROOT/$f" "$T/t/$f"; done
}
run() { GLUE_ROOT="$T/t" sh "$ROOT/scripts/check_glue_invariants.sh" > "$T/out.txt" 2>&1; }
runtx() { TX_ROOT="$T/t" sh "$ROOT/scripts/check_hal_tx.sh" > "$T/outtx.txt" 2>&1; }
n_mut=0
# mutate <label> <file> <sed script> [expected text in the failure output] [tx = check_hal_tx.sh must fail as well]
mutate() {
    label=$1; file=$2; script=$3; want=$4; tx=$5
    n_mut=$((n_mut + 1))
    fresh
    cp "$T/t/$file" "$T/orig"
    sed -i "$script" "$T/t/$file"
    if cmp -s "$T/orig" "$T/t/$file"; then echo "GLUE SELFTEST FAIL: mutation '$label' did not change the file"; fail=1; return; fi
    if run; then echo "GLUE SELFTEST FAIL: mutation '$label' SURVIVED the glue invariant checks"; fail=1; return; fi
    if [ -n "$want" ] && ! grep -q "$want" "$T/out.txt"; then
        echo "GLUE SELFTEST FAIL: mutation '$label' failed for another reason (wanted '$want')"; cat "$T/out.txt"; fail=1
    fi
    if [ "$tx" = "tx" ] && runtx; then echo "GLUE SELFTEST FAIL: mutation '$label' SURVIVED check_hal_tx.sh (INV-4)"; fail=1; fi
}

fresh
if ! run; then echo "GLUE SELFTEST FAIL: the unmutated tree must pass"; cat "$T/out.txt"; exit 1; fi
if ! runtx; then echo "GLUE SELFTEST FAIL: check_hal_tx.sh must pass on the unmutated tree"; cat "$T/outtx.txt"; exit 1; fi

mutate "RX callback loops over the FIFO" $H 's|(void)cn_rx_callback_step(&s_ring, rx_parse, h);|(void)cn_rx_callback_step(\&s_ring, rx_parse, h); while (rx_parse(h, 0)) { }|' "contains a loop"
mutate "RX callback bypasses the single-receive step" $H 's|(void)cn_rx_callback_step(&s_ring, rx_parse, h);|rx_parse(h, 0);|' "cn_rx_callback_step exactly once"
mutate "second driver receive call" $H 's|^static bool on_tx_done|static void extra_rx(twai_node_handle_t h) { twai_frame_t f = { 0 }; (void)twai_node_receive_from_isr(h, \&f); }\nstatic bool on_tx_done|' "exactly once in hal_esp32s3.c"
mutate "standby = -1 path drives GPIO0" $H 's|^    (void)standby;|    gpio_set_level(0, 1);|' "not TX, standby"
mutate "standby code no longer guarded" $H 's|^#if BOARD_CAN_STBY_GPIO >= 0 \&\& !defined(CONFIG_CARNAV_MOCK_CAN).*|#if 1|' "outside an '#if BOARD_CAN_STBY_GPIO >= 0'"
mutate "divider-enable pin driven unguarded" $H 's|^#if BOARD_V12_DIV_ENABLE_GPIO >= 0$|#if 1|' "BOARD_V12_DIV_ENABLE_GPIO"
mutate "GPIO call in ble_gatt.c" $B '$a\
static void evil(void) { gpio_set_level(BOARD_CAN_TX_GPIO, 0); }' "call a gpio_"
mutate "GATT Control write skips the bond check" $B 's|    if (!link_ok(conn)) {|    if (0) {|' "does not call link_ok"
mutate "GATT status read skips the bond check" $B '/^static int acc_sta/,/^}/s|    if (!link_ok(c)) {|    if (0) {|' "acc_sta does not call link_ok"
mutate "GATT read before the check" $B '/^static int acc_dev/,/^}/s|^    if (!link_ok(c)) {|    (void)acc_read_buf(ctxt, s_devinfo, sizeof s_devinfo);\n    if (!link_ok(c)) {|' "before it calls link_ok"
mutate "link_ok ignores the secure flag" $B 's|return s_secure \&\& conn == s_conn;|return conn == s_conn;|' "s_secure"
mutate "link_ok ignores the connection handle" $B 's|return s_secure \&\& conn == s_conn;|return s_secure;|' "connection handle"
mutate "ENC_CHANGE accepts any bonded peer" $B 's|ok = nb == 1 \&\& ble_addr_cmp(&peers\[0\], &d.peer_id_addr) == 0;|ok = nb >= 1;|' "BOTH branches"
mutate "ENC_CHANGE ignores the bond count" $B 's|ok = nb == 1 \&\& ble_addr_cmp|ok = ble_addr_cmp|' "exactly one bond"
mutate "link made secure on connect" $B 's|link_set(ev->connect.conn_handle, false, true);|link_set(ev->connect.conn_handle, true, true);|' "exactly once"
mutate "s_secure written directly" $B '/case BLE_GAP_EVENT_CONNECT:/,/break;/s|            s_mtu = 23;|            s_mtu = 23; s_secure = true;|' "written directly"
mutate "s_secure set without the policy decision" $B 's|^    if (ok) {$|    if (1) {|' "if (ok)"
mutate "dangling TX pointer (stack copy of the frame)" $H 's|twai_node_transmit(s_node, &s_txf, 0)|twai_node_transmit(s_node, \&local_frame, 0)|' "static frame"
mutate "TX frame is a local" $H 's|^static twai_frame_t s_txf;|twai_frame_t s_txf;|' "file-scope static"
mutate "extra local frame in hal_can_tx" $H 's|^    memcpy(s_txbuf, f->data, f->len);|    twai_frame_t shadow = s_txf; (void)shadow;\n    memcpy(s_txbuf, f->data, f->len);|' "unexpected twai_frame_t"
mutate "TX slot not released by node_destroy" $H '/the node is gone: a pending transmit/d' "node_destroy must release"
mutate "TX slot not released by on_tx_done" $H '/^static bool on_tx_done/,/^}/{/cn_txslot_release/d}' "on_tx_done must release"
mutate "TX slot not taken" $H '/^static int hal_can_tx/,/^}/{/cn_txslot_try_acquire/d}' "take the TX slot"
mutate "transmit call outside hal_can_tx" $H '$a\
static int evil_tx(void) { return (int)twai_node_transmit(s_node, \&s_txf, 0); }' "live TWAI transmit call" tx
mutate "por = true in main.c" $M 's|bool por = hal_is_power_on_reset();|bool por = true;|' "por"
mutate "power_on_reset literal in the BLE config" $M 's|\.power_on_reset = por,|.power_on_reset = true,|' "power_on_reset"
mutate "hal_is_power_on_reset returns a constant" $H 's|return esp_reset_reason() == ESP_RST_POWERON;|return true;|' "hal_is_power_on_reset must compare"
mutate "fast path skipped" $M 's|^    (void)hal_wake_fast_path(&hv_confirmed);|    ;|' "before hal_early_silent"
mutate "fast path after hal_init" $M 's|^    (void)hal_wake_fast_path(&hv_confirmed);|    ;|; s|^    esp_err_t e = hal_init();|    esp_err_t e = hal_init(); (void)hal_wake_fast_path(\&hv_confirmed);|' "before hal_early_silent"
mutate "failed ADC read treated as valid" $H 's|bool valid = hal_adc_read_v12(&mv);|bool valid = hal_adc_read_v12(\&mv) \|\| true;|' "ADC read result as is"
mutate "bond store wiped with a NULL key" $B 's|int rc = ble_store_clear();|int rc = ble_store_util_delete_all(BLE_STORE_OBJ_TYPE_PEER_SEC, NULL);|' "NULL key"
mutate "wipe does not re-count" $B '/^static bool bonds_clear_all/,/^}/s|bond_count(NULL)|0|' "re-count"
mutate "on_sync assumes the wipe worked" $B 's|cn_sync_result_t sr = cn_pair_sync_result(attempted, cleared_ok, nb, s_cfg.repair_gesture);|cn_sync_result_t sr = { 0, 0, s_cfg.repair_gesture };|' "cn_pair_sync_result"
mutate "mock build uses the real reset hook" $M 's|g_hal.reset_request = mock_reset;|g_hal.reset_request = hal_get()->reset_request;|' "real reset hook"
mutate "reset hook does not hold TXD" $H '/^static void h_reset_request/,/^}/{/hold_quiet_pins/d}' "hold TXD"
mutate "poll period ignores the back-off" $H 's|s_ = (uint64_t)cn_wbo_period_s(&c, &w);|s_ = (uint64_t)CONFIG_CARNAV_WAKE_POLL_PERIOD_S;|' "back-off period"
mutate "fast path ignores voltage steps" $H 's|(void)cn_wbo_on_voltage(&wc, &w, first_mv);|(void)wc;|' "cn_wbo_on_voltage"
mutate "wake summary hook not registered" $H 's|    s_hal.wake_summary = h_wake_summary;||' "wake_summary hook"
mutate "hardware overrun not sampled" $H 's|cn_hwovr_observe(|cn_hwovr_noop(|' "hardware overrun"
# WP3 (2026-12-02): the real transmit is built in (REAL-TX-ENABLED, exactly one live call, inside hal_can_tx)
mutate "transmit disabled again (the live call commented out)" $H 's|^    if (twai_node_transmit(s_node, &s_txf, 0) != ESP_OK) {|    // if (twai_node_transmit(s_node, \&s_txf, 0) != ESP_OK) {|' "exactly ONE" tx
mutate "a second live transmit call appears (in h_can_set_mode)" $H 's|^        s_tx_refused++;$|        s_tx_refused++; (void)twai_node_transmit(s_node, \&s_txf, 0);|' "exactly ONE" tx
mutate "transmit hidden after code on one line" $M 's|^    hal_early_silent();|    hal_early_silent(); twai_transmit(0, 0);|' "call the TWAI transmit API" tx
mutate "REAL-TX-ENABLED marker missing" $H 's|REAL-TX-ENABLED|TX-ON-NOTE|' "REAL-TX-ENABLED marker" tx
mutate "second REAL-TX-ENABLED marker" $H '$a\
/* REAL-TX-ENABLED */' "exactly ONE REAL-TX-ENABLED" tx
mutate "marker outside a comment" $H 's|/\* REAL-TX-ENABLED:|/* TX ON:|; s|    if (!cn_txslot_try_acquire(&s_txslot)) {|    if (!cn_txslot_try_acquire(\&s_txslot)) { const char *m_ = "REAL-TX-ENABLED"; (void)m_;|' "inside a comment" tx
mutate "live call no longer names the static frame" $H 's|    if (twai_node_transmit(s_node, &s_txf, 0) != ESP_OK) {|    if (twai_node_transmit(s_node, \&tmp, 0) != ESP_OK) {|' "static frame"
mutate "hal_can_tx no longer releases the slot on a failed transmit" $H '/^static int hal_can_tx/,/^}/{/cn_txslot_release(&s_txslot);/d}' "release the TX slot"
mutate "hal_can_tx no longer ends with return 0 on success" $H '/^static int hal_can_tx/,/^}/s|^    return 0;$|    return -1;|' "return 0"
mutate "NORMAL mode no longer refused" $H 's|if (m == CN_CAN_NORMAL \&\& h_tx_disabled(ctx)) {|if (0) {|' "refuse NORMAL"
mutate "NORMAL mode refusal back on the macro only (round-3 M2)" $H 's|if (m == CN_CAN_NORMAL \&\& h_tx_disabled(ctx)) {|if (m == CN_CAN_NORMAL \&\& HAL_REAL_TX_BUILT == 0) {|' "refuse NORMAL"
mutate "h_tx_disabled ignores the fw-info record (round-3 M2)" $H 's/ || (s_fw_info.head\[24\] \& 0x01u) == 0u;/;/' "fw-info record" tx
mutate "HAL_REAL_TX_BUILT set to 0 while the call stays live" $H 's|^#define HAL_REAL_TX_BUILT 1|#define HAL_REAL_TX_BUILT 0|' "HAL_REAL_TX_BUILT" tx
mutate "tx_disabled hook not registered" $H '/s_hal.tx_disabled = h_tx_disabled;/d' "tx_disabled hook" tx
# round-2 / round-3 LOW items fixed on 2026-11-18
mutate "link state posted outside the lock" $B '/^static void link_set/,/^}/{/portENTER_CRITICAL(&s_lmux);/d}' "LOW-6"
mutate "re-post reads outside the lock" $B '/^static void report_link(void)/,/^}/{/portENTER_CRITICAL(&s_lmux);/d}' "LOW-6"
mutate "unauthenticated central held for the whole window" $B 's| \&\& cn_pair_unenc_hold_ok(s_conn_ms, now_ms())||' "LOW-7"
mutate "BLE auth failure only logged" $M 's|cn_fsm_post_ble_auth_failure(&g_fsm);|hal_event(CN_EV_ERROR, CN_ERR_BLE_AUTH);|' "LOW-10"
mutate "debug log never printed" $M '/hal_dlog_print(8);/d' "hal_dlog_print"
# 2026-12-09f (review 09e B1'): the physical-wake rule of the replace window
mutate "replace window opens on any voltage-confirmed timer wake" $M 's/replace_wake_opens = cn_replace_wake_rule(bi.wake == CN_WAKE_CAN, bi.wake == CN_WAKE_TIMER, bi.hv_wake_confirmed, hal_wake_rise_confirmed()),/replace_wake_opens = bi.wake == CN_WAKE_CAN || (bi.wake == CN_WAKE_TIMER \&\& bi.hv_wake_confirmed),/' "rest voltage"
mutate "fast path without the rise rule" $H 's|s_rise_wake = cn_vrise_wake_step(&latch, have_first, first_mv, last_mv, r == CN_WAKE_FP_WAKE);|s_rise_wake = r == CN_WAKE_FP_WAKE;|' "cn_vrise_wake_step"
mutate "no run-time V12 rise edge" $M 's|bool rose = cn_vrise_step(&vrise, now, vv, st.v12_mv);|bool rose = false;|' "cn_vrise_step"
# 2026-12-09g (review 09f S-d): the replace window is opened only from owner_task
mutate "replace window opened from app_main" $M 's|^void app_main(void)$|void cn_x_open(void) { ble_gatt_open_replace_window(1000u); } void app_main(void)|' "outside owner_task"
mutate "replace window opened from the HAL" $H 's|^bool hal_wake_fast_path(bool \*hv_confirmed)$|void cn_x_open(void) { ble_gatt_open_replace_window(1u); } bool hal_wake_fast_path(bool *hv_confirmed)|' "hal_esp32s3.c must not call"

# 2026-12-10h: the RX wake and the web jobs (INV-11)
mutate "RX wake not guarded by the wake decision" $H 's|if (cn_rxwake_on_frame(&s_rxwake) \&\& s_owner != NULL) {|if (s_owner != NULL) {|' "cn_rxwake_on_frame"
mutate "second RX notification" $H '$a\
static void evil_wake(void) { BaseType_t hp = pdFALSE; vTaskNotifyGiveFromISR(s_owner, \&hp); }' "exactly ONE vTaskNotifyGiveFromISR"
mutate "RX wake always armed" $H 's|(void)cn_rxwake_arm(&s_rxwake, on);|(void)cn_rxwake_arm(\&s_rxwake, true);|' "arm / disarm exactly"
mutate "RX wake armed from another place" $H '$a\
static void evil_arm(void) { (void)cn_rxwake_arm(\&s_rxwake, true); }' "only from hal_rx_wake_arm"
mutate "early wake loop unbounded" $M 's|early < 64u|1|' "bounded"
mutate "RX wake never disarmed" $M 's|(void)hal_rx_wake_arm(false);||' "disarm"
mutate "RX wake armed without an outstanding request" $M 's|hal_rx_wake_arm(cn_gate_outstanding(&g_fsm.gate))|hal_rx_wake_arm(true)|g' "outstanding"
mutate "early rounds do more than the two bus steps" $M 's|^                cn_fsm_tick(&g_fsm);             /\* drains the ring: the flow control leaves from here \*/|                cn_fsm_tick(\&g_fsm); ble_gatt_repost_link();|' "more than the two bus steps"
mutate "web job hook starts the cell job itself" $M 's|cn_webjob_request_cells(&g_wjob)|(cn_poller_cells_start(\&g_cpoller, \&g_cell) ? 0 : 1)|' "outside owner_task"
mutate "web job hook starts the DTC read itself" $M 's|cn_webjob_request_dtc(&g_wjob, ecu)|(cn_poller_dtc_start(\&g_cpoller, ecu) ? 0 : 1)|' "outside owner_task"
mutate "job step called from the poll hook" $M 's|^    if (mode == CN_WEB_POLL_CHG) {|    cn_webjob_step(\&g_wjob, 0);\n    if (mode == CN_WEB_POLL_CHG) {|' "cn_webjob_step must be called exactly once"
mutate "job hook posts to the core" $M 's|^    int r = kind == CN_WEB_JOB_CELLS|    cn_fsm_post_web_poll(\&g_fsm, true);\n    int r = kind == CN_WEB_JOB_CELLS|' "only leave a flag"
mutate "poll hook reaches the poller" $M 's|^        cn_fsm_post_web_poll_chg(&g_fsm);|        cn_fsm_post_web_poll_chg(\&g_fsm); cn_poller_enqueue(\&g_cpoller, 0);|' "only post to the core mailbox"

[ $fail -eq 0 ] && echo "glue invariant selftest ok ($n_mut mutations, every check fails on its mutation; the TX mutations also fail check_hal_tx.sh)"
exit $fail
