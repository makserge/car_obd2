#!/bin/sh
# 2026-12-14 (10r) mutation check (car_locked_or_sleeping gate, stop rules on the answers, web awake rules, wake edge): every mutation is applied to a scratch copy
# 2026-12-15 (10s) mutation check (0x02 keep-alive spacing, explicit refusals with reasons on the page, 12 V tiles, stale Stopped text): every mutation is applied to a scratch copy
# and the NEW tests must FAIL on it. The repository is never modified.
#   (1) 0x02 spacing back to 2 s   (2) no 0x02 spacing   (3) 0x03 spacing lost with the 0x02 change   (4) HTTP: cells / dtc accepted while the car is asleep (silent accept)
#   (5) HTTP: car_asleep answered before the lock gate   (6) page: no text for car_locked_or_sleeping   (7) page: merge of the old partial after a restart
#   (8) page: no periodic refresh of the cell state   (9) page: Stop text computed on the page   (10) page: no adapter 12 V fallback   (11) page: the adapter 12 V wins over the car's
#   (12) page: the stopped fault-code marker stays   (13) page: text of the cells kept when the state changed (refresh never rewrites it)
#
# Usage: sh scripts/mutation_10s.sh    (needs gcc and node; run through WSL on Windows)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10s_$$)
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
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10S FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
}
run_codec() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO -Icomponents/cn_codec/include -Itest \
        components/cn_codec/src/*.c test/cn_test.c test/codec/test_codec.c -o build/cn_codec_tests >/dev/null 2>&1 && ./build/cn_codec_tests "$1" 2>&1 | tail -1)
}
build_web() {
    (cd "$T/r" && $CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror -DCN_TEST_USE_STDIO -DCN_OTA_VEC_DIR="\"$T/r/test/ota/vectors\"" \
        -Icomponents/cn_web/include -Icomponents/cn_ota/include -Icomponents/cn_codec/include -Itest components/cn_web/src/*.c components/cn_ota/src/cn_ota.c \
        components/cn_ota/src/cn_sha2.c components/cn_ota/src/cn_ed25519.c components/cn_codec/src/*.c test/cn_test.c test/web/test_web.c -o build/cn_web_tests >/dev/null 2>&1)
}
run_web() {
    build_web && (cd "$T/r" && ./build/cn_web_tests "$1" 2>&1 | tail -1)
}
run_sim() {   # the page script of the mutated tree against the page simulation (node); any exit other than "page sim ok" counts as a failed run
    build_web || return 1
    (cd "$T/r" && mkdir -p build/dump && ./build/cn_web_tests --dump build/dump >/dev/null 2>&1 || exit 1
     if node test/web/page_sim.js build/dump/app.js 2>&1 | grep -q "^page sim ok"; then echo " 0 failed (page sim ok)"; else echo "1 failed (page sim)"; fi)
}
expect_killed() {   # expect_killed <label> <output of a run>
    n=$((n + 1))
    case "$2" in
        *" 0 failed"*) echo "MUTATION10S FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10S FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10S FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}

CTL=components/cn_codec/src/cn_codec_ctl.c
CODEC_H=components/cn_codec/include/cn_codec.h
HTTP=components/cn_web/src/cn_web_http.c
HTML=components/cn_web/src/cn_web_html.c
fresh
expect_clean "keep-alive spacing" "$(run_codec codec_control_rate_limits)"
expect_clean "explicit refusals" "$(run_web web_refusals)"
expect_clean "page simulation" "$(run_sim)"

fresh; mutate $CODEC_H 's/#define CN_CTL_SNAP_GAP_MS 1000u/#define CN_CTL_SNAP_GAP_MS 2000u/' &&
    expect_killed "(1) 0x02 spacing back to 2 s" "$(run_codec codec_control_rate_limits)"
fresh; mutate $CODEC_H 's/#define CN_CTL_SNAP_GAP_MS 1000u/#define CN_CTL_SNAP_GAP_MS 0u/' &&
    expect_killed "(2) no 0x02 spacing" "$(run_codec codec_control_rate_limits)"
fresh; mutate $CTL 's/now_ms, 2000u)) {      \/\* 2026-12-08: one chunk per request/now_ms, 0u)) {      \/\* 2026-12-08: one chunk per request/' &&
    expect_killed "(3) the 0x03 spacing is gone" "$(run_codec codec_control_rate_limits)"
fresh; mutate $HTTP 's/^        if (!web_car_awake(w)) {$/        if (0) {/' &&
    expect_killed "(4) HTTP: cells / dtc accepted while the car is asleep" "$(run_web web_refusals)"
fresh; mutate $HTTP 's/^        if (web_locked(w)) {$/        if (0) {/' &&
    expect_killed "(5) HTTP: no lock answer on cells / dtc (the asleep answer replaces it)" "$(run_web web_refusals)"
fresh; mutate $HTML "s/car_locked_or_sleeping:'Car locked or asleep (12 V low)',//" &&
    expect_killed "(6) page: no text for car_locked_or_sleeping" "$(run_web web_refusals)"
fresh; mutate $HTML 's/if(ck&&j.attempted>=lA)m=m.map(/if(ck)m=m.map(/' &&
    expect_killed "(7) page: the old partial is merged into a restarted check" "$(run_sim)"
fresh; mutate $HTML 's/else{bat(by);if(!ck)cget()}/else bat(by)/' &&
    expect_killed "(8) page: the cell state is never refreshed" "$(run_sim)"
fresh; mutate $HTML "s/ckend('Stopped')}/ckend('Stopped: 99 \/ 108 read (partial)')}/" &&
    expect_killed "(9) page: the Stop text is not the adapter's" "$(run_sim)"
fresh; mutate $HTML 's/"v12(by);if(cur==/"if(cur==/' &&
    expect_killed "(10) page: no adapter 12 V fallback" "$(run_sim)"
fresh; mutate $HTML 's/if(a&&a.text!==null&&(!c||c.text===null))by.V12_CAR=/if(a\&\&a.text!==null)by.V12_CAR=/' &&
    expect_killed "(11) page: the adapter 12 V wins over the car's own reading" "$(run_sim)"
fresh; mutate $HTML "s/dsel(-1);\$('dtx').textContent='Choose a control unit'/\$('dtx').textContent='Stopped'/" &&
    expect_killed "(12) page: the stopped fault-code marker stays" "$(run_sim)"
fresh; mutate $HTML 's/if(!ck&&kk!=ls)cks(/if(!ck\&\&0)cks(/' &&
    expect_killed "(13) page: the cell text is never rewritten when a new state arrives" "$(run_sim)"

[ $fail -eq 0 ] && echo "mutation check 10s ok ($n mutations killed, the clean tree passes)"
exit $fail
