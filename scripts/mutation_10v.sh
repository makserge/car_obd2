#!/bin/sh
# 2026-12-16 (10v) mutation check (the page close must not let the adapter deep-sleep while the car is awake: root cause of the 10u "AP back only after 10 min 30 s with reset_raw 8 /
# wake_cause 2"; 0x84 diagnostics; restart / sleep texts in /api/status): every mutation is applied to a scratch copy and the NEW test must FAIL on it.
# The repository is never modified.
#   (1) no page-close sleep hold (the 10u defect)   (2) the hold survives a low 12 V   (3) the hold survives the owner switch off   (4) the hold ignores the radio-awake level (car asleep never sleeps)
#   (5) (10w) the lockout hold is shortened by the 5 s grace   (6) glue: hold = want only   (7) wake text of reset 8 wrong
#   (8) sleep text loses the timer wake   (9) ble.ctl last84 not in the status   (10) the parser refusal counter does not count   (11) the stop age is not stamped
#
# Usage: sh scripts/mutation_10v.sh    (needs gcc; run through WSL on Windows)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10v_$$)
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
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10V FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
}
run_web() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO \
        -DCN_OTA_VEC_DIR="\"$T/r/test/ota/vectors\"" \
        -Icomponents/cn_web/include -Icomponents/cn_ota/include -Icomponents/cn_codec/include -Itest \
        components/cn_web/src/*.c components/cn_ota/src/cn_ota.c components/cn_ota/src/cn_sha2.c components/cn_ota/src/cn_ed25519.c \
        components/cn_codec/src/*.c test/cn_test.c test/web/test_web.c -o build/cn_web_tests >/dev/null 2>&1 && ./build/cn_web_tests "$1" 2>&1 | tail -1)
}
run_poller() {
    (cd "$T/r" && sh test/poller/run.sh "$1" 2>&1 | tail -1)
}
run_glue() {
    o=$(cd "$T/r" && sh scripts/test_glue.sh "$1" 2>&1)
    case "$o" in
        *"GLUE TESTS FAILED"*) echo "1 failed (glue: $(printf '%s' "$o" | grep -c 'ASSERT') assert lines)" ;;
        *"1 tests, 0 failed"*) echo " 0 failed" ;;
        *) echo "glue run broke" ;;
    esac
}
run_check_web() {
    (cd "$T/r" && sh scripts/check_web.sh >/dev/null 2>&1 && echo " 0 failed" || echo "1 failed (check_web.sh)")
}
expect_killed() {
    n=$((n + 1))
    case "$2" in
        *" 0 failed"*) echo "MUTATION10V FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10V FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10V FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}

CORE=components/cn_web/src/cn_web_core.c
HDR=components/cn_web/include/cn_web.h
JSON=components/cn_web/src/cn_web_json.c
FSM=components/safety_core/src/cn_adapter_fsm.c
BLE=components/ble_gatt/src/ble_gatt.c
TST=web_perm_page_close_hold
TJ=web_status_json_restart
fresh
expect_clean "page close hold" "$(run_web $TST)"
expect_clean "status texts" "$(run_web $TJ)"
expect_clean "glue refusal counters" "$(run_glue ble_control_refusals)"

fresh; mutate $CORE 's/    return w->permanent \&\& w->awake_prev \&\& /    return 0 \&\& w->permanent \&\& w->awake_prev \&\& /' &&
    expect_killed "(1) no page-close sleep hold (the 10u defect)" "$(run_web $TST)"
fresh; mutate $CORE 's/ \&\& !w->v12_low_cand \&\& !(w->owner_off/ \&\& !(w->owner_off/' &&
    expect_killed "(2) the hold survives a low 12 V" "$(run_web $TST)"
fresh; mutate $CORE 's/ \&\& !(w->owner_off \&\& !w->once) \&\&/ \&\&/' &&
    expect_killed "(3) the hold survives the owner switch off" "$(run_web $TST)"
fresh; mutate $CORE 's/    return w->permanent \&\& w->awake_prev \&\& /    return w->permanent \&\& /' &&
    expect_killed "(4) the hold ignores the radio-awake level" "$(run_web $TST)"
fresh; mutate $HDR 's/#define CN_WEB_LOCKOUT_HOLD_MS   (10u \* 60u \* 1000u)/#define CN_WEB_LOCKOUT_HOLD_MS   (10u * 60u * 1000u - CN_WEB_GRACE_MS)/' &&
    expect_killed "(5) 10w: the lockout hold shortened by the grace (the 10v value; the page close itself is now a radio restart)" "$(run_web web_perm_level_reopen_while_awake)"
fresh; mutate main/ota_web.c 's/hold = want || cn_webwin_sleep_hold(&s_web.win);/hold = want;/' &&
    expect_killed "(6) glue: hold = AP wanted only" "$(run_check_web)"
fresh; mutate $JSON 's/case 8: s = in->wake_cause == 2u ? "deep sleep, woke by the timer"/case 8: s = in->wake_cause == 2u ? "deep sleep"/' &&
    expect_killed "(7) wake text of reset 8 / timer" "$(run_web $TJ)"
fresh; mutate $JSON 's/", timer wake armed"/", CAN wake only"/' &&
    expect_killed "(8) sleep text loses the timer wake" "$(run_web $TJ)"
fresh; mutate $JSON 's/        js(&j, in->ble_ctl_last);/        js(\&j, "");/' &&
    expect_killed "(9) ble.ctl last84 not in the status" "$(run_web $TJ)"
fresh; mutate $BLE 's/                if (s_ctl_n84 < 0xFFFFu) {/                if (0) {/' &&
    expect_killed "(10) the 0x84 refusal counter does not count" "$(run_glue ble_control_refusals)"
fresh; mutate $FSM 's/^    f->last_stop_ms = f->now;$/    f->last_stop_ms = 0u;/' &&
    expect_killed "(11) the stop age is not stamped" "$(run_poller batch_dtc_0x04)"

[ $fail -eq 0 ] && echo "mutation check 10v ok ($n mutations killed, the clean tree passes)"
exit $fail
