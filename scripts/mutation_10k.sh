#!/bin/sh
# 2026-12-10k mutation check (Car Scanner comparison 10j + tab audit 10k): every mutation is applied to a scratch copy and the NEW tests must FAIL on it (= they fail on the 10i behaviour). The repository is never modified.
#   (1) request mask 0x0C again (10i)   (2) whitelist constant back to 0x0C   (3) no active-first sort   (4) active = bit2 instead of bit0   (5) since_clear = wrong bit   (6) active_count missing   (7) web page without the groups
#
# Usage: sh scripts/mutation_10k.sh    (needs gcc; run through WSL on Windows)
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_mut10k_$$)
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
    if cmp -s "$T/orig" "$T/r/$1"; then echo "MUTATION10K FAIL: the mutation did not change $1 ($2)"; fail=1; return 1; fi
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
        *" 0 failed"*) echo "MUTATION10K FAIL: '$1' SURVIVED ($2)"; fail=1 ;;
        *failed*) echo "mutation killed: $1  ($2)" ;;
        *) echo "MUTATION10K FAIL: '$1': the build or the run broke ($2)"; fail=1 ;;
    esac
}
expect_clean() {    # the unmutated tree must pass
    case "$2" in
        *" 0 failed"*) echo "baseline ok: $1 ($2)" ;;
        *) echo "MUTATION10K FAIL: baseline '$1' does not pass ($2)"; fail=1 ;;
    esac
}


POLLER=components/cn_poller/src/cn_poller.c
JSON=components/cn_web/src/cn_web_json.c
fresh
expect_clean "poller Car Scanner reply test" "$(run_poller webjob_dtc_car_scanner)"
expect_clean "web json decode test" "$(run_web web_ev_dtc_status_decoded)"

# (1)+(2) the 10i request mask 0x0C (constant, so the whitelist follows): the Car Scanner reply is never asked for
fresh; mutate components/safety_core/include/cn_uds_gate.h 's/#define CN_UDS_DTC_STATUS_MASK 0xAEu/#define CN_UDS_DTC_STATUS_MASK 0x0Cu/' &&
    { expect_killed "(1) mask 0x0C: poller test" "$(run_poller webjob_dtc_car_scanner)"
      expect_killed "(1) mask 0x0C: gate test" "$(run_main gate_dtc_read)"; }
# (2) the request is 0x0C but the whitelist says 0xAE: the gate refuses the read
fresh; mutate $POLLER 's/r.req\[2\] = CN_UDS_DTC_STATUS_MASK;/r.req[2] = 0x0Cu;/' &&
    expect_killed "(2) poller sends 0x0C" "$(run_poller webjob_dtc_car_scanner)"
# (3) no active-first order
fresh; mutate $JSON 's/if (act != (pass == 0u)) {/if (pass == 1u) {/' &&
    expect_killed "(3) no active-first sort" "$(run_web web_ev_dtc_status_decoded)"
# (4) active taken from bit 2
fresh; mutate $JSON 's/bool act = (st \& 0x01u) != 0u;/bool act = (st \& 0x04u) != 0u;/' &&
    expect_killed "(4) active from the wrong bit" "$(run_web web_ev_dtc_status_decoded)"
# (5) since_clear from the wrong bit
fresh; mutate $JSON 's/(st \& 0x20u) != 0u ? "true"/(st \& 0x10u) != 0u ? "true"/' &&
    expect_killed "(5) since_clear from the wrong bit" "$(run_web web_ev_dtc_status_decoded)"
# (6) no active_count
fresh; mutate $JSON 's/,\\"active_count\\":%u}", active_n/,\\"xactive_count\\":%u}", active_n/' &&
    expect_killed "(6) active_count missing" "$(run_web web_ev_dtc_status_decoded)"
# (7) the page has no groups
fresh; mutate components/cn_web/src/cn_web_html.c "s/\['Active now',1\]/['Now',1]/" &&
    expect_killed "(7) page without the Active now group" "$(run_web web_ev_dtc_status_decoded)"

# (8) tab audit: the dead signal CHARGE_STATE is listed again in /api/values
fresh; mutate $JSON 's/0x08, 0x09, 0x0A, 0x03, 0x04, 0x0F,/0x13, 0x08, 0x09, 0x0A, 0x03, 0x04, 0x0F,/' &&
    { expect_killed "(8) CHARGE_STATE listed again: contract list test" "$(run_web web_values_ids)"
      expect_killed "(8) CHARGE_STATE listed again: dead tiles test" "$(run_web web_page_has_no_dead_tiles)"; }
# (9) tab audit: the Car tab has its Charging (CHARGE_STATE) tile again
fresh; mutate components/cn_web/src/cn_web_html.c "s/\['Charging power',\['CHARGE_POWER'\],0,1\],/['Charging',['CHARGE_STATE'],0,1],['Charging power',['CHARGE_POWER'],0,1],/" &&
    expect_killed "(9) page with the CHARGE_STATE tile" "$(run_web web_page_has_no_dead_tiles)"
# (10) tab audit: More values lists every signal again
fresh; mutate components/cn_web/src/cn_web_html.c "s/MV=\['HV_VOLTAGE','HV_CURRENT','V12_ADAPTER'\]/MV=['HV_VOLTAGE','HV_CURRENT','V12_ADAPTER','DRIVE_STATE']/" &&
    expect_killed "(10) More values with a dead signal" "$(run_web web_page_has_no_dead_tiles)"
# (11) tab audit: the order of the Car tab (HV power, Charging power) is lost
fresh; mutate $JSON 's/0x01, 0x02, 0x05, 0x14, 0x06,/0x01, 0x02, 0x14, 0x05, 0x06,/' &&
    expect_killed "(11) Charging power before HV power" "$(run_web web_values_ids)"

[ $fail -eq 0 ] && echo "mutation check 10k ok ($n mutations killed, the clean tree passes)"
exit $fail
