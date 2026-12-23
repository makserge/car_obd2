#!/bin/sh
# Round 4: proof that the behavioural glue tests of the OTA session hold (N1, N2) and of the task-watchdog arm check (N3) FAIL on
# the mutations that re-introduce the reviewed defects. Each mutation is applied to main/ota_glue.c of a fresh scratch copy
# (the repository is never modified) and scripts/test_glue.sh is run there with the filter "r4_": it must fail AND name the
# expected test. The unmutated copy must pass first (otherwise a "failure" would prove nothing). A mutation that does not
# change the file is itself a failure. Runs the three glue builds (mock, real, real_stby) per copy, in parallel.
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_ghold_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
JOBS=${GLUE_HOLD_JOBS:-3}
G=main/ota_glue.c
(cd "$ROOT" && tar cf "$T/src.tar" components main test protocol scripts/test_glue.sh) || { echo "GLUE HOLD SELFTEST FAIL: cannot copy the tree"; exit 1; }
new_tree() { mkdir -p "$1"; (cd "$1" && tar xf "$T/src.tar"); }
D0="$T/base"
new_tree "$D0"
if ! (cd "$D0" && sh scripts/test_glue.sh r4_ > "$T/base.out" 2>&1); then
    echo "GLUE HOLD SELFTEST FAIL: the unmutated tree must pass the r4_ glue tests"; tail -20 "$T/base.out"; exit 1
fi
n=0
running=0
# mut <label> <sed script> <test that must fail>
mut() {
    n=$((n + 1))
    D="$T/j$n"
    (
        new_tree "$D"
        cp "$D/$G" "$D.orig"
        sed -i "$2" "$D/$G"
        if cmp -s "$D.orig" "$D/$G"; then echo "GLUE HOLD SELFTEST FAIL: mutation '$1' did not change $G" > "$D.fail"; exit 0; fi
        if (cd "$D" && sh scripts/test_glue.sh r4_ > "$D.out" 2>&1); then
            echo "GLUE HOLD SELFTEST FAIL: mutation '$1' SURVIVED the glue tests" > "$D.fail"
        elif ! grep -q "^FAIL $3\$" "$D.out"; then
            echo "GLUE HOLD SELFTEST FAIL: mutation '$1' failed, but not in $3" > "$D.fail"
        fi
    ) &
    running=$((running + 1))
    if [ "$running" -ge "$JOBS" ]; then wait; running=0; fi
}
N1=r4_ota_heartbeat_newer_than_the_owner_clock_does_not_cut_the_hold
N2=r4_ota_back_to_back_session_restarts_the_hold
N3=r4_ota_task_watchdog_arm_failure_fails_the_self_test
mut "N1: heartbeat age not clamped (the old unsigned difference)" 's/^    if (age < 0) {$/    if (0) {/' $N1
mut "N1: heartbeat age taken from the unsigned difference only" 's/^    int32_t age = (int32_t)(now - beat);$/    int32_t age = (int32_t)(uint32_t)(now - beat);/;s/^    if (age < 0) {$/    if (0) {/' $N1
mut "N2: the hold does not restart for a new session serial" 's/if (!s_hold_on || ser != s_hold_ser) {/if (!s_hold_on) {/' $N2
mut "N2: publish() never bumps the session serial" 's/^        s_sess_serial++;$/        (void)0;/' $N2
mut "N2: the new-session test ignores the idle-to-active edge" 's/bool fresh = act \&\& (!s_pub_active || s_ota.session_start_ms != s_pub_start);/bool fresh = false;/' $N2
mut "N3: a failed task watchdog subscription is not remembered" 's/^    s_wdt_fail = true;$/    (void)0;/' $N3
mut "N3: the self-test ignores a failed task watchdog subscription" 's/if (r == CN_OTA_SELFTEST_PASS \&\& s_wdt_fail) {/if (0) {/' $N3
wait
fail=0
for f in "$T"/j*.fail; do
    [ -f "$f" ] || continue
    cat "$f"; fail=1
done
if [ $fail -ne 0 ]; then exit 1; fi
echo "glue hold selftest ok: $n mutations of main/ota_glue.c, each failed the r4_ glue tests in the expected test"
