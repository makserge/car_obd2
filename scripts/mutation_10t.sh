#!/bin/sh
# 2026-12-16 (10t) mutation check (DRIVING read order: SOC, speed first, temperatures last; the 0x84 of the rest state between batches stays the 10r rule):
# every mutation is applied to a scratch copy and the NEW tests must FAIL on it. The repository is never modified.
#   (1) no rank at all   (2) speed before SOC   (3) temperatures first   (4) rank applies to every profile   (5) the rank is reversed
#   (6) 0x04 accepted in the rest state without a read (gate open)   (7) 0x01 profile accepted with the lock gate closed
#
# Usage: sh scripts/mutation_10t.sh    (needs gcc; run through WSL on Windows)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10t_$$)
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
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10T FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
}
run_codec() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO -Icomponents/cn_codec/include -Itest \
        components/cn_codec/src/*.c test/cn_test.c test/codec/test_codec.c -o build/cn_codec_tests >/dev/null 2>&1 && ./build/cn_codec_tests "$1" 2>&1 | tail -1)
}
run_poller() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -D_POSIX_C_SOURCE=200809L -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO \
        -Icomponents/safety_core/include -Icomponents/mock_can/include -Icomponents/cn_codec/include -Icomponents/cn_poller/include -Icomponents/cn_poller/mock \
        -Icomponents/hal_esp32s3/include -Itest -Itest/poller components/safety_core/src/*.c components/mock_can/src/*.c components/cn_codec/src/*.c \
        components/cn_poller/src/*.c components/cn_poller/mock/cn_poller_mock_table.c main/real_dtab.c test/cn_test.c test/poller/penv.c test/poller/test_poller.c \
        -o build/cn_poller_tests >/dev/null 2>&1 && ./build/cn_poller_tests "$1" 2>&1 | tail -1)
}
expect_killed() {
    n=$((n + 1))
    case "$2" in
        *" 0 failed"*) echo "MUTATION10T FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10T FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10T FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}

POL=components/cn_poller/src/cn_poller.c
CTL=components/cn_codec/src/cn_codec_ctl.c
fresh
expect_clean "driving order" "$(run_poller batch_real_driving_order)"
expect_clean "dashboard order" "$(run_poller batch_real_dashboard_order)"
expect_clean "rest state 0x84" "$(run_codec codec_control_dtc_0x84_in_the_rest_state)"

fresh; mutate $POL 's/    if (p->eff_prof != (uint8_t)CN_PL_DRIVE) {/    if (1) {/' &&
    expect_killed "(1) no rank at all (old order)" "$(run_poller batch_real_driving_order)"
fresh; mutate $POL 's/case 0x028Cu: return 0u; /case 0x028Cu: return 2u; /' &&
    expect_killed "(2) speed before SOC" "$(run_poller batch_real_driving_order)"
fresh; mutate $POL 's/case 0x1E0Eu: return 8u; /case 0x1E0Eu: return 0u; /' &&
    expect_killed "(3) a temperature first" "$(run_poller batch_real_driving_order)"
fresh; mutate $POL 's/    if (p->eff_prof != (uint8_t)CN_PL_DRIVE) {/    if (0) {/' &&
    expect_killed "(4) the rank applies to every profile" "$(run_poller batch_real_dashboard_order)"
fresh; mutate $POL 's/rk < best_rk/rk > best_rk/' &&
    expect_killed "(5) the rank is reversed (highest rank first)" "$(run_poller batch_real_driving)"
fresh; mutate $CTL 's/(c->adapter_state == 1u \&\& (c->dtc_awake_evidence || c->dtc_job_active))/(c->adapter_state == 1u)/' &&
    expect_killed "(6) 0x04 accepted in the rest state without a read" "$(run_codec codec_control_dtc_0x84_in_the_rest_state)"
fresh; mutate $CTL '0,/if (c->car_locked) {/s//if (0) {/' &&
    expect_killed "(7) 0x01 profile accepted with the lock gate closed" "$(run_codec codec_control_dtc_0x84_in_the_rest_state)"

[ $fail -eq 0 ] && echo "mutation check 10t ok ($n mutations killed, the clean tree passes)"
exit $fail
