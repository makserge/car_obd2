#!/bin/sh
# 2026-12-14 (10r) mutation check (car_locked_or_sleeping gate, stop rules on the answers, web awake rules, wake edge): every mutation is applied to a scratch copy
# and the NEW tests must FAIL on it. The repository is never modified.
#   (1) no gate on a web Start (core)   (2) no gate on a BLE batch request (core)   (3) the stop mask has no lock bit   (4) a request is not withdrawn (opens late)
#   (5) 13.0 V constant   (6) no latch on a low reading   (7) no latch on the fall rule   (8) no recovery hold   (9) the bypass is always on   (10) no fail-closed on no reading
#   (11) silent-ECU rule removed   (12) first-NRC rule removed   (13) OBC not exempt   (14..16) codec: 0x01 / 0x03 / 0x04 not refused
#   (17) HTTP: no gate on plain Start   (18) HTTP: no gate on cells / dtc   (19) web awake counts 13 V again   (20) the radio evidence leaks into the request guard
#   (21) wake edge swallowed again   (22) low 12 V closes on one sample   (23) the lock gate of the core is not set in the glue (BLE ctx)
#
# Usage: sh scripts/mutation_10r.sh    (needs gcc; run through WSL on Windows)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10r_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
CC=${CC:-gcc}
fail=0
n=0
fresh() {
    rm -rf "$T/r"; mkdir -p "$T/r"
    (cd "$ROOT" && tar cf - components main scripts test protocol 2>/dev/null) | (cd "$T/r" && tar xf -)
    mkdir -p "$T/r/build"
}
mutate() {   # mutate <file> <sed script>
    cp "$T/r/$1" "$T/orig"
    sed -i "$2" "$T/r/$1"
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10R FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
}
run_main() {
    (cd "$T/r" && INC="-Icomponents/safety_core/include -Icomponents/mock_can/include -Icomponents/hal_esp32s3/include -Icomponents/ble_gatt/include -Itest" &&
     $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO -DCN_SRC_DIR="\"$T/r/components/safety_core/src\"" $INC \
         components/safety_core/src/*.c components/mock_can/src/*.c test/*.c -o build/cn_tests >/dev/null 2>&1 && ./build/cn_tests "$1" 2>&1 | tail -1)
}
run_codec() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO -Icomponents/cn_codec/include -Itest \
        components/cn_codec/src/*.c test/cn_test.c test/codec/test_codec.c -o build/cn_codec_tests >/dev/null 2>&1 && ./build/cn_codec_tests "$1" 2>&1 | tail -1)
}
run_web() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO -DCN_OTA_VEC_DIR="\"$T/r/test/ota/vectors\"" \
        -Icomponents/cn_web/include -Icomponents/cn_ota/include -Icomponents/cn_codec/include -Itest components/cn_web/src/*.c components/cn_ota/src/cn_ota.c \
        components/cn_ota/src/cn_sha2.c components/cn_ota/src/cn_ed25519.c components/cn_codec/src/*.c test/cn_test.c test/web/test_web.c -o build/cn_web_tests >/dev/null 2>&1 &&
     ./build/cn_web_tests "$1" 2>&1 | tail -1)
}
run_poller() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO \
        -Icomponents/safety_core/include -Icomponents/mock_can/include -Icomponents/cn_codec/include -Icomponents/cn_poller/include -Icomponents/cn_poller/mock \
        -Icomponents/hal_esp32s3/include -Itest -Itest/poller components/safety_core/src/*.c components/mock_can/src/*.c components/cn_codec/src/*.c \
        components/cn_poller/src/*.c components/cn_poller/mock/cn_poller_mock_table.c main/real_dtab.c test/cn_test.c test/poller/penv.c test/poller/test_poller.c \
        -o build/cn_poller_tests >/dev/null 2>&1 && ./build/cn_poller_tests "$1" 2>&1 | tail -1)
}
expect_killed() {   # expect_killed <label> <output of a run>
    n=$((n + 1))
    case "$2" in
        *" 0 failed"*) echo "MUTATION10R FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10R FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10R FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}

FSM=components/safety_core/src/cn_adapter_fsm.c
LG=components/safety_core/src/cn_lockgate.c
CFG=components/safety_core/include/cn_config.h
CTL=components/cn_codec/src/cn_codec_ctl.c
HTTP=components/cn_web/src/cn_web_http.c
CORE=components/cn_web/src/cn_web_core.c
fresh
expect_clean "lock core tests" "$(run_main lock_)"
expect_clean "stop rule core tests" "$(run_main stop_)"
expect_clean "lock codec test" "$(run_codec codec_control_lock_gate)"
expect_clean "lock web tests" "$(run_web web_lock_gate)"
expect_clean "wake web tests" "$(run_web web_perm_)"
expect_clean "lock poller test" "$(run_poller webjob_lock_gate)"

fresh; mutate $FSM 's/    if (on \&\& cn_lockgate_state(&f->lg, f->now) != CN_LG_OPEN) {/    if (0) {/' &&
    expect_killed "(1) no gate on a web Start" "$(run_main lock_)"
fresh; mutate $FSM 's/    if (profile != (uint8_t)CN_PROFILE_OFF \&\& cn_lockgate_state(&f->lg, f->now) != CN_LG_OPEN) {/    if (0) {/' &&
    expect_killed "(2) no gate on a BLE batch request" "$(run_main lock_)"
fresh; mutate $FSM 's/^    if (cn_lockgate_state(&f->lg, now) != CN_LG_OPEN) {$/    if (0) {/' &&
    expect_killed "(3) the stop mask has no lock bit (core)" "$(run_main lock_)"
fresh; mutate $LG 's/^    if (g->no_reading) {/    if (1) { return CN_LG_OPEN; } if (g->no_reading) {/' &&
    expect_killed "(3b) the gate never closes (real poller, web jobs, charge batch)" "$(run_poller webjob_lock_gate)"
fresh; mutate $FSM 's/        if (lgs != CN_LG_OPEN \&\& f->profile != (uint8_t)CN_PROFILE_OFF) {/        if (0) {/' &&
    expect_killed "(4) a request is not withdrawn (opens late)" "$(run_main lock_)"
fresh; mutate $CFG 's/#define CN_LOCK_V_BLOCK_MV      13700u/#define CN_LOCK_V_BLOCK_MV      13000u/' &&
    expect_killed "(5) 13.0 V constant" "$(run_main lock_)"
fresh; mutate $LG 's/^    if (g->low) {/    if (0) {/' &&
    expect_killed "(6) no latch on a low reading" "$(run_main lock_)"
fresh; mutate $LG 's/^        g->latched = true;      \/\* fell by more than 1 V within 30 s \*\//        (void)0;/' &&
    expect_killed "(7) no latch on the fall rule" "$(run_main lock_)"
fresh; mutate $CFG 's/#define CN_LOCK_CLEAR_HOLD_MS   2000u/#define CN_LOCK_CLEAR_HOLD_MS   1u/' &&
    expect_killed "(8) no recovery hold (the latch clears after 1 ms)" "$(run_main lock_)"
fresh; mutate $LG 's/^    if (cn_lockgate_charge_evidence(g, now)) {/    if (1 || cn_lockgate_charge_evidence(g, now)) {/' &&
    expect_killed "(9) the charging bypass is always on" "$(run_main lock_)"
fresh; mutate $LG 's/^    if (g->no_reading) {/    if (0) {/' &&
    expect_killed "(10) no reading does not fail closed" "$(run_main lock_)"
fresh; mutate $FSM 's/            f->stop_silent = true;                  \/\* 10r:/            (void)0;                                \/\* 10r:/' &&
    expect_killed "(11) the silent-ECU stop rule is gone" "$(run_main stop_)"
fresh; mutate $FSM 's/            f->stop_nrc = true;/            (void)0;/' &&
    expect_killed "(12) the first-NRC stop rule is gone" "$(run_main stop_)"
fresh; mutate $FSM 's/            !(f->tbl->ecus\[ecu\].req_id == CN_OBC_REQ_ID \&\& !f->tbl->ecus\[ecu\].ext)) {/            true) {/' &&
    expect_killed "(13) the OBC is not exempt" "$(run_main stop_)"
fresh; mutate $CTL 's/            if (c->car_locked) {/            if (0) {/' &&
    expect_killed "(14) BLE 0x01 with a profile is not refused" "$(run_codec codec_control_lock_gate)"
fresh; mutate $CTL 's/        if (c->car_locked) {/        if (0) {/' &&
    expect_killed "(15) BLE 0x03 is not refused" "$(run_codec codec_control_lock_gate)"
fresh; mutate $CTL 's/        if (!state_ok || c->car_locked) {/        if (!state_ok) {/' &&
    expect_killed "(16) BLE 0x04 is not refused" "$(run_codec codec_control_lock_gate)"
fresh; mutate $HTTP '0,/            if (web_locked(w)) {/s//            if (0) {/' &&
    expect_killed "(17) HTTP: no gate on plain Start" "$(run_web web_lock_gate)"
fresh; mutate $HTTP 's/^        if (web_locked(w)) {$/        if (0) {/' &&
    expect_killed "(18) HTTP: no gate on cells / dtc" "$(run_web web_lock_gate)"
fresh; mutate $CORE 's/    return e->car_awake || e->polling || e->gate_open || e->bus_rate_1s >= CN_OTA_BUS_ACTIVE_FPS;/    return e->car_awake || e->polling || e->gate_open || e->bus_rate_1s >= CN_OTA_BUS_ACTIVE_FPS || (e->v12_valid \&\& e->v12_mv >= CN_OTA_V12_RUNNING_MV);/' &&
    expect_killed "(19) the web awake rule counts 13 V again" "$(run_web web_perm_wake_sources)"
fresh; mutate $CORE 's/    return e->car_awake || e->polling || e->gate_open || e->bus_rate_1s >= CN_OTA_BUS_ACTIVE_FPS;/    return e->car_awake || e->polling || e->gate_open || e->bus_rate_1s >= CN_OTA_BUS_ACTIVE_FPS || (e->v12_valid \&\& e->car_seen \&\& !e->lock_gate);/' &&
    expect_killed "(20) the radio evidence is a request guard" "$(run_web web_)"
fresh; mutate $CORE 's/    bool keep_edge = w->reason == CN_WEB_CLOSE_V12_LOW || w->reason == CN_WEB_CLOSE_PARKED;/    bool keep_edge = false;/' &&
    expect_killed "(21a) the wake edge is swallowed in the closing grace" "$(run_web web_perm_wake_edge)"
fresh; mutate $CORE 's/            w->awake_prev = false;                           \/\* 10r (F1): the first awake tick/            (void)0;                                         \/\* 10r (F1): the first awake tick/' &&
    expect_killed "(21b) the wake edge is swallowed while the 12 V is low" "$(run_web web_perm_wake_edge)"
fresh; mutate components/cn_web/include/cn_web.h 's/#define CN_WEB_V12_LOW_HOLD_MS   3000u/#define CN_WEB_V12_LOW_HOLD_MS   1u/' &&
    expect_killed "(22) the AP closes on one low sample" "$(run_web web_perm_v12_low_needs)"
fresh; mutate main/main.c 's/    c->car_locked = cn_fsm_lock_gate(&g_fsm) != 0u;/    c->car_locked = false;/' &&
    { out=$(cd "$T/r" && sh scripts/test_glue.sh main_lock_gate 2>&1 | grep -E "FAILED|tests, " | head -3); n=$((n + 1))
      case "$out" in *FAILED*|*failed*) echo "mutation killed: (23) the BLE context never says car_locked  ($out)" ;; *) echo "MUTATION10R FAIL: (23) SURVIVED ($out)"; fail=1 ;; esac; }

[ $fail -eq 0 ] && echo "mutation check 10r ok ($n mutations killed, the clean tree passes)"
exit $fail
