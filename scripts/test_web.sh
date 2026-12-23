#!/bin/sh
# Host test of the web UI core (components/cn_web) with the real cn_ota core and a fake flash (test/web/test_web.c), the JSON
# validity of the values / status documents, the "no CAN symbol" check of the test binary, and scripts/check_web.sh (+ its self
# test). Usage: sh scripts/test_web.sh [filter] [sanitize]. A missing nm / python3 is a FAILURE (CN_ALLOW_SKIP=1 accepts it).
ROOT=$(cd "$(dirname "$0")/.." && pwd)
cd "$ROOT" || exit 2
CC=${CC:-}
if [ -z "$CC" ]; then
    for c in gcc cc clang; do
        if command -v "$c" >/dev/null 2>&1; then CC=$c; break; fi
    done
fi
[ -n "$CC" ] || { echo "no host C compiler (gcc/cc/clang) found"; exit 2; }
mkdir -p build
SAN=""
[ "$2" = "sanitize" ] && SAN="-fsanitize=address,undefined -fno-sanitize-recover=undefined -fno-omit-frame-pointer"
sh scripts/check_web.sh || exit 1
[ -n "$SAN" ] || sh scripts/selftest_web_checks.sh || exit 1
BIN=build/cn_web_tests
[ -n "$SAN" ] && BIN=build/cn_web_tests_san
# shellcheck disable=SC2086
$CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror $SAN -DCN_TEST_USE_STDIO \
    -DCN_OTA_VEC_DIR="\"$ROOT/test/ota/vectors\"" \
    -Icomponents/cn_web/include -Icomponents/cn_ota/include -Icomponents/cn_codec/include -Itest \
    components/cn_web/src/*.c components/cn_ota/src/cn_ota.c components/cn_ota/src/cn_sha2.c components/cn_ota/src/cn_ed25519.c \
    components/cn_codec/src/*.c test/cn_test.c test/web/test_web.c -o "$BIN" || exit 1
if command -v nm >/dev/null 2>&1; then
    if nm "$BIN" | tr -d '\r' | grep -Ei " [TtUu] .*(can_tx|twai|cn_can_tx_gate|cn_gate_|cn_fsm_|cn_isotp|hal_|esp_ota|esp_wifi|httpd)"; then
        echo "WEB FAIL: the web test binary links CAN / HAL / IDF symbols"; exit 1
    fi
    echo "web symbol check ok (cn_web links no CAN / gate / fsm / HAL / IDF symbol)"
elif [ "${CN_ALLOW_SKIP:-0}" = 1 ]; then
    echo "test_web: no nm: the symbol check is SKIPPED (CN_ALLOW_SKIP=1)"
else
    echo "WEB FAIL: no nm found: the symbol check of the web test binary cannot run (CN_ALLOW_SKIP=1 accepts the skip)"
    exit 1
fi
./"$BIN" $1 || exit 1
# JSON documents of the values / status endpoints must be valid JSON
PY=${PYTHON:-python3}
export PYTHONDONTWRITEBYTECODE=1
if command -v "$PY" >/dev/null 2>&1; then
    T=$(mktemp -d 2>/dev/null || echo /tmp/cn_web_$$)
    mkdir -p "$T"
    ./"$BIN" --dump "$T" || { echo "WEB FAIL: --dump"; rm -rf "$T"; exit 1; }
    for f in "$T"/*.json; do
        "$PY" -c 'import json,sys; d=json.load(open(sys.argv[1],encoding="utf-8")); assert d["api"]==1; print("json ok:", sys.argv[1].split("/")[-1], len(d.get("signals",[])) or "-")' "$f" || { echo "WEB FAIL: invalid JSON $f"; rm -rf "$T"; exit 1; }
    done
    "$PY" -c 'import json,sys; d=json.load(open(sys.argv[1]+"/values_nodata.json")); bus=[s for s in d["signals"] if s["name"]!="V12_ADAPTER"]; st=[s for s in bus if s["state"]=="stale"]; nd=[s for s in bus if s["state"]=="no_data"]; assert len(st)==3 and all(s.get("age_ms",0)>0 for s in st) and len(nd)==30 and all(s["v"] is None for s in nd) and len(bus)==33 and len(d["signals"])==34 and d["bus"]["read"] is False' "$T" || { echo "WEB FAIL: no-data document"; rm -rf "$T"; exit 1; }
    "$PY" -c 'import json,sys; d=json.load(open(sys.argv[1]+"/status_perm.json")); w=d["web"]; assert w["mode"]=="permanent" and w["ap"] in ("open","protected") and w["park_hold_min"]==300 and "psk" not in json.dumps(d).lower()' "$T" || { echo "WEB FAIL: permanent status document"; rm -rf "$T"; exit 1; }
    # the script the adapter serves must parse
    if command -v node >/dev/null 2>&1; then
        node --check "$T/app.js" || { echo "WEB FAIL: JavaScript syntax error in app.js"; rm -rf "$T"; exit 1; }
        echo "page script parses (node --check app.js)"
        # 2026-12-10l: the page's decimal formatter (exact string rounding: nearest, counters floor) against fixed cases
        node -e 'const s=require("fs").readFileSync(process.argv[1],"utf8"),m=s.match(/function fx.*/);if(!m)process.exit(3);eval(m[0]);const c=[["15.065",2,0,"15.07"],["-5.68",1,0,"-5.7"],["64321.5",0,1,"64321"],["64321.9",0,1,"64321"],["64321.5",0,0,"64322"],["0.05",1,0,"0.1"],["0.04",1,0,"0.0"],["-0.04",1,0,"0.0"],["5",2,0,"5.00"],["0.00",0,0,"0"],["15.080",2,0,"15.08"],["12.6",1,0,"12.6"],["0.00",0,0,"0"],["-12.5",0,0,"-13"],["450.8",0,0,"451"],["1000",1,0,"1000.0"]];let bad=0;for(const t of c){const r=fx(t[0],t[1],t[2]);if(r!==t[3]){console.log("fx("+t[0]+","+t[1]+","+t[2]+")="+r+" want "+t[3]);bad=1}}process.exit(bad)' "$T/app.js" || { echo "WEB FAIL: page number formatter fx"; rm -rf "$T"; exit 1; }
        echo "page number formatter ok (fx: exact rounding, floor for counters)"
        node test/web/page_sim.js "$T/app.js" || { echo "WEB FAIL: page simulation (cells check, Stop, fault codes)"; rm -rf "$T"; exit 1; }
        python3 scripts/check_app_web_tiles.py || { echo "WEB FAIL: app / web Car tab differ"; rm -rf "$T"; exit 1; }
    else
        echo "test_web: no node: the page script syntax check is skipped (not a gate dependency)"
    fi
    rm -rf "$T"
elif [ "${CN_ALLOW_SKIP:-0}" = 1 ]; then
    echo "test_web: no python3: the JSON validity check is SKIPPED (CN_ALLOW_SKIP=1)"
else
    echo "WEB FAIL: no $PY found: the JSON validity check cannot run (CN_ALLOW_SKIP=1 accepts the skip)"; exit 1
fi
echo "web tests ok"
