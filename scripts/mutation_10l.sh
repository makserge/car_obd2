#!/bin/sh
# 2026-12-10l mutation check ("invalid" is never shown): every mutation is applied to a scratch copy and the NEW tests must FAIL on it (= they fail on the 10k behaviour). The repository is never modified.
#   (1) power window back to 1 s   (2) a rejected reading is stored   (3) table-range rejection removed   (4) JSON says "invalid"   (5) tile text "invalid"   (6) wy() text "invalid"   (7..12) display rules of the screenshot review (11 = 11a..11d since 10q: fixed-height tiles)
#
# Usage: sh scripts/mutation_10l.sh    (needs gcc; run through WSL on Windows)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10l_$$)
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
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10L FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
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
        *" 0 failed"*) echo "MUTATION10L FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10L FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {    # the unmutated tree must pass
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10L FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}


POLLER=components/cn_poller/src/cn_poller.c
JSON=components/cn_web/src/cn_web_json.c
HTML=components/cn_web/src/cn_web_html.c
fresh
expect_clean "poller power test" "$(run_poller power_never)"
expect_clean "web never-invalid test" "$(run_web web_never_says_invalid)"

# (1) the 10k rule: V and I must be read within 1 s, else no power
fresh; mutate $POLLER 's/^#define POWER_WINDOW_MS 5000u/#define POWER_WINDOW_MS 1000u/' &&
    expect_killed "(1) power window 1 s" "$(run_poller power_never)"
# (2) a rejected (impossible) reading is stored instead of dropped
fresh; mutate $POLLER 's/^            \*e = prev; /            (void)prev; /' &&
    expect_killed "(2) rejected reading stored" "$(run_poller dec_out_of_range)"
# (3) only the codec's own INVALID is dropped, a reading outside the table range is stored
fresh; mutate $POLLER 's/if (bad || e->state == CN_Q_INVALID) {/(void)bad; if (e->state == CN_Q_INVALID) {/' &&
    expect_killed "(3) table-range rejection removed" "$(run_poller dec_out_of_range)"
# (4) the JSON says "invalid" again
fresh; mutate $JSON 's/^                state = "stale";$/                state = "invalid";/' &&
    { expect_killed "(4) JSON state invalid: never-invalid test" "$(run_web web_never_says_invalid)"
      expect_killed "(4) JSON state invalid: values test" "$(run_web web_values_live)"; }
# (5) a tile without a value says "invalid" (10q: the empty part is null, drawn as the dash, since the tile rewrite)
fresh; mutate $HTML "s/s.text===null?null:/s.text===null?(s.state=='stale'?'invalid':null):/" &&
    expect_killed "(5) tile text invalid" "$(run_web web_never_says_invalid)"
# (6) the Charge / Battery / Cells sections say "invalid"
fresh; mutate $HTML "s/'no valid reading'}/'invalid'}/" &&
    expect_killed "(6) section text invalid" "$(run_web web_never_says_invalid)"

# (7) the odometer is rounded again instead of floored
fresh; mutate $HTML "s/\['Odometer',\['ODOMETER'\],0,0,1\]/['Odometer',['ODOMETER'],0,0]/" &&
    expect_killed "(7) odometer not floored" "$(run_web web_page_display_rules)"
# (8) the age is rounded again
fresh; mutate $HTML "s/function agt(a){return a<60000?Math.floor(a\/1000)/function agt(a){return a<60000?Math.round(a\/1000)/" &&
    expect_killed "(8) age rounded" "$(run_web web_page_display_rules)"
# (9) a number may break between digits again (10q: the .n rule is now sized by --vs / --k; the mutation adds the wrapping property to the new rule)
fresh; mutate $HTML "s/font-weight:700;font-variant-numeric:tabular-nums}/font-weight:700;font-variant-numeric:tabular-nums;overflow-wrap:anywhere}/" &&
    expect_killed "(9) overflow-wrap anywhere" "$(run_web web_page_display_rules)"
# (10) the HV power tile prints the catalogue decimals again
fresh; mutate $HTML "s/\['HV power',\['HV_POWER'\],0,1\]/['HV power',['HV_POWER'],0,2]/" &&
    expect_killed "(10) HV power 2 decimals" "$(run_web web_page_display_rules)"
# (11) 10q replaces the 10l mutant "the note line is cut (fixed height, nowrap)": that IS the design now (card-height review 2026-12-14). The mutants are the OLD behaviour:
# (11a) the tile has no fixed height again (a minimum / the content decides)
fresh; mutate $HTML "s/\.tl{box-sizing:border-box;height:var(--th);/.tl{box-sizing:border-box;/" &&
    expect_killed "(11a) tile without a fixed height" "$(run_web web_page_display_rules)"
# (11b) the grid rows follow their content again
fresh; mutate $HTML "s/grid-auto-rows:var(--th);//" &&
    expect_killed "(11b) grid rows without the tile height" "$(run_web web_page_display_rules)"
# (11c) the note / label / value may wrap again
fresh; mutate $HTML "s/\.lb,\.vl,\.ag{min-width:0;white-space:nowrap;overflow:hidden/.lb,.vl,.ag{min-width:0;overflow:hidden/" &&
    expect_killed "(11c) note may wrap again" "$(run_web web_page_display_rules)"
# (11d) a tile is left out when its signal is missing
fresh; mutate $HTML "s/t\[1\].map(NO)/t[1].map(function(n){return by[n]}).filter(function(x){return x})/" &&
    expect_killed "(11d) tile left out when the signal is missing" "$(run_web web_page_display_rules)"
# (12) a worst-case document no longer fits: the response buffer is cut to 6 KB
fresh; mutate components/cn_web/include/cn_web.h "s/#define CN_WEB_RESP_MAX          9216u/#define CN_WEB_RESP_MAX          6144u/" &&
    expect_killed "(12) response buffer too small for the worst case" "$(run_web web_worst_case_sizes)"

# ---- 2026-12-10l: Stop / switch / progressive cells (page simulation, test/web/page_sim.js, and the poller cancel tests)
run_sim() {   # build the web test binary of the scratch tree, dump the page script, run the page simulation: prints a "-- 1 tests, N failed" line
    run_web web_never_says_invalid >/dev/null
    (cd "$T/r" && rm -rf d && mkdir -p d && ./build/cn_web_tests --dump d >/dev/null 2>&1 &&
     if node test/web/page_sim.js d/app.js >d/out.txt 2>&1; then echo "-- 1 tests, 0 failed, 0 skipped"; else echo "-- 1 tests, 1 failed, 0 skipped ($(head -1 d/out.txt))"; fi)
}
fresh
expect_clean "page simulation" "$(run_sim)"
expect_clean "poller cancel tests" "$(run_poller webjob_cancel)"
expect_clean "web cancel route test" "$(run_web web_job_cancel_route)"
# (13) switching the ECU does not cancel the running read
fresh; mutate $HTML "s/if(sw){clearTimeout(dkt);dk=null;jc()}/if(sw){clearTimeout(dkt);dk=null}/" &&
    expect_killed "(13) ECU switch without cancel" "$(run_sim)"
# (14) Stop does not cancel on the adapter
fresh; mutate $HTML "s/function ckstop(){if(!ck)return;jc().then(function(){setTimeout(cget,700)});/function ckstop(){if(!ck)return;/" &&
    expect_killed "(14) Stop without cancel" "$(run_sim)"
# (15) the cells already read are dropped when a chunk answer lacks them
fresh; mutate $HTML "s/if(ck\&\&j.attempted>=lA)m=m.map(function(v,k){return v===null\&\&cm\[k\]!=null?cm\[k\]:v});//" &&
    expect_killed "(15) cells reset between chunks" "$(run_sim)"
# (16) leaving the tab does not stop the check
fresh; mutate $HTML "s/if(n!=cur){pend();if(ck)ckstop();if(dk)dstop()}/if(n!=cur){pend()}/" &&
    expect_killed "(16) leaving the section does not stop" "$(run_sim)"
# (17) no waiting text / no highlighted ECU
fresh; mutate $HTML "s/dsel(e);dk={e:e/dk={e:e/" &&
    expect_killed "(17) selected ECU not highlighted" "$(run_sim)"
# (18) poller: the DTC cancel does nothing / a late answer is taken
fresh; mutate $POLLER 's/^        p->dtc.state = CN_DTC_IDLE;$/        (void)p;/' &&
    expect_killed "(18) dtc cancel is a no-op" "$(run_poller webjob_cancel)"
fresh; mutate $POLLER 's/^    if (p->dtc.state != CN_DTC_RUNNING) {$/    if (false) {/' &&
    expect_killed "(19) late DTC answer taken after the cancel" "$(run_poller webjob_cancel)"
# (20) poller: the cell cancel keeps requesting / loses the pass
fresh; mutate $POLLER 's/^    p->cells.state = CN_CELLS_IDLE;$/    p->cells.state = CN_CELLS_RUNNING;/' &&
    expect_killed "(20) cell cancel keeps running" "$(run_poller webjob_cancel)"
# (21) the job layer ignores the cancel flag
fresh; mutate components/cn_poller/src/cn_webjob.c 's/^        do_cancel(j);/        if (j == NULL) { do_cancel(j); }/' &&
    expect_killed "(21) cancel flag ignored" "$(run_poller webjob_cancel)"
# (22) the route does not forget the rate limit / does not call the hook
fresh; mutate components/cn_web/src/cn_web_http.c 's/^        w->have_dtc = false;$/        (void)w;/' &&
    expect_killed "(22) cancel keeps the rate limit" "$(run_web web_job_cancel_route)"
fresh; mutate components/cn_web/src/cn_web_http.c 's/^            w->on_cancel(w->ctx);/            (void)w;/' &&
    expect_killed "(23) cancel route does not call the hook" "$(run_web web_job_cancel_route)"

# ---- 2026-12-10q: fixed-height tiles, the page simulation (fixtures: no data, fresh, stale, mix, partial) must see the old behaviour
# (24) the age comes after the note again
fresh; mutate $HTML "s/\[sa!==null?agt(sa):'',nt\]/[nt,sa!==null?agt(sa):'']/" &&
    expect_killed "(24) age after the note" "$(run_sim)"
# (25) the value is never stepped down
fresh; mutate $HTML "s/el(b,'span','u',' '+u);kf(b);/el(b,'span','u',' '+u);/" &&
    expect_killed "(25) no 100 / 85 / 70 % step" "$(run_sim)"
# (26) the Charge reason is the long wording again
fresh; mutate $HTML "s/(cur=='ch'?'press Start':'not read yet')/(cur=='ch'?'press Start to read':'not read yet')/" &&
    expect_killed "(26) press Start to read" "$(run_sim)"
# (27) a tile is left out when its signal is missing (Car grid)
fresh; mutate $HTML "s/t\[1\].map(NO),t\[2\]/t[1].map(NO).filter(function(x){return x.state!='no_data'}),t[2]/" &&
    expect_killed "(27) tile without data not drawn as the full tile" "$(run_sim)"

[ $fail -eq 0 ] && echo "mutation check 10l ok ($n mutations killed, the clean tree passes)"
exit $fail
