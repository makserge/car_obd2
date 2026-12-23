#!/bin/sh
# Host test of the portable OTA core (components/cn_ota) and of the PC signing tool (tools/ota_sign.py).
#  1. scripts/check_ota.sh (OTA safety invariants) and its self test;
#  2. the C test binary: cn_ota + test/ota only (no safety core, no CAN code is linked: nm proves it);
#  3. tool round trip: the tool's Ed25519 self test, the shared vectors re-generated and compared with test/ota/vectors,
#     keygen (into a temp dir OUTSIDE the repo) -> sign a synthetic image + its (host-built) ELF through the release gate
#     -> verify with the tool, with the C core (cn_ota_tests --pkg) and with OpenSSL (if present); refusals: key file inside
#     the repo, TX-enabled image, wrong key, missing / foreign ELF, an ELF that links twai_node_transmit, weak public keys,
#     a small-order forgery in the tool's verify; check_elf_tx.sh --strict fails without an ELF.
# A missing nm or python3 is a FAILURE (round-3 L6), not a silent skip: only CN_ALLOW_SKIP=1 accepts it (and says so on screen).
# Usage: sh scripts/test_ota.sh [filter] [sanitize]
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
sh scripts/check_ota.sh || exit 1
sh scripts/check_tx_tokens.sh || exit 1
# the mutation self test proves the check scripts; it is not a sanitizer subject, so the sanitize run skips it
[ -n "$SAN" ] || sh scripts/selftest_ota_checks.sh || exit 1
BIN=build/cn_ota_tests
[ -n "$SAN" ] && BIN=build/cn_ota_tests_san
# shellcheck disable=SC2086
$CC -std=c11 -O1 -g -Wall -Wextra -Wconversion -Wshadow -Werror $SAN -DCN_TEST_USE_STDIO \
    -DCN_OTA_VEC_DIR="\"$ROOT/test/ota/vectors\"" \
    -Icomponents/cn_ota/include -Itest -Itest/ota \
    components/cn_ota/src/cn_ota.c components/cn_ota/src/cn_sha2.c components/cn_ota/src/cn_ed25519.c \
    test/cn_test.c test/ota/sim_boot.c test/ota/test_ota.c -o "$BIN" || exit 1
if command -v nm >/dev/null 2>&1; then
    if nm "$BIN" | tr -d '\r' | grep -Ei " [TtUu] .*(can_tx|twai|cn_can_tx_gate|cn_gate_|cn_fsm_|cn_isotp|hal_can)"; then
        echo "OTA FAIL: the OTA test binary links CAN-side code"; exit 1
    fi
    echo "OTA symbol check ok (the OTA core links no CAN / gate / fsm / HAL symbol)"
elif [ "${CN_ALLOW_SKIP:-0}" = 1 ]; then
    echo "test_ota: no nm: the OTA symbol check of the test binary is SKIPPED (CN_ALLOW_SKIP=1)"
else
    echo "OTA FAIL: no nm found: the 'links no CAN symbol' check of the OTA test binary cannot run (install binutils; CN_ALLOW_SKIP=1 accepts the skip)"
    exit 1
fi
./"$BIN" $1 || exit 1

# ---- 3. PC tool round trip ----
PY=${PYTHON:-python3}
export PYTHONDONTWRITEBYTECODE=1                     # no __pycache__ in the repository
if ! command -v "$PY" >/dev/null 2>&1; then
    if [ "${CN_ALLOW_SKIP:-0}" = 1 ]; then
        echo "test_ota: no python3: the PC tool round trip is SKIPPED (CN_ALLOW_SKIP=1)"
        exit 0
    fi
    echo "OTA FAIL: no $PY found: the PC tool round trip (signing tool, release gate, vectors) cannot run (CN_ALLOW_SKIP=1 accepts the skip, PYTHON=... names another interpreter)"
    exit 1
fi
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_ota_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
fail=0
bad() { echo "OTA TOOL FAIL: $1"; fail=1; }
$PY tools/ota_sign.py selftest >/dev/null || bad "Ed25519 self test"
$PY tools/ota_sign.py vector --out "$T/vec" >/dev/null || bad "vector generation"
for f in test/ota/vectors/*.hex; do
    cmp -s "$f" "$T/vec/$(basename "$f")" || bad "shared vector $(basename "$f") differs from the tool output (run: python3 tools/ota_sign.py vector)"
done
# keygen outside the repo; refused inside it
$PY tools/ota_sign.py keygen --key-id 7 --out "$T/k7.txt" >"$T/keygen.txt" || bad "keygen"
$PY tools/ota_sign.py keygen --key-id 7 --out "$ROOT/build/never_here.txt" >/dev/null 2>&1 && bad "keygen wrote a key inside the repository"
rm -f "$ROOT/build/never_here.txt"
$PY tools/ota_sign.py keygen --key-id 7 --out "$T/k7.txt" >/dev/null 2>&1 && bad "keygen overwrote an existing key"
$PY tools/ota_sign.py keygen --key-id 241 --out "$T/k241.txt" >/dev/null 2>&1 && bad "keygen accepted a test key id"
PUB=$($PY tools/ota_sign.py pubkey --key "$T/k7.txt" --hex) || bad "pubkey"
# synthetic app images: an ESP image header + esp_app_desc_t carrying SHA-256 of a (host-built) ELF, 3000 filler bytes and
# one fw-info record (board 1, version 42). The ELF stands in for the firmware ELF: the release gate binds the image to it,
# runs nm on it (host nm here) and the repository checks.
printf 'int main(void) { return 0; }\n' > "$T/ok.c"
printf 'void twai_node_transmit(void) {}\nint main(void) { twai_node_transmit(); return 0; }\n' > "$T/tx.c"
mkdir -p "$T/a" "$T/s" "$T/x" "$T/o" "$T/m" "$T/p"
$CC "$T/ok.c" -o "$T/a/app.elf" && $CC "$T/tx.c" -o "$T/s/app.elf" && $CC -O2 "$T/ok.c" -o "$T/o/app.elf" || bad "host ELF build"
cp "$T/a/app.elf" "$T/x/app.elf"
cp "$T/a/app.elf" "$T/m/app.elf"
cp "$T/a/app.elf" "$T/p/app.elf"
# the "generated sdkconfig of the build" (round-3 L7): sdkconfig.defaults plus the project's own choice, as a fresh IDF configure
# writes it; a variant without the task watchdog panic stands in for a stale configuration
{ cat sdkconfig.defaults; echo "CONFIG_CARNAV_MOCK_CAN=y"; } > "$T/sdkconfig"
grep -v '^CONFIG_ESP_TASK_WDT_PANIC=y' "$T/sdkconfig" > "$T/sdkconfig.nopanic"
{ cat "$T/sdkconfig"; echo "CONFIG_NOT_PART_OF_THE_BUILD=y"; } > "$T/sdkconfig.other"
$PY - "$T" <<'EOF' || bad "image synthesis"
import hashlib, struct, sys
sys.path.insert(0, "tools")
import ota_sign as o
t = sys.argv[1]
def image(elf, body):
    sha = hashlib.sha256(open(elf, "rb").read()).digest()
    desc = struct.pack("<IIII", o.APP_DESC_MAGIC, 0, 0, 0) + b"0.42.0".ljust(32, b"\0") + b"carnav_adapter".ljust(32, b"\0") \
        + bytes(32) + b"v5.5.5".ljust(32, b"\0") + sha
    desc = desc.ljust(256, b"\0")
    hdr = bytes([0xE9, 1, 2, 0x20]) + struct.pack("<I", 0x40380000) + bytes(16)
    return hdr + struct.pack("<II", 0x3C000020, len(desc) + len(body)) + desc + body
fill = bytes((i * 31 + 7) & 0xFF for i in range(3000))
ok = fill[:777] + o.make_fwinfo(1, 42, 0, "0.42.0-roundtrip") + fill[777:]
tx = fill[:10] + o.make_fwinfo(1, 43, o.FWINFO_FLAG_TX_BUILT, "0.43.0-tx") + fill[10:]
mock = fill[:500] + o.make_fwinfo(1, 44, o.FWINFO_FLAG_MOCK, "0.44.0-mock") + fill[500:]
assert o.APP_ELF_SHA_OFF == 176
for d, body in (("a", ok), ("s", ok), ("x", tx), ("o", ok), ("m", mock), ("p", ok)):
    img = image(t + "/" + d + "/app.elf", body)
    open(t + "/" + d + "/app.bin", "wb").write(img)
    open(t + "/" + d + "/expected.bin", "wb").write(img)     # what the stand-in elf2image "makes" of this ELF
bad = bytearray(open(t + "/a/app.bin", "rb").read()); bad[3000] ^= 0x01   # app_elf_sha256 kept, code byte changed
open(t + "/a/tampered.bin", "wb").write(bad)
open(t + "/plain.bin", "wb").write(ok)
EOF
# stand-in for esptool elf2image: "version" works; elf2image writes <dir of the ELF>/expected.bin to -o (the real esptool is
# exercised on dist/ by hand and documented in dist/size-summary.txt)
cat > "$T/fake_esptool.sh" <<'EOF'
#!/bin/sh
[ "$1" = version ] && { echo "fake esptool"; exit 0; }
out=""; last=""
while [ $# -gt 0 ]; do
    [ "$1" = -o ] && { out=$2; shift; }
    last=$1; shift
done
cp "$(dirname "$last")/expected.bin" "$out"
EOF
for d in a s x o m; do $PY tools/source_manifest.py --root . --elf "$T/$d/app.elf" --sdkconfig "$T/sdkconfig" --out "$T/$d/source-manifest.txt" >/dev/null || bad "manifest $d"; done
$PY tools/source_manifest.py --root . --elf "$T/p/app.elf" --sdkconfig "$T/sdkconfig.nopanic" --out "$T/p/source-manifest.txt" >/dev/null || bad "manifest p"
# round-3 L7: what the manifest covers, and how the sdkconfig is found / compared
grep -q '^sdkconfig_sha256=[0-9a-f]\{64\}$' "$T/a/source-manifest.txt" || bad "the manifest does not record the sdkconfig hash"
for f in scripts/check_ota.sh scripts/check_hal_tx.sh scripts/check_elf_tx.sh scripts/test_glue.sh tools/ota_sign.py tools/source_manifest.py sdkconfig.defaults; do
    grep -q "  $f\$" "$T/a/source-manifest.txt" || bad "the manifest does not list $f"
done
$PY tools/source_manifest.py --root . --check "$T/a/source-manifest.txt" --elf "$T/a/app.elf" --sdkconfig "$T/sdkconfig" >/dev/null 2>&1 || bad "manifest check refused the sdkconfig of its own build"
$PY tools/source_manifest.py --root . --check "$T/a/source-manifest.txt" --sdkconfig "$T/sdkconfig.other" >/dev/null 2>&1 && bad "manifest check accepted another sdkconfig"
mkdir -p "$T/sd"
cp "$T/a/source-manifest.txt" "$T/sd/source-manifest.txt"
$PY tools/source_manifest.py --root . --check "$T/sd/source-manifest.txt" >/dev/null 2>&1 && bad "manifest check passed without any sdkconfig to compare"
cp "$T/sdkconfig" "$T/sd/sdkconfig"
$PY tools/source_manifest.py --root . --check "$T/sd/source-manifest.txt" >/dev/null 2>&1 || bad "manifest check did not find the sdkconfig next to the manifest (dist/ layout)"
SIGN() { $PY tools/ota_sign.py sign --key "$T/k7.txt" --nm nm --esptool "sh $T/fake_esptool.sh" --sdkconfig "$T/sdkconfig" "$@"; }
SIGN --image "$T/a/app.bin" --elf "$T/a/app.elf" --out "$T/app.cnota" > "$T/sign.txt" 2>&1 || { bad "sign through the release gate"; cat "$T/sign.txt"; }
grep -q 'release gate: image == elf2image(ELF), source tree + scripts + sdkconfig == manifest of the build' "$T/sign.txt" || bad "the release gate did not regenerate / check the manifest"
grep -q 'release gate: scripts/check_ota.sh ok' "$T/sign.txt" || bad "the release gate did not run the repository checks"
grep -q 'release gate: scripts/check_elf_tx.sh ok' "$T/sign.txt" || bad "the release gate did not run check_elf_tx.sh --strict"
grep -q 'release gate: scripts/test_glue.sh ok' "$T/sign.txt" || bad "the release gate did not run test_glue.sh (round-3 M2)"
grep -q 'release gate: effective sdkconfig' "$T/sign.txt" || bad "the release gate did not check the effective sdkconfig (round-3 L7)"
# round-3 L7: the generated sdkconfig is bound to the build: another / stale one is refused, and the OTA rules apply to it
SIGN --image "$T/a/app.bin" --elf "$T/a/app.elf" --sdkconfig "$T/sdkconfig.other" --out "$T/x.cnota" > "$T/sdk1.txt" 2>&1 && bad "sign accepted a sdkconfig that differs from the one the build used"
grep -q "sdkconfig: differs" "$T/sdk1.txt" || bad "the foreign sdkconfig was refused for another reason"
SIGN --image "$T/p/app.bin" --elf "$T/p/app.elf" --sdkconfig "$T/sdkconfig.nopanic" --out "$T/x.cnota" > "$T/sdk2.txt" 2>&1 && bad "sign accepted a build whose effective sdkconfig has no CONFIG_ESP_TASK_WDT_PANIC=y"
grep -q "CONFIG_ESP_TASK_WDT_PANIC" "$T/sdk2.txt" || bad "the build without the watchdog panic was refused for another reason"
# round-3 L5: a mock image is refused with a production key (fast: before the gate), and a test / dev key may sign one
SIGN --image "$T/m/app.bin" --elf "$T/m/app.elf" --out "$T/x.cnota" > "$T/mock1.txt" 2>&1 && bad "the tool signed a MOCK image with a production key"
grep -q "MOCK build" "$T/mock1.txt" || bad "the mock image was refused for another reason"
$PY - <<'EOF2' || bad "mock policy of the tool"
import sys
sys.path.insert(0, "tools")
import ota_sign as o
assert o.mock_key_refusal(o.FWINFO_FLAG_MOCK, 7) is not None            # production key + mock image
assert o.mock_key_refusal(o.FWINFO_FLAG_MOCK, 0xEF) is not None         # highest production id
assert o.mock_key_refusal(o.FWINFO_FLAG_MOCK, 0xF1) is None             # test key 1 may sign a mock image
assert o.mock_key_refusal(o.FWINFO_FLAG_MOCK, 0xF2) is None
assert o.mock_key_refusal(0, 7) is None                                 # a real image with a production key
assert o.mock_key_refusal(o.FWINFO_FLAG_TX_BUILT, 7) is None            # (TX_BUILT has its own refusal)
img = o.make_fwinfo(1, 5, o.FWINFO_FLAG_MOCK, "0.5.0-m") + bytes(100)
try:
    o.build_package(o.test_key_seed(1), 7, img)
    raise AssertionError("build_package signed a mock image with production key id 7")
except SystemExit:
    pass
pkg = o.build_package(o.test_key_seed(1), o.test_key_id(1), img)        # test key: allowed
assert o.parse_header(pkg)["flags"] & o.FLAG_MOCK
EOF2
$PY tools/ota_sign.py sign --key "$T/k7.txt" --image "$T/a/app.bin" --out "$T/x.cnota" >/dev/null 2>&1 && bad "sign without --elf"
SIGN --image "$T/a/app.bin" --elf "$T/o/app.elf" --out "$T/x.cnota" >/dev/null 2>&1 && bad "sign accepted an ELF that does not belong to the image"
SIGN --image "$T/a/tampered.bin" --elf "$T/a/app.elf" --out "$T/x.cnota" > "$T/tamper.txt" 2>&1 && bad "sign accepted an image that elf2image does not produce from the ELF (second review M3)"
grep -q "not what elf2image makes" "$T/tamper.txt" || bad "the tampered image was refused for another reason"
cp "$T/a/source-manifest.txt" "$T/a/good-manifest.txt"
sed -i '0,/  components\/cn_ota\/src\/cn_ota.c$/s/^[0-9a-f]\{8\}/00000000/' "$T/a/source-manifest.txt"
SIGN --image "$T/a/app.bin" --elf "$T/a/app.elf" --out "$T/x.cnota" > "$T/man.txt" 2>&1 && bad "sign accepted a tree that differs from the build's manifest"
grep -q "not the one this ELF was built from" "$T/man.txt" || bad "the manifest mismatch was refused for another reason"
rm -f "$T/a/source-manifest.txt"
SIGN --image "$T/a/app.bin" --elf "$T/a/app.elf" --out "$T/x.cnota" >/dev/null 2>&1 && bad "sign without a source manifest"
SIGN --image "$T/a/app.bin" --elf "$T/a/app.elf" --manifest "$T/o/source-manifest.txt" --out "$T/x.cnota" >/dev/null 2>&1 && bad "sign accepted the manifest of another ELF"
cp "$T/a/good-manifest.txt" "$T/a/source-manifest.txt"
$PY tools/ota_sign.py sign --key "$T/k7.txt" --nm nm --esptool "/nonexistent/esptool" --image "$T/a/app.bin" --elf "$T/a/app.elf" --out "$T/x.cnota" >/dev/null 2>&1 && bad "sign with a broken --esptool"
SIGN --image "$T/s/app.bin" --elf "$T/s/app.elf" --out "$T/x.cnota" > "$T/txs.txt" 2>&1 && bad "sign accepted an ELF that links twai_node_transmit"
grep -q "links the TWAI transmit API" "$T/txs.txt" || bad "the TX-linking ELF was refused for another reason"
# round-3 M1: an nm that ends its lines with CR LF (the Windows xtensa nm.exe seen from WSL) must not hide the symbol, in the tool
# and in check_elf_tx.sh (the stand-in prints the symbol list the real nm would)
printf '#!/bin/sh\nprintf "42010000 T app_main\\r\\n42010100 T twai_node_transmit\\r\\n"\n' > "$T/nm_crlf_tx.sh"
chmod +x "$T/nm_crlf_tx.sh"
$PY tools/ota_sign.py sign --key "$T/k7.txt" --nm "$T/nm_crlf_tx.sh" --esptool "sh $T/fake_esptool.sh" --sdkconfig "$T/sdkconfig" \
    --image "$T/a/app.bin" --elf "$T/a/app.elf" --out "$T/x.cnota" > "$T/crlf.txt" 2>&1 && bad "sign accepted an ELF listed with CR LF that links twai_node_transmit"
grep -q "links the TWAI transmit API" "$T/crlf.txt" || bad "the CR LF TX-linking ELF was refused for another reason"
NM="$T/nm_crlf_tx.sh" sh scripts/check_elf_tx.sh --strict "$T/a/app.elf" >/dev/null 2>&1 && bad "check_elf_tx.sh passed a CR LF nm listing twai_node_transmit (round-3 M1)"
SIGN --image "$T/plain.bin" --elf "$T/a/app.elf" --out "$T/x.cnota" >/dev/null 2>&1 && bad "sign accepted a file that is not an ESP-IDF app image"
$PY tools/ota_sign.py sign --key "$T/k7.txt" --nm /nonexistent/nm --esptool "sh $T/fake_esptool.sh" --image "$T/a/app.bin" --elf "$T/a/app.elf" --out "$T/x.cnota" >/dev/null 2>&1 && bad "sign without a working nm"
[ -f "$T/x.cnota" ] && bad "a refused sign left a package behind"
sh scripts/check_elf_tx.sh --strict "$T/none.elf" >/dev/null 2>&1 && bad "check_elf_tx.sh --strict passed without an ELF"
NM=nm sh scripts/check_elf_tx.sh --strict "$T/s/app.elf" >/dev/null 2>&1 && bad "check_elf_tx.sh passed an ELF with twai_node_transmit"
NM=nm sh scripts/check_elf_tx.sh --strict "$T/a/app.elf" >/dev/null 2>&1 || bad "check_elf_tx.sh --strict refused a clean ELF"
# weak public keys (review M1): refused by the tool's key check and by its verify (forged S = 0, small-order R)
for k in 0000000000000000000000000000000000000000000000000000000000000000 0100000000000000000000000000000000000000000000000000000000000000 \
         ecffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f eeffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f \
         f0ffffffffffffffffffffffffffffffffffffffffffffffffffffffffffff7f; do
    $PY tools/ota_sign.py checkpub "$k" >/dev/null && bad "checkpub accepted the weak key $k"
done
$PY tools/ota_sign.py checkpub "$($PY tools/ota_sign.py pubkey --test-key 1 --hex)" >/dev/null || bad "checkpub refused test key 1"
$PY - "$T" <<'EOF' || bad "forged package"
import sys
t = sys.argv[1]
d = bytearray(open(t + "/app.cnota", "rb").read())
d[-64:] = bytes([1] + [0] * 63)                       # R = identity (small order), S = 0
open(t + "/forged.cnota", "wb").write(d)
EOF
$PY tools/ota_sign.py verify --pub 0100000000000000000000000000000000000000000000000000000000000000 "$T/forged.cnota" >/dev/null && bad "tool verify accepted a small-order forgery"
$PY tools/ota_sign.py verify --pub "$PUB" "$T/app.cnota" >/dev/null || bad "tool verify of its own package"
./"$BIN" --pkg "$T/app.cnota" "$PUB" 7 || bad "the C core refused the tool-signed package"
WRONG=$($PY tools/ota_sign.py pubkey --test-key 1 --hex)
./"$BIN" --pkg "$T/app.cnota" "$WRONG" 7 >/dev/null && bad "the C core accepted a package with the wrong public key"
$PY tools/ota_sign.py verify --pub "$WRONG" "$T/app.cnota" >/dev/null && bad "tool verify accepted the wrong key"
SIGN --image "$T/x/app.bin" --elf "$T/x/app.elf" --out "$T/tx.cnota" >/dev/null 2>&1 && bad "the tool signed a TX-enabled image"
# a flipped image byte: tool verify and the C core refuse it
$PY - "$T/app.cnota" "$T/bad.cnota" <<'EOF' || bad "corruption"
import sys
d = bytearray(open(sys.argv[1], "rb").read()); d[128 + 1000] ^= 0x20; open(sys.argv[2], "wb").write(d)
EOF
$PY tools/ota_sign.py verify --pub "$PUB" "$T/bad.cnota" >/dev/null && bad "tool verify accepted a modified image"
./"$BIN" --pkg "$T/bad.cnota" "$PUB" 7 >/dev/null && bad "the C core accepted a modified image"
# independent check of the signature with OpenSSL (Ed25519, raw message = the 128 header bytes)
if command -v openssl >/dev/null 2>&1; then
    $PY - "$T" "$PUB" <<'EOF' || bad "openssl input"
import sys
t, pub = sys.argv[1], bytes.fromhex(sys.argv[2])
d = open(t + "/app.cnota", "rb").read()
open(t + "/h.bin", "wb").write(d[:128]); open(t + "/s.bin", "wb").write(d[-64:])
open(t + "/pub.der", "wb").write(bytes.fromhex("302a300506032b6570032100") + pub)
EOF
    if openssl pkeyutl -verify -pubin -inkey "$T/pub.der" -keyform DER -rawin -in "$T/h.bin" -sigfile "$T/s.bin" >/dev/null 2>&1; then
        echo "OpenSSL confirms the tool's Ed25519 signature"
    else
        bad "OpenSSL rejects the tool's signature"
    fi
else
    echo "test_ota: no openssl: independent signature check skipped"
fi
[ $fail -eq 0 ] && echo "OTA tool round trip ok (keygen, release-gated sign, verify in Python / C core / OpenSSL, refusals incl. foreign / TX-linking ELF and weak keys)"
exit $fail
