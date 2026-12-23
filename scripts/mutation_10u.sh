#!/bin/sh
# 2026-12-16 (10u) mutation check (Wi-Fi AP reopens by LEVEL while the car is awake, not only by the wake edge; root cause of the 10t "AP gone while awake"):
# every mutation is applied to a scratch copy and the NEW test must FAIL on it. The repository is never modified.
#   (1) no level rule   (2) the lockout holds only 3 s   (3) the lockout holds for ever (10w: (2) / (3) moved from the page close, which is now a radio restart)
#   (4) the level opens while the car is asleep (radio on = battery drain)   (5) the level opens while the 12 V is low
#   (6) no debounce (level at once)   (7) the level overrides the stored owner OFF   (8) the close counter does not count
#   (9) the sticky last-close reason is not kept   (10) the level reopen is not counted
#
# Usage: sh scripts/mutation_10u.sh    (needs gcc; run through WSL on Windows)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10u_$$)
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
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10U FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
}
run_web() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO \
        -DCN_OTA_VEC_DIR="\"$T/r/test/ota/vectors\"" \
        -Icomponents/cn_web/include -Icomponents/cn_ota/include -Icomponents/cn_codec/include -Itest \
        components/cn_web/src/*.c components/cn_ota/src/cn_ota.c components/cn_ota/src/cn_sha2.c components/cn_ota/src/cn_ed25519.c \
        components/cn_codec/src/*.c test/cn_test.c test/web/test_web.c -o build/cn_web_tests >/dev/null 2>&1 && ./build/cn_web_tests "$1" 2>&1 | tail -1)
}
expect_killed() {
    n=$((n + 1))
    case "$2" in
        *" 0 failed"*) echo "MUTATION10U FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10U FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10U FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}

CORE=components/cn_web/src/cn_web_core.c
HDR=components/cn_web/include/cn_web.h
TST=web_perm_level_reopen_while_awake
fresh
expect_clean "level reopen" "$(run_web $TST)"

fresh; mutate $CORE 's/level = (uint32_t)(now - w->lvl_since) >= need;/level = false; (void)need;/' &&
    expect_killed "(1) no level rule (edge only: the 10t defect)" "$(run_web $TST)"
fresh; mutate $CORE 's/uint32_t need = w->reason == CN_WEB_CLOSE_LOCKOUT ? CN_WEB_LOCKOUT_HOLD_MS : CN_WEB_LEVEL_REOPEN_MS;/uint32_t need = 0 ? CN_WEB_LOCKOUT_HOLD_MS : CN_WEB_LEVEL_REOPEN_MS;/' &&
    expect_killed "(2) the lockout holds only 3 s (10w: the page close is a radio restart, the long hold is the lockout's only)" "$(run_web $TST)"
fresh; mutate $CORE 's/? CN_WEB_LOCKOUT_HOLD_MS :/? 0xFFFFFFFFu :/' &&
    expect_killed "(3) the lockout holds for ever (the 10t defect)" "$(run_web $TST)"
fresh; mutate $CORE 's/if (w->st == CN_WEB_OFF \&\& awake \&\& !w->v12_low_cand) {/if (w->st == CN_WEB_OFF \&\& !w->v12_low_cand) {/' &&
    expect_killed "(4) the level opens while the car is asleep" "$(run_web $TST)"
fresh; mutate $CORE 's/if (w->st == CN_WEB_OFF \&\& awake \&\& !w->v12_low_cand) {/if (w->st == CN_WEB_OFF \&\& awake) {/' &&
    expect_killed "(5) the level opens while the 12 V is low" "$(run_web $TST)"
fresh; mutate $HDR 's/#define CN_WEB_LEVEL_REOPEN_MS   3000u/#define CN_WEB_LEVEL_REOPEN_MS   0u/' &&
    expect_killed "(6) no debounce of the level" "$(run_web $TST)"
fresh; mutate $CORE 's/    if (w->owner_off \&\& !w->once) {  /    if (0) {  /' &&
    expect_killed "(7) the level overrides the stored owner OFF" "$(run_web $TST)"
fresh; mutate $CORE 's/        w->close_n++; /        /' &&
    expect_killed "(8) the close counter does not count" "$(run_web $TST)"
fresh; mutate $CORE 's/        w->last_close = (uint8_t)reason;/        w->last_close = 0;/' &&
    expect_killed "(9) the last close reason is not kept" "$(run_web $TST)"
fresh; mutate $CORE 's/            w->lvl_open_n++; /            /' &&
    expect_killed "(10) the level reopen is not counted" "$(run_web $TST)"

[ $fail -eq 0 ] && echo "mutation check 10u ok ($n mutations killed, the clean tree passes)"
exit $fail
