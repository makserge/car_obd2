#!/bin/sh
# Round-2 mutation check: the new tests must FAIL on the pre-fix behaviour. Works on a scratch copy (repo untouched).
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
fail=0
fresh() {
    rm -rf "$T/r"; mkdir -p "$T/r"
    cp -r "$ROOT/components" "$ROOT/test" "$ROOT/Makefile" "$ROOT/scripts" "$T/r/" 2>/dev/null
    rm -rf "$T/r/components/cn_poller"
}
run() {   # run <filter> ; returns the number of failed tests
    (cd "$T/r" && make build/cn_tests >/dev/null 2>&1 && ./build/cn_tests "$1" 2>&1 | tail -1)
}
expect_killed() {   # expect_killed <label> <filter>
    out=$(run "$2")
    case "$out" in
        *" 0 failed"*) echo "MUTATION SURVIVED: $1  ($out)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($out)" ;;
        *) echo "MUTATION BUILD PROBLEM: $1  ($out)"; fail=1 ;;
    esac
}

F=components/safety_core/src/cn_adapter_fsm.c

fresh   # sanity: the unmutated tree passes
out=$(run "med"); case "$out" in *" 0 failed"*) echo "baseline med tests pass: $out";; *) echo "baseline FAIL: $out"; fail=1;; esac

fresh   # MED-1: latest-wins mailbox (no sticky disconnect bit)
sed -i 's|if ((b \& 8u) != 0u \&\& (b \& 1u) != 0u) {|if (0) {|' "$T/r/$F"
expect_killed "MED-1 without the sticky disconnect bit" "med1_"

fresh   # MED-4: the guard can only clear after a CAN wake or power-on (ignore the HAL confirmation)
sed -i 's|!f->boot.hv_wake_confirmed) {|1) {|' "$T/r/$F"
expect_killed "MED-4 confirmed high-voltage wake ignored" "med4_confirmed_high"

fresh   # MED-4b: a confirmed wake bounces back to sleep after 250 ms
sed -i 's|quiet \&\& !f->boot.hv_wake_confirmed) {|quiet) {|' "$T/r/$F"
expect_killed "MED-4 confirmed wake bounces back to sleep" "med4_confirmed_wake_does_not"

fresh   # LOW-7: an ADC fault at BOOT latches the undervoltage guard
sed -i 's|        if (!f->adc_fault) {                                              // M2: a broken ADC is not an undervoltage|        if (1) {|' "$T/r/$F"
expect_killed "LOW-7 ADC fault at boot latches the guard" "low7_"

# BLK-2: the old callback body: a loop around the receive call, which never ends with a parse that returns true.
fresh
H=components/hal_esp32s3/include/cn_hal_pure.h
sed -i 's|    if (parse(ctx, \&p)) {                  /\* ONE call per callback. Never a loop. \*/|    int guard = 0; while (parse(ctx, \&p) \&\& guard++ < 5) {|' "$T/r/$H"
expect_killed "BLK-2 receive called in a loop" "blk2_"

# MED-3: the old flag handling (copy then clear) loses a flag set in between: model = take does not clear
fresh
sed -i 's|return atomic_exchange_explicit(e, 0u, memory_order_acq_rel);|return atomic_load_explicit(e, memory_order_acquire);|' "$T/r/$H"
expect_killed "MED-3 flags not cleared atomically" "med3_"

# HIGH-2: slot never refuses
fresh
sed -i 's|    s->refused++;|    s->refused++; return true;|' "$T/r/$H"
expect_killed "HIGH-2 transmit slot never refuses" "high2_"

# HIGH-1: unknown ADC treated as a reading
fresh
sed -i 's|    if (!valid) {|    if (!valid \&\& mv == 0u) {|' "$T/r/$H"
expect_killed "HIGH-1 unknown ADC does not keep the chip asleep" "high1_unknown_adc"

# HIGH-3: first bond does not close the window
fresh
P=components/ble_gatt/include/cn_pairing.h
sed -i '/cn_pair_on_bonded/,/^}/ s|p->bonded = true;|(void)p;|' "$T/r/$P"
expect_killed "HIGH-3 first bond does not close the window" "pair_first_bond"

[ $fail -eq 0 ] && echo "round-2 mutation check ok (every new test fails on the pre-fix behaviour)"
exit $fail
