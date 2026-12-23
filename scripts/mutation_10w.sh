#!/bin/sh
# 2026-12-17 (10w) mutation check (the page close is a radio restart while the car is radio-awake: root cause of the 10v / 17c "AP back only 10 min 6 .. 22 s after
# POST /api/close"; rate limit 30 s; the lockout keeps its own 10 min; asleep / 12 V low / owner off unchanged; reopen diagnostics): every mutation is applied to a
# scratch copy and a test must FAIL on it. The repository is never modified.
#   (1) no rate limit   (2) the rate limit is ignored by the level / wake edge   (3) the page close keeps the 10 min hold (the 10v defect)   (4) rate limit 60 s
#   (5) rate limit 10 s   (6) the reopen does not stamp the open time   (7) the boot open does not stamp the open time   (8) reopen_ms not computed
#   (9) the close time is not stamped   (10) /api/status loses ap_start_ms   (11) glue: the AP start time is not stored   (12) the lockout uses the 3 s level
#   (13) the 10v sleep hold no longer covers the page close   (14) the rate limit applies to every close reason (a missed edge waits 30 s)
#
# Usage: sh scripts/mutation_10w.sh    (needs gcc; run through WSL / Linux)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10w_$$)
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
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10W FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
}
run_web() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO \
        -DCN_OTA_VEC_DIR="\"$T/r/test/ota/vectors\"" \
        -Icomponents/cn_web/include -Icomponents/cn_ota/include -Icomponents/cn_codec/include -Itest \
        components/cn_web/src/*.c components/cn_ota/src/cn_ota.c components/cn_ota/src/cn_sha2.c components/cn_ota/src/cn_ed25519.c \
        components/cn_codec/src/*.c test/cn_test.c test/web/test_web.c -o build/cn_web_tests >/dev/null 2>&1 && ./build/cn_web_tests "$1" 2>&1 | tail -1)
}
run_check_web() {
    (cd "$T/r" && sh scripts/check_web.sh >/dev/null 2>&1 && echo " 0 failed" || echo "1 failed (check_web.sh)")
}
expect_killed() {
    n=$((n + 1))
    case "$2" in
        *" 0 failed"*) echo "MUTATION10W FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10W FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10W FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}

CORE=components/cn_web/src/cn_web_core.c
HDR=components/cn_web/include/cn_web.h
JSON=components/cn_web/src/cn_web_json.c
TST=web_perm_page_close_is_a_radio_restart_while_awake
TLV=web_perm_level_reopen_while_awake
fresh
expect_clean "page close = radio restart" "$(run_web $TST)"
expect_clean "level reopen / lockout hold" "$(run_web $TLV)"
expect_clean "check_web.sh" "$(run_check_web)"

fresh; mutate $CORE 's/    bool user_gap = w->reason == CN_WEB_CLOSE_USER \&\& /    bool user_gap = 0 \&\& w->reason == CN_WEB_CLOSE_USER \&\& /' &&
    expect_killed "(1) no rate limit" "$(run_web $TST)"
fresh; mutate $CORE 's/} else if (((rise || level) \&\& !user_gap) || (w->want_open/} else if (((rise || level) \&\& (!user_gap || 1)) || (w->want_open/' &&
    expect_killed "(2) the rate limit is ignored by the level / wake edge" "$(run_web $TST)"
fresh; mutate $CORE 's/uint32_t need = w->reason == CN_WEB_CLOSE_LOCKOUT ? /uint32_t need = (w->reason == CN_WEB_CLOSE_LOCKOUT || w->reason == CN_WEB_CLOSE_USER) ? /' &&
    expect_killed "(3) the page close keeps the 10 min hold (the 10v defect)" "$(run_web $TST)"
fresh; mutate $HDR 's/#define CN_WEB_USER_REOPEN_GAP_MS 30000u/#define CN_WEB_USER_REOPEN_GAP_MS 60000u/' &&
    expect_killed "(4) rate limit 60 s" "$(run_web $TST)"
fresh; mutate $HDR 's/#define CN_WEB_USER_REOPEN_GAP_MS 30000u/#define CN_WEB_USER_REOPEN_GAP_MS 10000u/' &&
    expect_killed "(5) rate limit 10 s" "$(run_web $TST)"
fresh; mutate $CORE 's/^        w->open_ms = now;$/        (void)0;/' &&
    expect_killed "(6) the reopen does not stamp the open time" "$(run_web $TST)"
fresh; mutate $CORE 's/^        w->open_ms = now;  *\/\* 10w: the reopen rate limit/        \/* 10w: the reopen rate limit/' &&
    expect_killed "(7) the boot open does not stamp the open time" "$(run_web $TST)"
fresh; mutate $CORE 's/            w->reopen_ms = now - w->close_ms; /            w->reopen_ms = 0u; /' &&
    expect_killed "(8) reopen_ms not computed" "$(run_web $TST)"
fresh; mutate $CORE 's/^        w->close_ms = now; /        /' &&
    expect_killed "(9) the close time is not stamped" "$(run_web $TST)"
fresh; mutate $JSON 's/,\\"ap_start_ms\\":%u/,\\"ap_start\\":%u/' &&
    expect_killed "(10) /api/status loses ap_start_ms" "$(run_web $TST)"
fresh; mutate main/ota_web.c 's/^                    s_web.win.ap_start_ms = start_took;/                    (void)start_took;/' &&
    expect_killed "(11) glue: the AP start time is not stored" "$(run_check_web)"
fresh; mutate $CORE 's/uint32_t need = w->reason == CN_WEB_CLOSE_LOCKOUT ? CN_WEB_LOCKOUT_HOLD_MS : CN_WEB_LEVEL_REOPEN_MS;/uint32_t need = CN_WEB_LEVEL_REOPEN_MS;/' &&
    expect_killed "(12) the lockout uses the 3 s level (security hold shortened)" "$(run_web $TLV)"
fresh; mutate $CORE 's/(w->reason == CN_WEB_CLOSE_USER || w->reason == CN_WEB_CLOSE_LOCKOUT);/(w->reason == CN_WEB_CLOSE_LOCKOUT);/' &&
    expect_killed "(13) the 10v sleep hold no longer covers the page close" "$(run_web $TST)"
fresh; mutate $CORE 's/    bool user_gap = w->reason == CN_WEB_CLOSE_USER \&\& /    bool user_gap = /' &&
    expect_killed "(14) the rate limit applies to every close reason" "$(run_web $TLV)"

[ $fail -eq 0 ] && echo "mutation check 10w ok ($n mutations killed, the clean tree passes)"
exit $fail
