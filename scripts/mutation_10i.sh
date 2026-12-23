#!/bin/sh
# 2026-12-10i mutation check (car test of 10h): every mutation is applied to a scratch copy and the NEW tests must FAIL on it (= they fail on the 10h sources). The repository is never modified.
#   (1) new_cycle resets the cell pass (10h)        (2) the DTC parser compares byte 2 with 0x0C (10h)   (3) the pending check only knows SID 0x22 (10h)
#   (4) ISO-TP refuses a long reply (10h)           (5) no quiet-sleep grace after the web hold         (6) status without reset_raw / sleep_why  (7) DTC json without the more flag
# Usage: sh scripts/mutation_10i.sh    (needs gcc; run through WSL on Windows)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10i_$$)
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
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10I FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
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
        *" 0 failed"*) echo "MUTATION10I FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10I FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {    # the unmutated tree must pass
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10I FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}


POLLER=components/cn_poller/src/cn_poller.c
fresh
expect_clean "poller webjob tests" "$(run_poller webjob_)"
expect_clean "pass age test" "$(run_poller cellrange_pass_age)"
expect_clean "web hold grace test" "$(run_main the_end_of_the_web_hold)"
expect_clean "isotp cut test" "$(run_main isotp_long_reply)"
expect_clean "web json tests" "$(run_web web_ev_dtc_more)"

# (1) the 10h new_cycle: the pass is reset between two chunks
fresh; mutate $POLLER 's|^    /\* 2026-12-10i: the cell pass is NOT reset here\.|    p->cells.pass_active = false; p->cells.cursor = 0; p->cells.have_t_first = false;\n&|' &&
    { expect_killed "(1) new_cycle resets the pass: web cell check across the sleep" "$(run_poller webjob_cell_check_survives)"
      expect_killed "(1) new_cycle resets the pass: pass age / cursor test" "$(run_poller cellrange_pass_age)"; }

# (2) the 10h parser: byte 2 of the answer must be the request mask 0x0C
fresh; mutate $POLLER 's/pl\[1\] != 0x02u || (!p->rx_trunc/pl[1] != 0x02u || pl[2] != 0x0Cu || (!p->rx_trunc/' &&
    expect_killed "(2) DTC parser compares the availability mask with 0x0C" "$(run_poller webjob_dtc_status_mask)"

# (3) the 10h pending check: only a 7F 22 78 is a pending frame
fresh; mutate $POLLER 's/buf\[1\] == p->req.req\[0\]/buf[1] == UDS_SID_RDBI/' &&
    expect_killed "(3) pending only for SID 0x22" "$(run_poller webjob_dtc_response_pending)"

# (4) the 10h ISO-TP: a first frame longer than the buffer is refused (overflow), also for the DTC list
fresh; mutate components/safety_core/src/cn_isotp.c 's/len > CN_ISOTP_MAX_PAYLOAD \&\& !it->rx_trunc_ok/len > CN_ISOTP_MAX_PAYLOAD/' &&
    { expect_killed "(4) long reply refused: poller list test" "$(run_poller webjob_dtc_list_longer)"
      expect_killed "(4) long reply refused: isotp test" "$(run_main isotp_long_reply)"; }

# (5) no grace after the end of the web hold: the quiet sleep fires at once (10h)
fresh; mutate components/safety_core/src/cn_adapter_fsm.c 's/if (!f->quiet_grace || expired([^{]*{/if (1) {/' &&
    expect_killed "(5) no quiet-sleep grace after the web hold" "$(run_main the_end_of_the_web_hold)"

# (6) the status shows no restart diagnosis (10h)
fresh; mutate components/cn_web/src/cn_web_json.c 's/(unsigned)in->reset_raw, (unsigned)in->sleep_why/(unsigned)in->reset_reason, (unsigned)in->wake_cause/' &&
    expect_killed "(6) status without reset_raw / sleep_why" "$(run_web web_ev_dtc_more)"

# (7) the DTC answer never says "more"
fresh; mutate components/cn_web/src/cn_web_json.c 's/d->state == 2u \&\& d->more ? "true" : "false"/"false"/' &&
    expect_killed "(7) DTC json without more" "$(run_web web_ev_dtc_more)"

# (8) P2* restarts only at the first 0x78 (10h): a slow ECU (3 pending frames 2.5 s apart) times out
fresh; mutate $POLLER 's/^        p->req.t_pend78 = now; /        if (p->req.n_pend78 == 0u) p->req.t_pend78 = now; /' &&
    expect_killed "(8) P2* not restarted by every 0x78" "$(run_poller webjob_dtc_response_pending)"

# (9) the overall cap of a fault-code read is the 6 s of a DID read (10h)
fresh; mutate $POLLER 's/cap = p->req.t_sent + CN_DTC_CAP_MS;/cap = p->req.t_sent + p->cfg.p2star_ms + CN_ISOTP_N_CR_MS;/' &&
    expect_killed "(9) overall cap of the DTC read not longer" "$(run_poller webjob_dtc_response_pending)"

# (10) the glue: a link under 1 s is not counted as short
run_glue() { (cd "$T/r" && sh scripts/test_glue.sh "$1" 2>&1 | grep '^-- ' | tr '
' ' '); }
fresh; expect_clean "BLE link diagnostics glue test" "$(run_glue ble_link_diag)"
fresh; mutate components/ble_gatt/src/ble_gatt.c 's/if (dur < 1000u) {/if (0) {/' &&
    expect_killed "(10) short links not counted: glue test" "$(run_glue ble_link_diag)"

[ $fail -eq 0 ] && echo "mutation check 10i ok ($n mutations killed, the clean tree passes)"
exit $fail
