#!/bin/sh
# 2026-12-10h mutation check (web EV parity spec, section (c) and the INV-11 extension): every mutation below is applied to a scratch copy and the tests that are
# meant to catch it must FAIL. The repository is never modified. A mutation that changes nothing is itself a failure.
#   (1) the RX wake decision always false      -> the multi-frame tests T2 / T3 and the pure test T5 fail
#   (2) the ISO-TP matcher compares ext wrongly -> T2 fails
#   (3) the disarm path removed                 -> T5 fails
#   (4) the web value checks removed (?p=, ?ecu=) -> the route tests fail
#   (5) a web start that passes a raw number to the FSM -> the INV-11 tests fail
# Usage: sh scripts/mutation_10h.sh    (needs gcc; run through WSL on Windows)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10h_$$)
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
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10H FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
}
# the three test binaries; each returns the last line of the run ("-- N tests, M failed, ...")
run_poller() { (cd "$T/r" && sh test/poller/run.sh "$1" 2>&1 | tail -1); }
run_main() {
    (cd "$T/r" && INC="-Icomponents/safety_core/include -Icomponents/mock_can/include -Icomponents/hal_esp32s3/include -Icomponents/ble_gatt/include -Itest" &&
     $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO -DCN_SRC_DIR="\"$T/r/components/safety_core/src\"" $INC \
         components/safety_core/src/*.c components/mock_can/src/*.c test/*.c -o build/cn_tests >/dev/null 2>&1 && ./build/cn_tests "$1" 2>&1 | tail -1)
}
run_web() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO -DCN_OTA_VEC_DIR="\"$T/r/test/ota/vectors\"" \
        -Icomponents/cn_web/include -Icomponents/cn_ota/include -Icomponents/cn_codec/include -Itest components/cn_web/src/*.c components/cn_ota/src/cn_ota.c \
        components/cn_ota/src/cn_sha2.c components/cn_ota/src/cn_ed25519.c components/cn_codec/src/*.c test/cn_test.c test/web/test_web.c -o build/cn_web_tests >/dev/null 2>&1 &&
     ./build/cn_web_tests "$1" 2>&1 | tail -1)
}
expect_killed() {   # expect_killed <label> <output of a run>
    n=$((n + 1))
    case "$2" in
        *" 0 failed"*) echo "MUTATION10H FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10H FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {    # the unmutated tree must pass
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10H FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}

H=components/hal_esp32s3/include/cn_hal_pure.h
fresh
expect_clean "poller multi-frame tests" "$(run_poller bms_)"
expect_clean "pure RX wake test" "$(run_main rxwake_)"
expect_clean "web EV tests" "$(run_web web_ev)"
expect_clean "INV-11 web profile tests" "$(run_main inv11_web)"

# (1) the wake decision is always false: no early bus step, the flow control leaves on the 100 ms grid, the BMS gives up (T2, T3); T5 sees the wrong decision
fresh; mutate $H 's|return atomic_load_explicit(&((cn_rxwake_t \*)w)->armed, memory_order_acquire);|return atomic_load_explicit(\&((cn_rxwake_t *)w)->armed, memory_order_acquire) \&\& 0;|' &&
    { expect_killed "(1) wake decision always false: T2/T3 multi-frame" "$(run_poller bms_multiframe_needs)"
      expect_killed "(1) wake decision always false: T3 1E32 / 1DDA" "$(run_poller bms_1e32)"
      expect_killed "(1) wake decision always false: T5" "$(run_main rxwake_)"; }

# (2) the ISO-TP matcher compares the extended flag wrongly: the first frame of the BMS (29-bit) is not taken, no flow control, T2 fails
fresh; mutate components/safety_core/src/cn_isotp.c 's/f->id != it->rx_id || f->ext != it->ext/f->id != it->rx_id || f->ext == it->ext/' &&
    expect_killed "(2) ext compared wrongly in cn_isotp.c: T2" "$(run_poller bms_multiframe_needs)"

# (3) the disarm path is gone: arming with false does not disarm (a passive bus would wake the owner task for ever): T5 fails
fresh; mutate $H 's|return atomic_exchange_explicit(&w->armed, on, memory_order_acq_rel);|return atomic_exchange_explicit(\&w->armed, (bool)(on \| 1u), memory_order_acq_rel);|' &&
    expect_killed "(3) disarm removed: T5" "$(run_main rxwake_)"

# (4) the web value checks of ?p= and ?ecu= are removed: the route tests fail (the hook would get anything)
fresh; mutate components/cn_web/src/cn_web_http.c 's/if (pc < 0) {/if (0) {/' &&
    expect_killed "(4a) ?p= not checked: web route tests" "$(run_web web_ev)"
fresh; mutate components/cn_web/src/cn_web_http.c 's/if (ei <= 0) {/if (0) {/' &&
    expect_killed "(4b) ?ecu= not checked: web route tests" "$(run_web web_ev)"
fresh; mutate components/cn_web/src/cn_web_http.c 's/ecu = (uint8_t)(ei - 1);/ecu = (uint8_t)(ei + 40);/' &&
    expect_killed "(4c) ECU number changed on the way: web route tests" "$(run_web web_ev)"

# (5) a web start that passes the raw number to the FSM: the INV-11 tests fail
fresh; mutate components/safety_core/src/cn_adapter_fsm.c 's/    if (on \&\& profile != (uint8_t)CN_PROFILE_DASHBOARD \&\& profile != (uint8_t)CN_PROFILE_CHARGING) {/    if (0) {/' &&
    expect_killed "(5) web start passes the raw profile number to the FSM: INV-11 tests" "$(run_main inv11_web)"

[ $fail -eq 0 ] && echo "mutation check 10h ok ($n mutations killed, the clean tree passes)"
exit $fail
