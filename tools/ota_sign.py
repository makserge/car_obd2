#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""CarNav adapter OTA package tool (Python 3.8+, standard library only, no third-party dependency).

Package layout and every field: OTA_PROTOCOL.md (CONTRACT v3), section 2. Design and key ceremony: OTA_DESIGN.md.

  keygen   create an Ed25519 signing key (private key file, owner's PC only, NEVER in the repository)
  pubkey   print the public key of a key file as the C initializer for components/cn_ota/src/cn_ota_keys.c
  checkpub check a public key (hex): canonical encoding, on the curve, not of small order (exit 0 = usable)
  sign     build a signed package  header(128) | image | signature(64)  from an ESP-IDF app image AND its ELF, after the
           release gate: the image is regenerated from the ELF with esptool elf2image (the project's flash parameters)
           and must be byte-identical; the build's source manifest (source-manifest.txt next to the ELF, written by the
           IDF build) must belong to this ELF and the working tree must still match it; no TWAI transmit symbol in the
           ELF (nm); and the repository checks check_hal_tx.sh, check_tx_callers.sh, check_tx_tokens.sh, check_ota.sh and
           check_elf_tx.sh --strict all pass (a failure OR a skip refuses; run it in WSL / Linux with sh and gcc)
  verify   check a package against a public key (hex) or a key file
  inspect  print the header and the image's fw-info record
  vector   write the shared C test vectors (test/ota/vectors/*.hex), signed with the PUBLIC TEST KEYS
  selftest RFC 8032 known-answer test of the built-in Ed25519 code

Test keys: `--test-key 1` / `--test-key 2` are deterministic, PUBLICLY KNOWN keys (key ids 0xF1 / 0xF2). They exist for the
host tests only. A production firmware never contains them (scripts/check_ota.sh rule OTA-4 refuses them; it runs in
`make test` and in the release gate of `sign`).

What the release gate is and is not: it binds the package to the ELF that was checked, and refuses an ELF that links the
TWAI transmit API or a source tree that fails the repository checks. Those checks are lint-level guards against accidents
(text, preprocessed tokens, symbols); a signed image is arbitrary code, and its safety ultimately rests on the owner signing
only firmware built from a reviewed tree (OTA_DESIGN.md sections 1 and 7).
"""
import argparse
import hashlib
import os
import re
import shlex
import stat
import struct
import subprocess
import sys
import tempfile
import zlib

sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))
import source_manifest  # noqa: E402  (tools/source_manifest.py, standard library only)

# ----------------------------------------------------------------------------------------------- format constants
MAGIC = b"CNOTAHDR"
FORMAT_VERSION = 1
HEADER_LEN = 128
SIG_LEN = 64
SIG_ALG_ED25519 = 1
FLAG_TX_ENABLED = 0x01
FLAG_MOCK = 0x02
FLAGS_KNOWN = FLAG_TX_ENABLED | FLAG_MOCK
FWINFO_MAGIC = b"CNFWINFO" + bytes([0xA5, 0x5A, 0xC3, 0x3C, 0x96, 0x69, 0x0F, 0xF0])
FWINFO_LEN = 64
FWINFO_FLAG_TX_BUILT = 0x01
FWINFO_FLAG_MOCK = 0x02
SLOT_SIZE = 0x100000           # partitions.csv: ota_0 / ota_1 are 1 MB each
IMAGE_MIN = FWINFO_LEN
BOARDS = {1: "WICAN_S3_V300", 2: "WICAN_PRO_S3", 3: "WICAN_C3"}
TEST_KEY_ID_MIN = 0xF0         # key ids 0xF0..0xFF are reserved for the public test keys
HDR_FMT = "<8sHHIIIIBBH32s32s32s"
FWI_FMT = "<16sIIII32s"
assert struct.calcsize(HDR_FMT) == HEADER_LEN and struct.calcsize(FWI_FMT) == FWINFO_LEN
KEYFILE_TAG = "CARNAV-OTA-ED25519-PRIVATE-KEY v1"
REPO_ROOT = os.path.realpath(os.path.join(os.path.dirname(os.path.abspath(__file__)), ".."))

# ----------------------------------------------------------------------------------------------- Ed25519 (RFC 8032)
# Straight transcription of the RFC 8032 section 6 reference algorithm (pure Python, slow but only a few signatures).
_p = 2 ** 255 - 19
_L = 2 ** 252 + 27742317777372353535851937790883648493


def _inv(x):
    return pow(x, _p - 2, _p)


_d = -121665 * _inv(121666) % _p
_I = pow(2, (_p - 1) // 4, _p)


def _recover_x(y, sign):
    if y >= _p:
        return None
    x2 = (y * y - 1) * _inv(_d * y * y + 1)
    if x2 == 0:
        return None if sign else 0
    x = pow(x2, (_p + 3) // 8, _p)
    if (x * x - x2) % _p != 0:
        x = x * _I % _p
    if (x * x - x2) % _p != 0:
        return None
    if (x & 1) != sign:
        x = _p - x
    return x


_gy = 4 * _inv(5) % _p
_gx = _recover_x(_gy, 0)
_G = (_gx, _gy, 1, _gx * _gy % _p)


def _add(P, Q):
    A = (P[1] - P[0]) * (Q[1] - Q[0]) % _p
    B = (P[1] + P[0]) * (Q[1] + Q[0]) % _p
    C = 2 * P[3] * Q[3] * _d % _p
    D = 2 * P[2] * Q[2] % _p
    E, F, G, H = B - A, D - C, D + C, B + A
    return (E * F % _p, G * H % _p, F * G % _p, E * H % _p)


def _mul(s, P):
    Q = (0, 1, 1, 0)
    while s > 0:
        if s & 1:
            Q = _add(Q, P)
        P = _add(P, P)
        s >>= 1
    return Q


def _eq(P, Q):
    return (P[0] * Q[2] - Q[0] * P[2]) % _p == 0 and (P[1] * Q[2] - Q[1] * P[2]) % _p == 0


def _compress(P):
    zi = _inv(P[2])
    x = P[0] * zi % _p
    y = P[1] * zi % _p
    return (y | ((x & 1) << 255)).to_bytes(32, "little")


def _decompress(s):
    if len(s) != 32:
        return None
    y = int.from_bytes(s, "little")
    sign = y >> 255
    y &= (1 << 255) - 1
    x = _recover_x(y, sign)
    if x is None:
        return None
    return (x, y, 1, x * y % _p)


def _h_modl(b):
    return int.from_bytes(hashlib.sha512(b).digest(), "little") % _L


def _expand(seed):
    if len(seed) != 32:
        raise ValueError("Ed25519 seed must be 32 bytes")
    h = hashlib.sha512(seed).digest()
    a = int.from_bytes(h[:32], "little")
    a &= (1 << 254) - 8
    a |= 1 << 254
    return a, h[32:]


def ed25519_public(seed):
    a, _ = _expand(seed)
    return _compress(_mul(a, _G))


def ed25519_sign(seed, msg):
    a, prefix = _expand(seed)
    A = _compress(_mul(a, _G))
    r = _h_modl(prefix + msg)
    Rs = _compress(_mul(r, _G))
    s = (r + _h_modl(Rs + A + msg) * a) % _L
    return Rs + s.to_bytes(32, "little")


def _small_order(P):
    """[8]P is the neutral element: P is one of the 8 torsion points"""
    Q = _mul(8, P)
    return Q[0] % _p == 0 and (Q[1] - Q[2]) % _p == 0


def pubkey_ok(pub):
    """the device's rule (cn_ed25519_pubkey_ok): canonical encoding, on the curve, x = 0 only with sign 0, not small order.
    A small-order key (all-zero, identity, order 2 / 4 / 8) lets anyone forge a signature with S = 0."""
    if len(pub) != 32:
        return False
    A = _decompress(pub)
    return A is not None and not _small_order(A)


def ed25519_verify(pub, msg, sig):
    """strict RFC 8032 verification, same rules as the C verifier: S < L, A and R canonical, A and R not of small order"""
    if len(pub) != 32 or len(sig) != 64:
        return False
    if not pubkey_ok(pub):
        return False
    A = _decompress(pub)
    R = _decompress(sig[:32])
    if A is None or R is None or _small_order(R):
        return False
    s = int.from_bytes(sig[32:], "little")
    if s >= _L:
        return False
    h = _h_modl(sig[:32] + pub + msg)
    return _eq(_mul(s, _G), _add(R, _mul(h, A)))


def selftest():
    # RFC 8032 section 7.1, TEST 1 (empty message)
    sk = bytes.fromhex("9d61b19deffd5a60ba844af492ec2cc44449c5697b326919703bac031cae7f60")
    pk = bytes.fromhex("d75a980182b10ab7d54bfed3c964073a0ee172f3daa62325af021a68f707511a")
    sig = bytes.fromhex("e5564300c360ac729086e2cc806e828a84877f1eb8e5d974d873e065224901555fb8821590a33bacc61e39701cf9b46bd25bf5f0595bbe24655141438e7a100b")
    ok = ed25519_public(sk) == pk and ed25519_sign(sk, b"") == sig and ed25519_verify(pk, b"", sig)
    ok = ok and not ed25519_verify(pk, b"x", sig)
    return ok


# ----------------------------------------------------------------------------------------------- test keys (PUBLIC)
def test_key_seed(n):
    """Deterministic, PUBLICLY KNOWN test keys. Never use them for a real adapter."""
    if n not in (1, 2):
        raise SystemExit("test key must be 1 or 2")
    return hashlib.sha256(b"carnav-ota PUBLIC TEST KEY %d - never use in production" % n).digest()


def test_key_id(n):
    return 0xF0 + n


# ----------------------------------------------------------------------------------------------- key files
def _inside_repo(path):
    p = os.path.realpath(os.path.abspath(path))
    return p == REPO_ROOT or p.startswith(REPO_ROOT + os.sep)


def write_keyfile(path, key_id, seed):
    if _inside_repo(path):
        raise SystemExit("refused: the private key must not be written inside the repository (%s)" % REPO_ROOT)
    if os.path.exists(path):
        raise SystemExit("refused: %s exists (never overwrite a signing key)" % path)
    fd = os.open(path, os.O_WRONLY | os.O_CREAT | os.O_EXCL, 0o600)
    with os.fdopen(fd, "w") as f:
        f.write("%s\nkey_id=%d\nseed=%s\n" % (KEYFILE_TAG, key_id, seed.hex()))
    try:
        os.chmod(path, stat.S_IRUSR | stat.S_IWUSR)
    except OSError:
        pass


def read_keyfile(path):
    with open(path, "r") as f:
        lines = [ln.strip() for ln in f.read().splitlines() if ln.strip()]
    if not lines or lines[0] != KEYFILE_TAG:
        raise SystemExit("not a CarNav OTA key file: %s" % path)
    kv = dict(ln.split("=", 1) for ln in lines[1:])
    key_id = int(kv["key_id"])
    seed = bytes.fromhex(kv["seed"])
    if len(seed) != 32 or not 1 <= key_id < TEST_KEY_ID_MIN:
        raise SystemExit("bad key file %s" % path)
    return key_id, seed


def resolve_key(args):
    if getattr(args, "test_key", None):
        return test_key_id(args.test_key), test_key_seed(args.test_key)
    if not getattr(args, "key", None):
        raise SystemExit("give --key FILE (or --test-key N for the PUBLIC test keys)")
    return read_keyfile(args.key)


# ----------------------------------------------------------------------------------------------- fw-info / header
def find_fwinfo(image):
    pos = []
    i = image.find(FWINFO_MAGIC)
    while i >= 0:
        pos.append(i)
        i = image.find(FWINFO_MAGIC, i + 1)
    if len(pos) != 1:
        raise SystemExit("image must contain exactly one fw-info record, found %d" % len(pos))
    if pos[0] + FWINFO_LEN > len(image):
        raise SystemExit("fw-info record truncated")
    m, board, ver, flags, rsv, vstr = struct.unpack_from(FWI_FMT, image, pos[0])
    return {"offset": pos[0], "board_id": board, "fw_version": ver, "flags": flags, "reserved": rsv,
            "version_str": vstr}


def make_fwinfo(board_id, fw_version, flags, version_str):
    return struct.pack(FWI_FMT, FWINFO_MAGIC, board_id, fw_version, flags, 0, pad_vstr(version_str))


def pad_vstr(s):
    b = s.encode("ascii") if isinstance(s, str) else s
    if not 1 <= len(b) <= 31 or any(c < 0x20 or c > 0x7E for c in b):
        raise SystemExit("version string must be 1..31 printable ASCII characters")
    return b + b"\0" * (32 - len(b))


def make_header(board_id, fw_version, image, flags, key_id, version_str):
    return struct.pack(HDR_FMT, MAGIC, FORMAT_VERSION, HEADER_LEN, board_id, fw_version, len(image), flags,
                       key_id, SIG_ALG_ED25519, 0, hashlib.sha256(image).digest(), pad_vstr(version_str), b"\0" * 32)


def parse_header(h):
    if len(h) < HEADER_LEN:
        raise ValueError("truncated header")
    f = struct.unpack_from(HDR_FMT, h, 0)
    keys = ["magic", "format_version", "header_len", "board_id", "fw_version", "image_len", "flags", "key_id",
            "sig_alg", "reserved0", "image_sha256", "version_str", "reserved"]
    return dict(zip(keys, f))


def mock_key_refusal(fwinfo_flags, key_id):
    """round-3 L5: a MOCK image (scenario data, no real CAN) must never carry a production signature: a real adapter would
    refuse it (header MOCK flag != build), but the signed file would be a wrong-image hazard and a production key must not
    vouch for a mock build. A test / dev key (id 0xF0..0xFF) may sign mock images (host tests, mock-device bench). None = ok."""
    if fwinfo_flags & FWINFO_FLAG_MOCK and key_id < TEST_KEY_ID_MIN:
        return ("refused: the image is a MOCK build (fw-info mock=1) and key id 0x%02x is a production key; "
                "mock images may only be signed with a test / dev key (id >= 0xF0, --test-key)" % key_id)
    return None


def build_package(seed, key_id, image, allow_tx=False, board_override=None):
    fi = find_fwinfo(image)
    why = mock_key_refusal(fi["flags"], key_id)
    if why:
        raise SystemExit(why)
    tx = bool(fi["flags"] & FWINFO_FLAG_TX_BUILT)
    if tx and not allow_tx:
        raise SystemExit("refused: the image is a TX-enabled build (fw-info tx_built=1); such an image is NEVER "
                         "accepted over the air. Flash it by USB cable (README_BUILD.md).")
    if len(image) > SLOT_SIZE or len(image) < IMAGE_MIN:
        raise SystemExit("image size %d outside %d..%d" % (len(image), IMAGE_MIN, SLOT_SIZE))
    flags = (FLAG_TX_ENABLED if tx else 0) | (FLAG_MOCK if fi["flags"] & FWINFO_FLAG_MOCK else 0)
    board = fi["board_id"] if board_override is None else board_override
    vstr = fi["version_str"].split(b"\0", 1)[0]
    hdr = make_header(board, fi["fw_version"], image, flags, key_id, vstr)
    return hdr + image + ed25519_sign(seed, hdr)


def check_package(pkg, pub):
    """Mirror of the device rules that need no device state. Returns a list of problems (empty = ok)."""
    errs = []
    if len(pkg) < HEADER_LEN + SIG_LEN:
        return ["truncated package"]
    h = parse_header(pkg)
    hdr, sig = pkg[:HEADER_LEN], pkg[-SIG_LEN:]
    image = pkg[HEADER_LEN:-SIG_LEN]
    if h["magic"] != MAGIC:
        errs.append("magic")
    if h["format_version"] != FORMAT_VERSION or h["header_len"] != HEADER_LEN or h["sig_alg"] != SIG_ALG_ED25519:
        errs.append("format")
    if h["image_len"] != len(image):
        errs.append("image length")
    if h["flags"] & ~FLAGS_KNOWN or h["reserved0"] or any(h["reserved"]):
        errs.append("flags/reserved")
    if h["flags"] & FLAG_TX_ENABLED:
        errs.append("tx_enabled (never accepted over the air)")
    if hashlib.sha256(image).digest() != h["image_sha256"]:
        errs.append("sha256")
    if not ed25519_verify(pub, hdr, sig):
        errs.append("signature")
    return errs


# ----------------------------------------------------------------------------------------------- commands
def c_initializer(key_id, pub):
    b = ", ".join("0x%02x" % x for x in pub)
    return "{ 0x%02x, { %s } }" % (key_id, b)


def cmd_keygen(a):
    if not 1 <= a.key_id < TEST_KEY_ID_MIN:
        raise SystemExit("key id must be 1..%d (0x%02X..0xFF are reserved for the public test keys)" %
                         (TEST_KEY_ID_MIN - 1, TEST_KEY_ID_MIN))
    seed = os.urandom(32)
    pub = ed25519_public(seed)
    if not pubkey_ok(pub):                     # cannot happen for a derived key; checked anyway (review M1)
        raise SystemExit("refused: the generated public key does not pass the device's key check")
    write_keyfile(a.out, a.key_id, seed)
    print("private key written to %s (keep it offline, back it up, never commit it)" % a.out)
    print("key id     : %d" % a.key_id)
    print("public key : %s" % pub.hex())
    print("C slot     : %s" % c_initializer(a.key_id, pub))


def cmd_pubkey(a):
    key_id, seed = resolve_key(a)
    pub = ed25519_public(seed)
    if not pubkey_ok(pub):
        raise SystemExit("refused: this key does not pass the device's key check")
    print(c_initializer(key_id, pub) if not a.hex else pub.hex())


def cmd_checkpub(a):
    try:
        pub = bytes.fromhex(a.pub)
    except ValueError:
        pub = b""
    if pubkey_ok(pub):
        print("ok: canonical, on the curve, not of small order")
        return 0
    print("REFUSED: not a usable Ed25519 public key (length, encoding, not on the curve, or small order)")
    return 1


# ----------------------------------------------------------------------------------------------- release gate (sign)
APP_DESC_MAGIC = 0xABCD5432
APP_DESC_OFF = 24 + 8                    # esp_image_header_t (24) + first segment header (8)
APP_ELF_SHA_OFF = APP_DESC_OFF + 144     # esp_app_desc_t.app_elf_sha256
TX_SYMBOL = re.compile(r"^twai_(node_)?transmit[A-Za-z0-9_]*$")
NM_DEFAULTS = ("/mnt/c/dev/esp/xtensa-esp-elf/xtensa-esp-elf/bin/xtensa-esp32s3-elf-nm.exe",
               "/c/dev/esp/xtensa-esp-elf/xtensa-esp-elf/bin/xtensa-esp32s3-elf-nm.exe",
               r"C:\dev\esp\xtensa-esp-elf\xtensa-esp-elf\bin\xtensa-esp32s3-elf-nm.exe")
REPO_CHECKS = ("check_hal_tx.sh", "check_tx_callers.sh", "check_tx_tokens.sh", "check_ota.sh", "test_glue.sh")
# round-3 M2: test_glue.sh (the glue and the hardware layer host-compiled against the IDF stand-ins and run) is part of the gate.
# Its report legitimately says "N skipped" per suite (cn_test.c); only a NON-zero skip count or a missing final line refuses.
GLUE_OK_LINE = "glue tests ok"
SKIP_COUNT = re.compile(r"(\d+) skipped")
# esptool elf2image parameters of this project (sdkconfig.defaults + IDF defaults; components/esptool_py/project_include.cmake)
ELF2IMAGE_ARGS = ("--chip", "esp32s3", "elf2image", "--flash_mode", "dio", "--flash_freq", "80m", "--flash_size", "4MB",
                  "--elf-sha256-offset", "0xb0", "--min-rev-full", "0", "--max-rev-full", "99")
ESPTOOL_DEFAULTS = ("/mnt/c/dev/esp/idf-toolchain/idf/penvs/5.5.5/Scripts/python.exe -m esptool",
                    r"C:\dev\esp\idf-toolchain\idf\penvs\5.5.5\Scripts\python.exe -m esptool",
                    "esptool.py", "python3 -m esptool")


def _winpath(cmd0, path):
    """a Windows executable started from WSL needs Windows paths"""
    if cmd0.lower().endswith(".exe") and path.startswith("/"):
        try:
            return subprocess.run(["wslpath", "-w", path], capture_output=True, text=True, check=True).stdout.strip()
        except (OSError, subprocess.CalledProcessError):
            return path
    return path


def find_esptool(arg):
    cands = ([arg] if arg else []) + ([os.environ["ESPTOOL"]] if os.environ.get("ESPTOOL") else []) + list(ESPTOOL_DEFAULTS)
    for c in cands:
        cmd = shlex.split(c, posix=not c.startswith("C:"))
        if not cmd:
            continue
        try:
            r = subprocess.run(cmd + ["version"], capture_output=True, text=True, check=False)
        except OSError:
            continue
        if r.returncode == 0:
            return cmd
    _refuse("no esptool to regenerate the image from the ELF (give --esptool 'CMD' or ESPTOOL=...)")


def regenerate_and_compare(image, elf_path, esptool_arg):
    """second review M3: the .bin must be exactly what elf2image makes of the checked ELF"""
    cmd = find_esptool(esptool_arg)
    d = tempfile.mkdtemp(prefix="cn_regen_", dir=os.path.dirname(os.path.abspath(elf_path)))
    out = os.path.join(d, "regen.bin")
    try:
        r = subprocess.run(cmd + list(ELF2IMAGE_ARGS) + ["-o", _winpath(cmd[0], out), _winpath(cmd[0], os.path.abspath(elf_path))],
                           capture_output=True, text=True, check=False)
        if r.returncode != 0 or not os.path.isfile(out):
            _refuse("esptool elf2image failed: %s" % (r.stdout + r.stderr).strip()[-400:])
        with open(out, "rb") as f:
            regen = f.read()
    finally:
        for fn in os.listdir(d):
            os.remove(os.path.join(d, fn))
        os.rmdir(d)
    if regen != image:
        diff = next((i for i in range(min(len(regen), len(image))) if regen[i] != image[i]), min(len(regen), len(image)))
        _refuse("the image is not what elf2image makes of the ELF (first difference at byte %d, sizes %d / %d)"
                % (diff, len(image), len(regen)))


def _refuse(msg):
    raise SystemExit("refused (release gate): " + msg)


def find_nm(arg):
    for c in ([arg] if arg else []) + ([os.environ["NM"]] if os.environ.get("NM") else []) + list(NM_DEFAULTS):
        if c and (os.path.isfile(c) or "/" not in c and "\\" not in c):
            return c
    _refuse("no nm for the firmware ELF (give --nm or NM=...)")


def find_sdkconfig(arg, elf_path, man):
    """round-3 L7: the sdkconfig the build really used. Explicit --sdkconfig, else <ELF dir>/sdkconfig, else the manifest's
    directory, else <repo>/sdkconfig (the IDF default location)."""
    cands = [arg] if arg else [os.path.join(os.path.dirname(os.path.abspath(elf_path)), "sdkconfig"),
                               os.path.join(os.path.dirname(os.path.abspath(man)), "sdkconfig"),
                               os.path.join(REPO_ROOT, "sdkconfig")]
    for c in cands:
        if c and os.path.isfile(c):
            return os.path.abspath(c)
    return None


def release_gate(image, elf_path, nm_arg, allow_tx, esptool_arg=None, manifest=None, sdkconfig_arg=None, key_id=None):
    """2026-11-19 review M5 + second review M3: the image must be exactly the elf2image output of the checked ELF, the ELF
    must have been built from the working tree as it is now (source manifest), it must not link the TWAI transmit API,
    and the repository checks must pass. Any failure or skip refuses."""
    if len(image) < APP_ELF_SHA_OFF + 32 or image[0] != 0xE9:
        _refuse("not an ESP-IDF app image (magic 0xE9)")
    if struct.unpack_from("<I", image, APP_DESC_OFF)[0] != APP_DESC_MAGIC:
        _refuse("no esp_app_desc_t at offset %d (magic 0x%08X expected)" % (APP_DESC_OFF, APP_DESC_MAGIC))
    with open(elf_path, "rb") as f:
        elf = f.read()
    if elf[:4] != b"\x7fELF":
        _refuse("%s is not an ELF file" % elf_path)
    if b"BENCH-USB-POWER-V12" in elf:
        _refuse("the ELF contains the BENCH-USB-POWER-V12 marker (Kconfig CARNAV_BENCH_USB_POWER): a bench image is never signed")
    want = image[APP_ELF_SHA_OFF:APP_ELF_SHA_OFF + 32]
    if hashlib.sha256(elf).digest() != want:
        _refuse("the ELF does not belong to the image: SHA-256(ELF) = %s, app_elf_sha256 in the image = %s" %
                (hashlib.sha256(elf).hexdigest(), want.hex()))
    regenerate_and_compare(image, elf_path, esptool_arg)
    man = manifest or os.path.join(os.path.dirname(os.path.abspath(elf_path)), "source-manifest.txt")
    if not os.path.isfile(man):
        _refuse("no source manifest %s (written by the IDF build; give --manifest)" % man)
    sdkconfig = find_sdkconfig(sdkconfig_arg, elf_path, man)
    try:
        problems = source_manifest.check(REPO_ROOT, man, elf_path, sdkconfig)
    except (ValueError, OSError) as e:
        _refuse("bad source manifest %s: %s" % (man, e))
    if problems:
        _refuse("the source tree is not the one this ELF was built from:\n  " + "\n  ".join(problems[:20]))
    print("release gate: image == elf2image(ELF), source tree + scripts + sdkconfig == manifest of the build")
    fi = find_fwinfo(image)
    if key_id is not None:
        why = mock_key_refusal(fi["flags"], key_id)
        if why:
            raise SystemExit(why)
    if fi["flags"] & FWINFO_FLAG_TX_BUILT and not allow_tx:
        raise SystemExit("refused: the image is a TX-enabled build (fw-info tx_built=1); such an image is NEVER "
                         "accepted over the air. Flash it by USB cable (README_BUILD.md).")
    nm = find_nm(nm_arg)
    nm_elf = elf_path
    if nm.lower().endswith(".exe") and os.path.isabs(elf_path) and elf_path.startswith("/mnt/"):
        try:                                   # a Windows nm through WSL interop cannot open /mnt/c/... paths
            nm_elf = subprocess.run(["wslpath", "-w", elf_path], capture_output=True, text=True, check=True).stdout.strip()
        except (OSError, subprocess.CalledProcessError):
            nm_elf = elf_path
    try:
        out = subprocess.run([nm, nm_elf], capture_output=True, text=True, check=False)
    except OSError as e:
        _refuse("cannot run %s: %s" % (nm, e))
    if out.returncode != 0 or not out.stdout.strip():
        _refuse("%s failed on the ELF (%s)" % (nm, out.stderr.strip()[:200]))
    hits = [ln for ln in out.stdout.splitlines() if ln.split() and TX_SYMBOL.match(ln.split()[-1])]
    if hits:
        _refuse("the ELF links the TWAI transmit API: " + "; ".join(hits[:5]))
    env = dict(os.environ, NM=nm)
    if sdkconfig:
        env["OTA_SDKCONFIG"] = sdkconfig         # check_ota.sh applies its OTA-5 rules to the effective sdkconfig too
        print("release gate: effective sdkconfig %s" % sdkconfig)
    for script in REPO_CHECKS + ("check_elf_tx.sh",):
        cmd = ["sh", os.path.join("scripts", script)] + (["--strict", os.path.abspath(elf_path)]
                                                         if script == "check_elf_tx.sh" else [])
        try:
            r = subprocess.run(cmd, cwd=REPO_ROOT, env=env, capture_output=True, text=True, check=False)
        except OSError as e:
            _refuse("cannot run %s (needs sh: sign in WSL / Linux): %s" % (script, e))
        text = r.stdout + r.stderr
        if r.returncode != 0:
            _refuse("scripts/%s failed:\n%s" % (script, text[-2000:]))
        if script == "test_glue.sh":
            counts = [int(n) for n in SKIP_COUNT.findall(text)]
            if GLUE_OK_LINE not in text or len(counts) != 6 or any(counts) or re.search(r"SKIP", text):   # round 4: exactly the builds of test_glue.sh (2026-12-09e: mock, real, real_stby, web, web_silent, web_silent_nowake = 6)
                _refuse("scripts/%s did not report a clean run (no '%s' line, a skipped test, or not exactly six suite summaries):\n%s" %
                        (script, GLUE_OK_LINE, text[-2000:]))
        elif re.search(r"skipp|SKIP", text):
            _refuse("scripts/%s skipped a check:\n%s" % (script, text[-2000:]))
        print("release gate: scripts/%s ok" % script)
    print("release gate: image <- ELF %s (SHA-256 bound), no TWAI transmit symbol" % os.path.basename(elf_path))


def cmd_sign(a):
    key_id, seed = resolve_key(a)
    if not pubkey_ok(ed25519_public(seed)):
        raise SystemExit("refused: the signing key's public key does not pass the device's key check")
    with open(a.image, "rb") as f:
        image = f.read()
    try:                                         # round-3 L5: refuse early (before the slow gate steps)
        why = mock_key_refusal(find_fwinfo(image)["flags"], key_id)
    except SystemExit:
        why = None                               # no fw-info: the gate gives the proper reason below
    if why:
        raise SystemExit(why)
    release_gate(image, a.elf, a.nm, a.allow_tx_for_negative_test, a.esptool, a.manifest, a.sdkconfig, key_id)
    pkg = build_package(seed, key_id, image, allow_tx=a.allow_tx_for_negative_test)
    if not ed25519_verify(ed25519_public(seed), pkg[:HEADER_LEN], pkg[-SIG_LEN:]):
        raise SystemExit("refused: the fresh signature does not verify")
    with open(a.out, "wb") as f:
        f.write(pkg)
    h = parse_header(pkg)
    print("package %s: %d bytes, board %d, version %d (%s), key id 0x%02x, flags 0x%x" %
          (a.out, len(pkg), h["board_id"], h["fw_version"], h["version_str"].split(b"\0")[0].decode(),
           key_id, h["flags"]))


def cmd_verify(a):
    if a.pub:
        pub = bytes.fromhex(a.pub)
    else:
        pub = ed25519_public(resolve_key(a)[1])
    with open(a.package, "rb") as f:
        pkg = f.read()
    errs = check_package(pkg, pub)
    if errs:
        print("INVALID: " + ", ".join(errs))
        return 1
    print("ok")
    return 0


def cmd_inspect(a):
    with open(a.package, "rb") as f:
        pkg = f.read()
    h = parse_header(pkg)
    for k, v in h.items():
        print("%-15s %s" % (k, v.hex() if isinstance(v, bytes) and k != "magic" else v))
    try:
        fi = find_fwinfo(pkg[HEADER_LEN:-SIG_LEN])
        print("fw-info         %s" % {k: v for k, v in fi.items()})
    except SystemExit as e:
        print("fw-info         %s" % e)
    return 0


def _hexfile(path, data, comment):
    with open(path, "w", newline="\n") as f:
        f.write("# %s\n" % comment)
        for i in range(0, len(data), 32):
            f.write(data[i:i + 32].hex() + "\n")


def cmd_vector(a):
    """Shared C/Python test vectors, PUBLIC TEST KEYS ONLY."""
    out = a.out
    os.makedirs(out, exist_ok=True)
    s1, s2 = test_key_seed(1), test_key_seed(2)
    p1, p2 = ed25519_public(s1), ed25519_public(s2)
    # tiny package: the image is only the 64-byte fw-info record (the core's minimum image)
    tiny_img = make_fwinfo(1, 2, 0, "0.2.0-test")
    tiny = build_package(s1, test_key_id(1), tiny_img)
    _hexfile(os.path.join(out, "tiny_v1.hex"), tiny, "TEST VECTOR (public test key 1, id 0xF1): tiny package, image = fw-info only")
    # larger package: 5000 bytes of filler around one fw-info record, key 2 (rotation tests)
    filler = bytes((i * 7 + 3) & 0xFF for i in range(5000))
    big_img = filler[:1234] + make_fwinfo(1, 7, FWINFO_FLAG_MOCK, "0.7.0-mock-test") + filler[1234:]
    big = build_package(s2, test_key_id(2), big_img)
    _hexfile(os.path.join(out, "big_k2_v7.hex"), big, "TEST VECTOR (public test key 2, id 0xF2): 5064-byte image, mock flag, version 7")
    # the same image as a REAL (non-mock) build, key 2 (round-3 L5: a mock device refuses it, the glue tests on real builds use it)
    real_img = filler[:1234] + make_fwinfo(1, 7, 0, "0.7.0-real-test") + filler[1234:]
    real = build_package(s2, test_key_id(2), real_img)
    _hexfile(os.path.join(out, "real_k2_v7.hex"), real, "TEST VECTOR (public test key 2, id 0xF2): 5064-byte image, NOT mock, version 7")
    # a TX-enabled image signed anyway (negative test: the device must refuse it)
    tx_img = make_fwinfo(1, 9, FWINFO_FLAG_TX_BUILT, "0.9.0-tx-test")
    tx = build_package(s1, test_key_id(1), tx_img, allow_tx=True)
    _hexfile(os.path.join(out, "tx_v9.hex"), tx, "TEST VECTOR (public test key 1): header flag tx_enabled set, must be REFUSED")
    # fw-info negative vectors: correctly SIGNED headers (sha256 matches) whose image fw-info is wrong; the device must
    # refuse them at FINISH (0x0132). Built by hand (build_package would refuse them).
    def raw_pkg(seed, kid, image, board, ver, flags, vstr):
        hdr = make_header(board, ver, image, flags, kid, vstr)
        return hdr + image + ed25519_sign(seed, hdr)
    neg = {
        "fwi_none_v3": (filler[:200], 3, 0, "0.3.0-nofwi"),
        "fwi_dup_v4": (make_fwinfo(1, 4, 0, "0.4.0-dup") + make_fwinfo(1, 4, 0, "0.4.0-dup"), 4, 0, "0.4.0-dup"),
        "fwi_ver_v5": (make_fwinfo(1, 99, 0, "0.5.0-mism"), 5, 0, "0.5.0-mism"),
        "fwi_txbuilt_v6": (make_fwinfo(1, 6, FWINFO_FLAG_TX_BUILT, "0.6.0-txb"), 6, 0, "0.6.0-txb"),
    }
    for name, (img, ver, flags, vs) in neg.items():
        _hexfile(os.path.join(out, name + ".hex"), raw_pkg(s1, test_key_id(1), img, 1, ver, flags, vs),
                 "TEST VECTOR (public test key 1): fw-info negative case %s, must be REFUSED at FINISH" % name)
    _hexfile(os.path.join(out, "testkeys.hex"), bytes([test_key_id(1)]) + p1 + bytes([test_key_id(2)]) + p2,
             "PUBLIC TEST KEYS: id(1) pub(32) id(1) pub(32). Never in a production key table.")
    # RFC 8032 test 1 for the C verifier
    print("vectors written to %s" % out)
    print("test key 1 pub %s" % p1.hex())
    print("test key 2 pub %s" % p2.hex())
    return 0


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    sub = ap.add_subparsers(dest="cmd", required=True)

    k = sub.add_parser("keygen", help="create a new private signing key (owner's PC only)")
    k.add_argument("--out", required=True, help="private key file, OUTSIDE the repository")
    k.add_argument("--key-id", type=int, required=True, help="1..239, written into every signed header")
    k.set_defaults(fn=cmd_keygen)

    for name, fn, hlp in (("pubkey", cmd_pubkey, "print the public key (C slot initializer)"),
                          ("sign", cmd_sign, "sign an app image into a package"),
                          ("verify", cmd_verify, "verify a package")):
        s = sub.add_parser(name, help=hlp)
        g = s.add_mutually_exclusive_group()
        g.add_argument("--key", help="private key file")
        g.add_argument("--test-key", type=int, choices=(1, 2), help="PUBLIC test key (host tests only)")
        s.set_defaults(fn=fn)
        if name == "pubkey":
            s.add_argument("--hex", action="store_true")
        if name == "sign":
            s.add_argument("--image", required=True, help="ESP-IDF app image (build_idf/carnav_adapter.bin)")
            s.add_argument("--elf", required=True, help="the ELF of that image (build_idf/carnav_adapter.elf)")
            s.add_argument("--nm", help="nm for the ELF (default: $NM, else the Xtensa nm of README_BUILD.md)")
            s.add_argument("--esptool", help="esptool command (default: $ESPTOOL, else the IDF Python env's esptool)")
            s.add_argument("--manifest", help="the build's source-manifest.txt (default: next to the ELF)")
            s.add_argument("--sdkconfig", help="the sdkconfig the build used (default: next to the ELF / the manifest, else <repo>/sdkconfig)")
            s.add_argument("--out", required=True, help="package file (.cnota)")
            s.add_argument("--allow-tx-for-negative-test", action="store_true",
                           help="sign a TX-enabled image anyway (every device refuses it; tests only)")
        if name == "verify":
            s.add_argument("--pub", help="public key hex instead of a key file")
            s.add_argument("package")

    c = sub.add_parser("checkpub", help="check a public key (hex) like the device does")
    c.add_argument("pub")
    c.set_defaults(fn=cmd_checkpub)
    i = sub.add_parser("inspect", help="print header and fw-info")
    i.add_argument("package")
    i.set_defaults(fn=cmd_inspect)
    v = sub.add_parser("vector", help="write the shared test vectors (public test keys)")
    v.add_argument("--out", default=os.path.join(REPO_ROOT, "test", "ota", "vectors"))
    v.set_defaults(fn=cmd_vector)
    st = sub.add_parser("selftest", help="RFC 8032 known-answer test")
    st.set_defaults(fn=lambda a: (print("selftest ok") or 0) if selftest() else (print("SELFTEST FAILED") or 1))

    a = ap.parse_args(argv)
    if a.cmd != "selftest" and not selftest():
        raise SystemExit("Ed25519 self test failed: refusing to run")
    r = a.fn(a)
    return r or 0


if __name__ == "__main__":
    sys.exit(main())
