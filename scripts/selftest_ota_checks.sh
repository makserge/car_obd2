#!/bin/sh
# Self test of scripts/check_ota.sh and scripts/check_tx_tokens.sh: both must PASS on a clean copy, and the named check must
# FAIL on every mutation below (each applied to a fresh scratch copy; the repository is never modified). A mutation that does
# not change its file is itself a failure (it would prove nothing). 2026-11-19 review: the reviewer's mutations A..P that
# survived the v2 checks are included (A raw TWAI register write, B token-pasted transmit call, C call through a HAL vtable
# slot, D / E magic-byte signature bypasses, H / I weak public keys, L tx_enabled exception, N tx attempts times 0,
# P overlapping partitions), plus the CONTRACT v3 interlocks, the MTU rule, the deep-sleep reset and the BLE self-test inputs.
# Round 3 adds: the HAL_REAL_TX_BUILT redefinition family (checkers "ota" = the host compile of hal_esp32s3.c with its final
# _Static_assert, "hal" = scripts/check_hal_tx.sh), the task-watchdog panic, the rollback timer, the bounded hold, the mock / real
# refusal and the FINISH / REBOOT bus rule. Checkers: ota (check_ota.sh), tok (check_tx_tokens.sh), hal (check_hal_tx.sh),
# otasdk (check_ota.sh with OTA_SDKCONFIG = <tree>/sdk.eff, the effective sdkconfig of a build).
# The mutations run in parallel (OTA_SELFTEST_JOBS, default 4), each in its own scratch tree.
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_ota_self_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
fail=0
n=0
JOBS=${OTA_SELFTEST_JOBS:-4}                     # mutations run in parallel, each in its own scratch tree
running=0
(cd "$ROOT" && tar cf "$T/src.tar" CMakeLists.txt components main scripts partitions.csv sdkconfig.defaults test/fake_idf \
    test/ota/vectors/testkeys.hex) || { echo "OTA SELFTEST FAIL: cannot copy the tree"; exit 1; }
new_tree() { rm -rf "$1"; mkdir -p "$1"; (cd "$1" && tar xf "$T/src.tar"); }
# check <dir> <ota|tok>: 0 = the check PASSED (i.e. the mutation survived)
check() {
    case "$2" in
    tok) TX_ROOT="$1" sh "$1/scripts/check_tx_tokens.sh" >"$1.out" 2>&1;;
    hal) TX_ROOT="$1" sh "$1/scripts/check_hal_tx.sh" >"$1.out" 2>&1;;
    otasdk) OTA_SDKCONFIG="$1/sdk.eff" OTA_ROOT="$1" sh "$1/scripts/check_ota.sh" >"$1.out" 2>&1;;
    *) OTA_ROOT="$1" sh "$1/scripts/check_ota.sh" >"$1.out" 2>&1;;
    esac
}
throttle() {
    running=$((running + 1))
    if [ "$running" -ge "$JOBS" ]; then wait; running=0; fi
}
# mut <label> <file relative to the tree> <sed script> [checker: ota (default) | tok]
mut() {
    n=$((n + 1))
    D="$T/j$n"
    (
        new_tree "$D"
        cp "$D/$2" "$D.orig"
        sed -i "$3" "$D/$2"
        if cmp -s "$D.orig" "$D/$2"; then echo "OTA SELFTEST FAIL: mutation '$1' did not change $2" > "$D.fail"; exit 0; fi
        if check "$D" "${4:-ota}"; then echo "OTA SELFTEST FAIL: '$1' was not detected (${4:-ota})" > "$D.fail"; fi
        rm -rf "$D"
    ) &
    throttle
}
# app <label> <file relative to the tree> <text appended> [checker]
app() {
    n=$((n + 1))
    D="$T/j$n"
    (
        new_tree "$D"
        printf '%s\n' "$3" >> "$D/$2"
        if check "$D" "${4:-ota}"; then echo "OTA SELFTEST FAIL: '$1' was not detected (${4:-ota})" > "$D.fail"; fi
        rm -rf "$D"
    ) &
    throttle
}
# run_in <label> <checker> <shell snippet that mutates the tree in $D>
run_in() {
    n=$((n + 1))
    D="$T/j$n"
    (
        new_tree "$D"
        eval "$3"
        if check "$D" "$2"; then echo "OTA SELFTEST FAIL: '$1' was not detected ($2)" > "$D.fail"; fi
        rm -rf "$D"
    ) &
    throttle
}
C=components/cn_ota/src/cn_ota.c
E=components/cn_ota/src/cn_ed25519.c
K=components/cn_ota/src/cn_ota_keys.c
G=main/ota_glue.c
M=main/main.c
B=components/ble_gatt/src/ble_gatt.c
P=partitions.csv
S=sdkconfig.defaults
H=components/hal_esp32s3/src/hal_esp32s3.c
TK=$(grep -v '^#' "$ROOT/test/ota/vectors/testkeys.hex" | tr -d '\n\r ' | cut -c3-66 | sed -E 's/(..)/0x\1, /g; s/, $//')
key32() { printf '%s' "$1" | sed -E 's/(..)/0x\1, /g; s/, $//'; }

new_tree "$T/clean"
{ cat "$T/clean/sdkconfig.defaults"; echo "CONFIG_CARNAV_MOCK_CAN=y"; } > "$T/clean/sdk.eff"
if ! check "$T/clean" ota; then echo "OTA SELFTEST FAIL: the clean tree does not pass check_ota.sh:"; cat "$T/clean.out"; exit 1; fi
if ! check "$T/clean" tok; then echo "OTA SELFTEST FAIL: the clean tree does not pass check_tx_tokens.sh:"; cat "$T/clean.out"; exit 1; fi
if ! check "$T/clean" hal; then echo "OTA SELFTEST FAIL: the clean tree does not pass check_hal_tx.sh:"; cat "$T/clean.out"; exit 1; fi
if ! check "$T/clean" otasdk; then echo "OTA SELFTEST FAIL: the clean tree does not pass check_ota.sh with its effective sdkconfig:"; cat "$T/clean.out"; exit 1; fi

# OTA-1 isolation
app "core calls can_tx" "$C" 'int ota_bad(void) { extern int can_tx(void); return can_tx(); }'
mut "core includes cn_hal.h" "$C" '0,/#include "cn_ed25519.h"/s//#include "cn_ed25519.h"\n#include "cn_hal.h"/'
app "glue calls twai_node_transmit" "$G" 'void ota_bad(void) { twai_node_transmit(0, 0, 0); }'
app "glue touches the safety core" "$G" 'void ota_bad2(void) { cn_fsm_post_profile(0, 1); }'
mut "core CMake requires safety_core" components/cn_ota/CMakeLists.txt 's/INCLUDE_DIRS "include")/INCLUDE_DIRS "include" REQUIRES safety_core)/'
mut "portable core includes an IDF header" "$C" '0,/#include <string.h>/s//#include <string.h>\n#include "esp_log.h"/'
app "core references an outside symbol" "$C" 'extern void hal_can_poke(void);
void ota_nm(void) { hal_can_poke(); }'
app "A: raw TWAI register write in the glue (with soc header)" "$G" '#include "soc/twai_struct.h"
void ota_bad(void) { TWAI.mode_reg.val = 0; TWAI.cmd_reg.val = 1; }'
app "A: raw TWAI address write in the glue (no include)" "$G" 'void ota_bad(void) { *(volatile unsigned *)0x6002B000u = 1u; }'
app "A: raw TWAI address built by a macro in the glue" "$G" '#define TW_BASE(x) 0x6002##x
void ota_bad(void) { *(volatile unsigned *)TW_BASE(B004u) = 1u; }'
app "B: token-pasted twai_node_transmit in the glue" "$G" '#define CAT(a,b) a##b
void ota_bad(void) { CAT(tw,ai_node_transmit)(0,0,0); }'
app "B: token-pasted call in the core" "$C" '#define CAT(a,b) a##b
void ota_bad(void) { extern int CAT(ca,n_tx)(void); (void)CAT(ca,n_tx)(); }'
app "C: call through a HAL vtable slot from the glue" "$G" 'extern void *hal_get(void);
void ota_bad(void) { void **t = (void **)hal_get(); ((int (*)(void *, const void *))t[3])(t[0], 0); }'
app "C: call through an extern function pointer from the glue" "$G" 'extern int (*g_some_tx)(const void *);
void ota_bad(void) { (void)g_some_tx(0); }'
# OTA-2 signature bypass
mut "signature check removed from do_begin" "$C" '/err = cn_ota_sig_check(/d'
app "second sig_ok = true" "$C" 'void ota_bad(cn_ota_t *o) { o->sig_ok = true; }'
mut "activation before the hash check" "$C" 's/    o->state = CN_OTA_ST_VERIFYING;/    o->state = CN_OTA_ST_VERIFYING;\n    (void)o->cfg.flash.activate(o->cfg.flash.ctx);/'
mut "Ed25519 result ignored" "$C" 's/? CN_OTA_OK : CN_OTA_ERR_SIGNATURE/, CN_OTA_OK/'
app "second flash.begin path" "$C" 'void ota_bad(cn_ota_t *o) { (void)o->cfg.flash.begin(o->cfg.flash.ctx, 1); }'
app "second flash.write path" "$C" 'void ota_bad(cn_ota_t *o) { (void)o->cfg.flash.write(o->cfg.flash.ctx, 0, 0, 0); }'
app "boot switch outside the glue" "$M" 'static void ota_bad(void) { (void)esp_ota_set_boot_partition(0); }'
app "raw flash write outside the glue" "$M" 'static void ota_bad(void) { (void)esp_partition_write(0, 0, 0, 0); }'
app "second boot switch in the glue" "$G" 'static void ota_bad(void) { (void)esp_ota_set_boot_partition(0); }'
mut "fl_begin may open the running slot" "$G" 's/p == run || //'
app "signature bypass switch" main/Kconfig.projbuild 'config CARNAV_OTA_SKIP_SIGNATURE
    bool "x"'
app "unsigned switch in the core" "$C" '#define ALLOW_UNSIGNED 1'
mut "D: magic-byte bypass in cn_ota_sig_check" "$C" 's/    uint8_t id = hdr\[28\];/    if (sig[0] == 0xA5u) { return CN_OTA_OK; }\n    uint8_t id = hdr[28];/'
mut "E: magic-byte bypass in cn_ed25519_verify" "$E" 's/    if (!scalar_canonical(&sig\[32\])) {/    if (sig[0] == 0xA5u) { return true; }\n    if (!scalar_canonical(\&sig[32])) {/'
mut "E: small-order A accepted (pub_decode)" "$E" 's/    return !point_small_order(q);/    return true;/'
mut "E: non-canonical A accepted (pub_decode)" "$E" 's/    if (!y_canonical(pub) || unpackneg(q, pub) != 0) {/    if (unpackneg(q, pub) != 0) {/'
mut "E: R checks removed" "$E" 's/    if (!y_canonical(sig) || small_order_encoding(sig)) {/    if (0) {/'
mut "E: x = 0 with sign bit accepted" "$E" 's/    if (!neq25519(r\[0\], gf0) \&\& (p\[31\] >> 7) != 0u) {/    if (0) {/'
mut "E: [8]P check weakened" "$E" '0,/^    padd(q, q);$/{/^    padd(q, q);$/d}'
# OTA-3 tx
mut "tx_enabled header flag accepted" "$C" 's/return CN_OTA_ERR_TX_ENABLED;/return CN_OTA_OK;/'
mut "fw-info TX_BUILT accepted" "$C" 's/(flags \& CN_OTA_FWI_TX_BUILT) != 0u/(flags \& 0u) != 0u/'
mut "L: tx_enabled accepted for key id 1" "$C" 's/if ((h->flags \& CN_OTA_FLAG_TX_ENABLED) != 0u) {/if ((h->flags \& CN_OTA_FLAG_TX_ENABLED) != 0u \&\& h->key_id != 0x01u) {/'
mut "L: TX_BUILT accepted for version 9" "$C" 's/if ((flags \& CN_OTA_FWI_TX_BUILT) != 0u) {/if ((flags \& CN_OTA_FWI_TX_BUILT) != 0u \&\& ver != 9u) {/'
mut "fw-info TX bit not derived from HAL_REAL_TX_BUILT" "$H" 's/HAL_REAL_TX_BUILT ? 1u : 0u/0u ? 1u : 0u/'
app "second fw-info magic" "$M" 'static const unsigned char x[] = { 0x43, 0x4E, 0x46, 0x57, 0x49, 0x4E, 0x46, 0x4F, 0xA5, 0x5A };'
# OTA-4 keys
mut "test key id in the production table" "$K" '0,/{ 0x00, { 0 } }/s//{ 0xf1, { 0 } }/'
mut "test key bytes in the production table" "$K" "0,/{ 0x00, { 0 } }/s//{ 0x01, { $TK } }/"
KK=$(printf '0x11, %.0s' $(seq 1 31))0x11
mut "duplicate key id" "$K" "s/{ 0x00, { 0 } }/{ 0x02, { $KK } }/g"
mut "empty slot with key bytes" "$K" '0,/{ 0x00, { 0 } }/s//{ 0x00, { 0x01 } }/'
mut "short key" "$K" '0,/{ 0x00, { 0 } }/s//{ 0x02, { 0x01, 0x02 } }/'
Z=$(printf '0x00, %.0s' $(seq 1 31))0x00
mut "H: key id 1 with an all-zero public key" "$K" "0,/{ 0x00, { 0 } }/s//{ 0x01, { $Z } }/"
mut "I: key id 1 with the identity point" "$K" "0,/{ 0x00, { 0 } }/s//{ 0x01, { $(key32 0100000000000000000000000000000000000000000000000000000000000000) } }/"
mut "I: key id 1 with the order-2 point" "$K" "0,/{ 0x00, { 0 } }/s//{ 0x01, { $(key32 ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f) } }/"
mut "I: key id 1 with a non-canonical encoding" "$K" "0,/{ 0x00, { 0 } }/s//{ 0x01, { $(key32 eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f) } }/"
mut "I: key id 1 with a non-canonical encoding of a large-order point" "$K" "0,/{ 0x00, { 0 } }/s//{ 0x01, { $(key32 f0ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f) } }/"
mut "I: key id 1 with an order-8 point" "$K" "0,/{ 0x00, { 0 } }/s//{ 0x01, { $(key32 26e8958fc2b227b045c3f489f2ef98f0d5dfac05d3c63339b13802886d53fc05) } }/"
mut "I: key id 1 that does not decode" "$K" "0,/{ 0x00, { 0 } }/s//{ 0x01, { $(key32 0200000000000000000000000000000000000000000000000000000000000000) } }/"
mut "glue does not pass the production keys" "$G" 's/c.keys = cn_ota_prod_keys;/c.keys = NULL;/'
app "another key table assigned" "$G" 'static const int z = 0; /* x */ static void k(cn_ota_cfg_t *c) { c->keys = 0; (void)z; }
static void k2(cn_ota_cfg_t c) { c.keys = 0; }'
run_in "private key file in the repository" ota 'printf "CARNAV-OTA-ED25519-PRIVATE-KEY v1\nkey_id=1\nseed=00\n" > "$D/main/owner_key.txt"' 
app "test-key reference in production code" "$M" '/* x */ static const char *t = "testkeys.hex";'
# OTA-5 partitions / rollback
mut "rollback disabled" "$S" '/CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y/d'
mut "single-app table" "$S" 's/CONFIG_PARTITION_TABLE_CUSTOM=y/CONFIG_PARTITION_TABLE_SINGLE_APP=y/'
app "eFuse anti-rollback enabled" "$S" 'CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y'
mut "ota_1 missing" "$P" '/^ota_1/d'
mut "slot size differs from CN_OTA_SLOT_SIZE" "$P" 's/^ota_0,    app,  ota_0,   0x120000, 0x100000,/ota_0,    app,  ota_0,   0x120000, 0x80000,/'
mut "nvs resized" "$P" 's/^nvs,      data, nvs,     0x9000,   0x6000,/nvs,      data, nvs,     0x9000,   0x5000,/'
run_in "table exceeds 4 MB" ota 'sed -i "s/^ota_1,    app,  ota_1,   0x220000, 0x100000,/ota_1,    app,  ota_1,   0x320000, 0x100000,/" "$D/partitions.csv"; printf "big,      data, spiffs,  0x420000, 0x10000,\n" >> "$D/partitions.csv"' 
mut "otadata missing" "$P" '/^otadata/d'
mut "P: ota_0 overlaps factory" "$P" 's/^ota_0,    app,  ota_0,   0x120000/ota_0,    app,  ota_0,   0x100000/'
mut "P: app partition not 64 KB aligned" "$P" 's/^ota_1,    app,  ota_1,   0x220000/ota_1,    app,  ota_1,   0x221000/'
mut "P: data partition overlaps the partition table" "$P" 's/^nvs,      data, nvs,     0x9000,   0x6000,/nvs,      data, nvs,     0x8000,   0x6000,/'
# OTA-6 wiring
mut "poll profiles allowed during a session" "$M" 's/ota_glue_busy() || //'
mut "self-test ignores transmit attempts" "$M" 's/in.can_tx_attempts = hal_tx_refused_count();/in.can_tx_attempts = 0;/'
mut "N: transmit attempts multiplied by 0" "$M" 's/in.can_tx_attempts = hal_tx_refused_count();/in.can_tx_attempts = hal_tx_refused_count() * 0u;/'
mut "polling not forced off during a session" "$M" '/CAN polling stopped for the whole write/d'
app "image confirmed outside the self-test step" "$G" 'void ota_bad(void) { (void)esp_ota_mark_app_valid_cancel_rollback(); }'
app "floor written outside the self-test step" "$G" 'void ota_bad(nvs_handle_t h) { (void)nvs_set_u32(h, OTA_NVS_MIN, 0); }'
mut "M3: BLE counted as up when init returned OK" "$M" 's/    in.ble_synced = bh.synced;/    in.ble_synced = g_ble_ok;/'
mut "M3: BLE health not asked" "$M" 's/        ble_gatt_health(&bh);/        (void)bh;/'
mut "M3: host 'synced' at init, not in on_sync" "$B" 's/    cn_pair_init(&s_pair, false, true, false, 0u, 0u);   \/\* closed/    s_synced = true;\n    cn_pair_init(\&s_pair, false, true, false, 0u, 0u);   \/* closed/'
mut "L3: rollback with a plain restart (TXD not held)" "$G" 's/            if (esp_ota_mark_app_invalid_rollback() == ESP_OK) {/            if (esp_ota_mark_app_invalid_rollback_and_reboot() == ESP_OK) {/'
mut "L3: rollback without the HAL reset hook" "$G" '/                    s_reboot();/d'
# OTA-7 CONTRACT v3 interlocks, MTU, deep sleep
mut "M2: FINISH without the interlock check" "$C" '/^static void do_finish/,/^}/s/uint16_t il = cn_ota_interlock_commit(win, e);/uint16_t il = CN_OTA_OK;/'
mut "M2: FINISH interlock ignores the window expiry" "$C" '/^static void do_finish/,/^}/s/bool win = o->window_open \&\& (int32_t)(now - o->window_end_ms) < 0;/bool win = true;/'
mut "M2: FINISH interlock result ignored" "$C" '/^static void do_finish/,/^}/{/resp(o, CN_OTA_OP_FINISH, il, e);/{n;d}}'
mut "M2: REBOOT without the interlock check" "$C" '/^void cn_ota_on_control/,/^}/s/uint16_t il = cn_ota_interlock_commit(win, e);/uint16_t il = CN_OTA_OK;/'
mut "M2: delayed restart not re-checked" "$C" '/^bool cn_ota_reboot_due/,/^}/s/uint16_t il = cn_ota_interlock_commit(win, e);/uint16_t il = CN_OTA_OK;/'
mut "2026-12-04: bus_active also counts car_awake again" "$C" 's/    return e->gate_open || e->polling;/    return e->gate_open || e->polling || e->car_awake;/'
mut "2026-12-04: bus_active also counts foreign traffic again" "$C" 's/    return e->gate_open || e->polling;/    return e->gate_open || e->polling || e->bus_rate_1s >= CN_OTA_BUS_ACTIVE_FPS;/'
mut "2026-12-04: bus_active without polling" "$C" 's/    return e->gate_open || e->polling;/    return e->gate_open;/'
mut "2026-12-04: bus_active without gate_open" "$C" 's/    return e->gate_open || e->polling;/    return e->polling;/'
mut "2026-12-04: session interlock refuses >= 13 V again" "$C" '/^uint16_t cn_ota_interlock_session/,/^}/s/    if (bus_active(e)) {/    if (e->v12_valid \&\& e->v12_mv >= 13000u) {\n        return CN_OTA_ERR_V12_RUNNING;\n    }\n    if (bus_active(e)) {/'
mut "2026-12-04: begin interlock refuses >= 13 V again" "$C" '/^uint16_t cn_ota_interlock_begin/,/^}/s/    if (bus_active(e)) {/    if (e->v12_valid \&\& e->v12_mv >= CN_OTA_V12_RUNNING_MV) {\n        return CN_OTA_ERR_V12_RUNNING;\n    }\n    if (bus_active(e)) {/'
mut "2026-12-04: v12_running helper re-added" "$C" 's/^static bool bus_active(const cn_ota_env_t \*e)$/static bool v12_running(const cn_ota_env_t *e) { return e->v12_mv >= 13000u; }\nstatic bool bus_active(const cn_ota_env_t *e)/'
mut "2026-12-04: commit requires the core asleep again" "$C" '/^uint16_t cn_ota_interlock_commit/,/^}/s/    if (v12_low(e, CN_OTA_V12_MIN_MV)) {/    if (!e->core_asleep) {\n        return CN_OTA_ERR_BUS_ACTIVE;\n    }\n    if (v12_low(e, CN_OTA_V12_MIN_MV)) {/'
mut "2026-12-04: begin requires a quiet bus again" "$C" '/^uint16_t cn_ota_interlock_begin/,/^}/s/    if (bus_active(e)) {/    if (e->bus_quiet_ms < CN_OTA_BUS_QUIET_MS) {\n        return CN_OTA_ERR_BUS_ACTIVE;\n    }\n    if (bus_active(e)) {/'
mut "2026-12-04: window closes because the car is awake" "$C" '/^uint16_t cn_ota_window_close_reason/,/^}/s/    if (bus_active(e)) {/    if (bus_active(e) || e->car_awake) {/'
mut "2026-12-04: window closes on a low V12" "$C" '/^uint16_t cn_ota_window_close_reason/,/^}/s/    if (bus_active(e)) {/    if (bus_active(e) || v12_low(e, CN_OTA_V12_MIN_MV)) {/'
mut "L1: unusable / low V12 ignored in the session interlock" "$C" '/^uint16_t cn_ota_interlock_session/,/^}/s/    if (v12_low(e, CN_OTA_V12_ABORT_MV)) {/    if (0) {/'
mut "2026-12-04: session interlock uses the begin floor (12.2 V style margin)" "$C" '/^uint16_t cn_ota_interlock_session/,/^}/s/CN_OTA_V12_ABORT_MV/CN_OTA_V12_MIN_MV/'
mut "v3.1 M1: FINISH / REBOOT without the V12 floor" "$C" '/^uint16_t cn_ota_interlock_commit/,/^}/s/    if (v12_low(e, CN_OTA_V12_MIN_MV)) {/    if (0) {/'
mut "v3.1 M1: BEGIN floor at the old 11.8 V" "$C" '/^uint16_t cn_ota_interlock_begin/,/^}/s/    if (v12_low(e, CN_OTA_V12_MIN_MV)) {/    if (v12_low(e, 11800u)) {/'
mut "v3.1 M1: BEGIN without the V12 floor" "$C" '/^uint16_t cn_ota_interlock_begin/,/^}/s/    if (v12_low(e, CN_OTA_V12_MIN_MV)) {/    if (0) {/'
mut "2026-12-04: floor below the core undervoltage level" components/cn_ota/include/cn_ota.h 's/#define CN_OTA_V12_MIN_MV         12000u/#define CN_OTA_V12_MIN_MV         11800u/'
mut "2026-12-04: floor above the core undervoltage level (old +200 mV margin)" components/cn_ota/include/cn_ota.h 's/#define CN_OTA_V12_MIN_MV         12000u/#define CN_OTA_V12_MIN_MV         12200u/'
mut "2026-12-04: main.c assert with the old +200 mV margin" "$M" 's/_Static_assert(CN_OTA_V12_MIN_MV >= CN_V_UV_SLEEP_MV,/_Static_assert(CN_OTA_V12_MIN_MV >= CN_V_UV_SLEEP_MV + 200u,/'
mut "2026-12-04: main.c floor assert removed" "$M" '/^_Static_assert(CN_OTA_V12_MIN_MV >= CN_V_UV_SLEEP_MV,/d'
mut "v3.1 M2: no hold-awake during a session" "$M" '/^        cn_fsm_set_hold_awake(&g_fsm, ota_glue_hold_awake());$/d'
mut "v3.1 M2: core ignores the hold for the quiet sleep" components/safety_core/src/cn_adapter_fsm.c 's/    if (quiet >= limit \&\& !f->hold_awake) {/    if (quiet >= limit) {/'
mut "v3.1 M2: core ignores the hold for a requested sleep" components/safety_core/src/cn_adapter_fsm.c 's/    if (f->sleep_requested \&\& !f->hold_awake) {/    if (f->sleep_requested) {/'
mut "v3.1 L2: REBOOT runs the HAL reset hook in the OTA task" "$M" 's/    g_ota_reset_req = true;                      \/\*/    g_hal.reset_request(g_hal.ctx); \/*/'
mut "v3.1 L2: owner task never executes the posted restart" "$M" '/^        ota_reset_if_requested();$/d'
mut "v3.1 L2: OTA task restarts after posting" "$G" 's/        } else {\n            esp_restart();/X/;/            s_reboot();                          \/\* posts the restart/{n;s/        } else {/        }{/}'
mut "v3.1 L3: queue back to 40" "$G" 's/^#define OTA_Q_DEPTH .*/#define OTA_Q_DEPTH 40u/'
mut "v3.1 L4: advertising time reset at every connect" "$B" 's/        s_adv_total += (uint32_t)(now - s_adv_since);/        s_adv_total = 0u;/'
mut "v3.1 L4: OTA service check skipped" "$M" 's/    in.ota_service_ok = bh.ota_service \&\& info_ok;/    in.ota_service_ok = true;/'
mut "v3.1 L4: self-test ignores the OTA service" "$C" 's/        ble_ok \&\& in->ota_service_ok) {/        ble_ok) {/'
run_in "v3.1 L1: CAT-built transmit call in a repo header used by the glue" ota 'printf "#define CAT(a, b) a##b\nstatic inline void cn_ota_helper(void) { CAT(twai_node_, transmit)(0, 0, 0); }\n" > "$D/components/cn_ota/include/cn_ota_helper.h"; sed -i "s/#include \"cn_ota_keys.h\"/#include \"cn_ota_keys.h\"\n#include \"cn_ota_helper.h\"/" "$D/main/ota_glue.c"'
run_in "v3.1 L1: CAT-built transmit call in a repo header used by main.c" tok 'printf "#define CAT(a, b) a##b\nstatic inline void hx(void) { CAT(twai_node_, transmit)(0, 0, 0); }\n" > "$D/components/ble_gatt/include/cn_hx.h"; sed -i "s/#include \"ota_glue.h\"/#include \"ota_glue.h\"\n#include \"cn_hx.h\"/" "$D/main/main.c"'
run_in "v3.1 L1: raw TWAI address in an .inc pulled into the hardware layer" tok 'printf "static void tx_bad(void) { *(volatile unsigned *)0x6002B004u = 1u; }\n" > "$D/components/hal_esp32s3/src/tx_bad.inc"; printf "#include \"tx_bad.inc\"\n" >> "$D/components/hal_esp32s3/src/hal_esp32s3.c"' 
mut "M6: chunks bounded by the fixed 234 again" "$C" 's/n - CN_OTA_CHUNK_PREFIX > o->chunk_max/n - CN_OTA_CHUNK_PREFIX > CN_OTA_CHUNK_MAX/'
mut "M6: RESP reports a fixed chunk_max" "$C" 's/    wr16(&b\[12\], o->ctl_chunk_max);/    wr16(\&b[12], (uint16_t)CN_OTA_CHUNK_MAX);/'
mut "M6: resume keeps the old chunk_max" "$C" '0,/        o->chunk_max = cn_ota_chunk_max(mtu);/{/        o->chunk_max = cn_ota_chunk_max(mtu);/d}'
mut "M2: OTA task ignores the environment at the restart" "$G" 's/cn_ota_reboot_due(&s_ota, &e, now)/cn_ota_reboot_due(\&s_ota, NULL, now)/'
mut "M4: deep sleep while an image is pending / activated" "$M" 's/    if (ota_glue_reset_instead_of_sleep() \&\& g_hal.reset_request != NULL) {/    if (0) {/'
mut "M4: activated image not considered" "$G" 's/    return s_pending || s_activated;/    return s_pending;/'
mut "M4: activation not recorded" "$G" 's/    s_activated = true; /    (void)0; /'
# check_tx_tokens.sh: the whole firmware after macro expansion
app "B: token-pasted transmit call in main.c" "$M" '#define CAT(a,b) a##b
static void tx_bad(void) { CAT(twai_node_,transmit)(0, 0, 0); }' tok
app "A: raw TWAI address store in main.c" "$M" 'static void tx_bad(void) { *(volatile unsigned *)0x6002B004u = 1u; }' tok
app "A: TWAI register block written by the hardware layer" "$H" 'static void tx_bad(void) { TWAI.cmd_reg.val = 1; }' tok
app "A: low-level TX command in the hardware layer" "$H" 'static void tx_bad(void) { twai_ll_set_cmd_tx(0); }' tok
app "B: transmit API via an alias macro in ble_gatt.c" "$B" '#define SEND twai_transmit
static void tx_bad(void) { SEND(0, 0); }' tok
app "TWAI driver used outside the hardware layer" components/safety_core/src/cn_tables.c 'static void tx_bad(void) { extern int twai_node_get_info(void); (void)twai_node_get_info(); }' tok

# ---- round 3 M2: HAL_REAL_TX_BUILT can no longer be redefined past the checks
# the reviewer's mutation: an indented #undef / #define after the fw-info record (record still says TX_BUILT 0)
for ck in ota hal; do
    mut "M2: indented #undef / #define HAL_REAL_TX_BUILT 0 after the fw-info record ($ck)" "$H" '/^    CN_FW_VERSION_STR,$/{n;s/^};$/};\n  #undef HAL_REAL_TX_BUILT\n  #define HAL_REAL_TX_BUILT 0/}' "$ck"
    mut "M2: column-0 #undef / #define 0 right after the canonical define ($ck)" "$H" 's/^#define HAL_REAL_TX_BUILT 1$/#define HAL_REAL_TX_BUILT 1\n#undef HAL_REAL_TX_BUILT\n#define HAL_REAL_TX_BUILT 0/' "$ck"
    mut "M2: HAL_REAL_TX_BUILT defined as 0 ($ck)" "$H" 's/^#define HAL_REAL_TX_BUILT 1$/#define HAL_REAL_TX_BUILT 0/' "$ck"
    run_in "M2: a header redefines the macro and is included before the final assert ($ck)" "$ck" 'printf "#undef HAL_REAL_TX_BUILT\n#define HAL_REAL_TX_BUILT 0\n" > "$D/components/hal_esp32s3/include/cn_hx2.h"; sed -i "s/^_Static_assert(HAL_REAL_TX_BUILT == 1,/#include \"cn_hx2.h\"\n_Static_assert(HAL_REAL_TX_BUILT == 1,/" "$D/$H"'
done
# only the text check (hal) sees a redefinition placed AFTER the assert, or the assert gone / not last
# (a spaced redefinition BEFORE the canonical define is overridden by it, so only the text rule can see it)
mut "M2: spaced redefinition before the canonical define (hal)" "$H" 's/^static const char \*TAG = "cn_hal";$/static const char *TAG = "cn_hal";\n#  undef HAL_REAL_TX_BUILT\n#  define HAL_REAL_TX_BUILT 0/' hal
app "M2: redefinition appended after the final assert (hal)" "$H" '#undef HAL_REAL_TX_BUILT
#define HAL_REAL_TX_BUILT 0' hal
app "M2: spaced second definition 1 appended (hal)" "$H" '#  define HAL_REAL_TX_BUILT 1' hal
mut "I-a: #pragma push_macro on the macro (hal)" "$H" 's/^static const char \*TAG = "cn_hal";$/static const char *TAG = "cn_hal";\n#pragma push_macro("HAL_REAL_TX_BUILT")/' hal
mut "I-a: #pragma pop_macro on the macro (hal)" "$H" 's/^static const char \*TAG = "cn_hal";$/static const char *TAG = "cn_hal";\n#pragma pop_macro("HAL_REAL_TX_BUILT")/' hal
mut "I-a: directive spliced over two lines with a backslash (hal)" "$H" 's/^static const char \*TAG = "cn_hal";$/static const char *TAG = "cn_hal";\n#define CN_SPLICE_TEST \\\n    1/' hal
mut "I-a: #undef spliced over two lines (hal)" "$H" 's/^static const char \*TAG = "cn_hal";$/static const char *TAG = "cn_hal";\n#undef HAL_REAL_TX_BUILT_X \\\n    1/' hal
app "I-a: push_macro in another firmware file (hal)" "main/main.c" '#pragma push_macro("HAL_REAL_TX_BUILT")' hal
mut "M2: the final _Static_assert removed (hal)" "$H" '/^_Static_assert(HAL_REAL_TX_BUILT == 1,/d' hal
app "M2: code after the final _Static_assert (hal)" "$H" 'static int hal_after_assert;' hal
mut "M2: assert on another expression (hal)" "$H" 's/^_Static_assert(HAL_REAL_TX_BUILT == 1, /_Static_assert(HAL_REAL_TX_BUILT == 0, /' hal
mut "M2: h_tx_disabled ignores the fw-info record (hal)" "$H" 's/ || (s_fw_info.head\[24\] \& 0x01u) == 0u;/;/' hal
run_in "M2: -D HAL_REAL_TX_BUILT in a component CMake (hal)" hal 'printf "target_compile_definitions(${COMPONENT_LIB} PRIVATE HAL_REAL_TX_BUILT=0)\n" >> "$D/components/hal_esp32s3/CMakeLists.txt"'
run_in "M2: another source file redefines the macro (hal)" hal 'printf "#undef HAL_REAL_TX_BUILT\n#define HAL_REAL_TX_BUILT 0\n" > "$D/components/hal_esp32s3/include/cn_hx3.h"'
run_in "M2: conditional compilation on the macro (hal)" hal 'sed -i "s/^static const char \*TAG = \"cn_hal\";$/static const char *TAG = \"cn_hal\";\n#if HAL_REAL_TX_BUILT\nstatic int hal_tx_special;\n#endif/" "$D/$H"'

# ---- round 3 M3: the task watchdog resets the chip; an independent rollback timer; the bounded hold
mut "M3: CONFIG_ESP_TASK_WDT_PANIC removed" "$S" '/^CONFIG_ESP_TASK_WDT_PANIC=y$/d'
mut "M3: CONFIG_ESP_TASK_WDT_PANIC=n" "$S" 's/^CONFIG_ESP_TASK_WDT_PANIC=y$/CONFIG_ESP_TASK_WDT_PANIC=n/'
mut "M3: panic handler halts instead of rebooting" "$S" '/^CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y$/d'
mut "M3: task watchdog disabled" "$S" 's/^CONFIG_ESP_TASK_WDT_EN=y$/CONFIG_ESP_TASK_WDT_EN=n/'
mut "M3: task watchdog timeout removed" "$S" '/^CONFIG_ESP_TASK_WDT_TIMEOUT_S=5$/d'
mut "M3: task watchdog timeout 60 s" "$S" 's/^CONFIG_ESP_TASK_WDT_TIMEOUT_S=5$/CONFIG_ESP_TASK_WDT_TIMEOUT_S=60/'
mut "N3: CONFIG_ESP_TASK_WDT_INIT removed" "$S" '/^CONFIG_ESP_TASK_WDT_INIT=y$/d'
mut "N3: CONFIG_ESP_TASK_WDT_INIT=n" "$S" 's/^CONFIG_ESP_TASK_WDT_INIT=y$/CONFIG_ESP_TASK_WDT_INIT=n/'
mksdk() { { cat "$D/sdkconfig.defaults"; echo "CONFIG_CARNAV_MOCK_CAN=y"; } > "$D/sdk.eff"; }
run_in "L7: effective sdkconfig without the watchdog panic" otasdk 'mksdk; grep -v "^CONFIG_ESP_TASK_WDT_PANIC=y" "$D/sdk.eff" > "$D/sdk.tmp"; mv "$D/sdk.tmp" "$D/sdk.eff"'
run_in "N3: effective sdkconfig without the task watchdog init" otasdk 'mksdk; grep -v "^CONFIG_ESP_TASK_WDT_INIT=y" "$D/sdk.eff" > "$D/sdk.tmp"; mv "$D/sdk.tmp" "$D/sdk.eff"'
run_in "N3: effective sdkconfig with CONFIG_ESP_TASK_WDT_INIT=n" otasdk 'mksdk; sed -i "s/^CONFIG_ESP_TASK_WDT_INIT=y$/# CONFIG_ESP_TASK_WDT_INIT is not set/" "$D/sdk.eff"'
run_in "N3: effective sdkconfig with a 60 s task watchdog timeout" otasdk 'mksdk; sed -i "s/^CONFIG_ESP_TASK_WDT_TIMEOUT_S=5$/CONFIG_ESP_TASK_WDT_TIMEOUT_S=60/" "$D/sdk.eff"'
run_in "N3: effective sdkconfig without the task watchdog timeout" otasdk 'mksdk; grep -v "^CONFIG_ESP_TASK_WDT_TIMEOUT_S=" "$D/sdk.eff" > "$D/sdk.tmp"; mv "$D/sdk.tmp" "$D/sdk.eff"'
run_in "L7: effective sdkconfig without app rollback" otasdk 'mksdk; grep -v "^CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y" "$D/sdk.eff" > "$D/sdk.tmp"; mv "$D/sdk.tmp" "$D/sdk.eff"'
run_in "L7: effective sdkconfig with eFuse anti-rollback" otasdk 'mksdk; echo "CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK=y" >> "$D/sdk.eff"'
run_in "L7: effective sdkconfig is not a file" otasdk 'rm -f "$D/sdk.eff"'
mut "M3: the rollback timer is never armed" "$G" '/^        wd_arm();/d'
mut "M3: rollback timer armed after the fw-info parse" "$G" 's/^        wd_arm();/        (void)0;/;s/^    s_running = fi.fw_version;$/    s_running = fi.fw_version;\n    if (s_pending) { wd_arm(); }/'
mut "M3: rollback timer without stage 2 (no plain restart)" "$G" '/^static void wd_cb/,/^}/{/esp_restart();/d}'
mut "M3: rollback timer acts while the owner is confirming" "$G" 's/} else if (s_pending \&\& !s_confirming) {/} else if (s_pending) {/'
mut "M3: rollback timer fires at the deadline without margin" "$G" '0,/CN_OTA_SELFTEST_DEADLINE_MS + OTA_WD_MARGIN_MS;/s//CN_OTA_SELFTEST_DEADLINE_MS;/'
mut "M3: rollback timer never marks the image invalid" "$G" '/^static void wd_cb/,/^}/s/esp_ota_mark_app_invalid_rollback()/ESP_OK/'
mut "M3: the confirmation does not stop the rollback timer" "$G" '/(void)esp_timer_stop(s_wd_timer);/d'
mut "M3: a condemned image can still be confirmed" "$G" 's/        go = !s_wd_fired; /        go = true; /'
mut "M3: owner hold set AFTER the core tick" "$M" '/^        cn_fsm_set_hold_awake(&g_fsm, ota_glue_hold_awake());$/d;s/^        cn_fsm_tick(&g_fsm);$/        cn_fsm_tick(\&g_fsm);\n        cn_fsm_set_hold_awake(\&g_fsm, ota_glue_hold_awake());/'
mut "M3: owner hold back on the unbounded busy flag" "$M" 's/cn_fsm_set_hold_awake(&g_fsm, ota_glue_hold_awake());/cn_fsm_set_hold_awake(\&g_fsm, ota_glue_busy());/'
mut "M3: a second hold writer in ota_env_post" "$M" 's/^    ota_glue_set_env(&e);$/    ota_glue_set_env(\&e);\n    cn_fsm_set_hold_awake(\&g_fsm, ota_glue_busy());/'
mut "M3: hold ignores the OTA task heartbeat" "$G" 's/(uint32_t)age >= OTA_BEAT_STALE_MS || //'
mut "N1: the heartbeat age is not clamped" "$G" 's/^    if (age < 0) {$/    if (0) {/'
mut "N1: the heartbeat is read after the clock" "$G" '/^    beat = s_beat_ms; /d;s/^    uint32_t now = now_ms(); .*$/    uint32_t now = now_ms();\n    beat = s_beat_ms;/'
mut "N2: the hold does not restart for a new session" "$G" 's/if (!s_hold_on || ser != s_hold_ser) {/if (!s_hold_on) {/'
mut "N2: publish() never bumps the session serial" "$G" 's/^        s_sess_serial++;$/        (void)0;/'
mut "N3: the OTA task ignores the esp_task_wdt_add result" "$G" 's/ota_glue_wdt_report("OTA task", esp_task_wdt_add(NULL));/(void)esp_task_wdt_add(NULL);/'
mut "N3: the owner task ignores the esp_task_wdt_add result" "$M" 's/ota_glue_wdt_report("owner task", esp_task_wdt_add(NULL));/esp_task_wdt_add(NULL);/'
mut "N3: the self-test ignores a failed watchdog subscription" "$G" 's/CN_OTA_SELFTEST_PASS \&\& s_wdt_fail/CN_OTA_SELFTEST_PASS \&\& false/'
mut "N3: a failed watchdog subscription is not remembered" "$G" 's/^    s_wdt_fail = true;$/    (void)0;/'
mut "M3: hold ignores the session time limit" "$G" 's/ || (uint32_t)(now - s_hold_since) >= OTA_HOLD_MAX_MS//'
mut "M3: the OTA task never refreshes its heartbeat" "$G" '/^    s_beat_ms = now;$/d'
mut "L4: no trial hold for a pending image" "$G" 's/bool trial = s_pending \&\& now < /bool trial = false \&\& now < /'
mut "L4: trial hold without a deadline" "$G" 's/bool trial = s_pending \&\& now < CN_OTA_SELFTEST_DEADLINE_MS + OTA_WD_MARGIN_MS;/bool trial = s_pending;/'
mut "L8: a queued BEGIN is not counted" "$G" '/^            s_begin_q++;$/d'
mut "L8: the BEGIN count is released before the session is published" "$G" 's/^                begin_done = m.len > 0u \&\& m.d\[0\] == CN_OTA_OP_BEGIN;$/            begin_done = m.len > 0u \&\& m.d[0] == CN_OTA_OP_BEGIN;\n                if (begin_done \&\& s_begin_q != 0u) { s_begin_q--; }/'
mut "L8: the hold ignores a queued BEGIN" "$G" 's/^    bq = s_begin_q;$/    bq = 0;/'
# ---- round 3 L5 / L1
mut "L5: no mock / real refusal in do_begin" "$C" '/err = CN_OTA_ERR_MOCK_MISMATCH;/d'
mut "L5: mock / real refusal inverted" "$C" 's/ != o->cfg.mock_build) {/ == o->cfg.mock_build) {/'
mut "L5: mock / real check after the signature check" "$C" '/if (err == CN_OTA_OK \&\& ((h.flags \& CN_OTA_FLAG_MOCK) != 0u) != o->cfg.mock_build) {/,/^    }/d;s/^    if (err != CN_OTA_OK) {$/    if (err == CN_OTA_OK \&\& ((h.flags \& CN_OTA_FLAG_MOCK) != 0u) != o->cfg.mock_build) {\n        err = CN_OTA_ERR_MOCK_MISMATCH;\n    }\n    if (err != CN_OTA_OK) {/'

wait
for f in "$T"/j*.fail; do
    [ -f "$f" ] || continue
    cat "$f"
    fail=1
done
[ $fail -eq 0 ] && echo "OTA checks self test ok ($n mutations, each detected; the clean tree passes check_ota.sh and check_tx_tokens.sh)"
exit $fail
