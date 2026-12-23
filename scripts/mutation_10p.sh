#!/bin/sh
# 2026-12-10p mutation check (CAN silence when the app is gone or silent): every mutation is applied to a scratch copy and the NEW tests must FAIL on it.
# The repository is never modified.
#   (1) no app lease   (2) the lease is never renewed by a write   (3) OFF / link loss of a BLE batch still drain 1 s   (4) a BLE fault-code batch is a web poll again (outlives the link)
#   (5) a web Start does not take a BLE batch over (the lease would cut the web batch)   (6) OFF is spaced like a batch request again (codec)   (7) a pending BLE request is not withdrawn by the lease
#
# Usage: sh scripts/mutation_10p.sh    (needs gcc; run through WSL on Windows)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10p_$$)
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
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10P FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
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
expect_killed() {   # expect_killed <label> <output of a run>
    n=$((n + 1))
    case "$2" in
        *" 0 failed"*) echo "MUTATION10P FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10P FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10P FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}

FSM=components/safety_core/src/cn_adapter_fsm.c
fresh
expect_clean "p10 core tests" "$(run_main p10_)"
expect_clean "p10 codec test" "$(run_codec codec_control_off_is_always_accepted)"

fresh; mutate $FSM 's/ && (int32_t)age >= 0 && age > CN_APP_LEASE_MS;/ \&\& (int32_t)age >= 0 \&\& age > 0xFFFFFFF0u;/' &&
    expect_killed "(1) no app lease" "$(run_main p10_)"
fresh; mutate $FSM 's/^        f->app_seen_ms = f->hal->clock_ms(f->hal->ctx);      \/\* 10p: an accepted/        (void)0; \/\* 10p: an accepted/' &&
    expect_killed "(2) a Control write does not renew the lease" "$(run_main p10_)"
fresh; mutate $FSM 's/ && cn_gate_outstanding(&f->gate) && !f->cut_now) {/ \&\& cn_gate_outstanding(\&f->gate)) {/' &&
    expect_killed "(3) OFF / link loss / lease still drain" "$(run_main p10_)"
fresh; mutate $FSM 's/atomic_store_explicit(&f->mb_web, 4u, memory_order_release);/atomic_store_explicit(\&f->mb_web, 2u, memory_order_release);/' &&
    expect_killed "(4) a BLE fault-code batch is a web poll again" "$(run_main p10_)"
fresh; mutate $FSM '/f->ble_batch = false;                       \/\* 10p: a web Start takes/d' &&
    expect_killed "(5) a web Start does not take a BLE batch over" "$(run_main p10_)"
fresh; mutate components/cn_codec/src/cn_codec_ctl.c 's/        if (data\[1\] != 0u) {/        if (1) {/' &&
    expect_killed "(6) OFF spaced like a request" "$(run_codec codec_control_off_is_always_accepted)"
fresh; mutate $FSM 's/    if (!is_polling_state(f->state) \&\& lease_expired(f, now)) {/    if (0) {/' &&
    expect_killed "(7) a pending BLE request is not withdrawn" "$(run_main p10_)"

[ $fail -eq 0 ] && echo "mutation check 10p ok ($n mutations killed, the clean tree passes)"
exit $fail
