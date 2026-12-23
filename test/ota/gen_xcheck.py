#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Writes test/ota/vectors/xcheck_openssl.txt: cross-check vectors for the C crypto in components/cn_ota, produced by
implementations that share no code with it (2026-11-19 review: reviewer's gen.py / crypto.c made permanent).

  H <len> <sha256 hex> <sha512 hex>   SHA-256 / SHA-512 from Python hashlib of the message msg(len) defined below
  E <pub hex> <msg hex> <sig hex>        Ed25519 key, message and signature made by OpenSSL 3 (genpkey / pkeyutl -rawin)

msg(len) is a deterministic byte stream (xorshift32, seed = len * 2654435761 + 1 mod 2^32, low byte of each step) that
test/ota/test_ota.c regenerates, so the file stays small. Run once (needs python3 and openssl); the file is committed and
the C test needs neither:   python3 test/ota/gen_xcheck.py [out]
"""
import hashlib
import os
import subprocess
import sys
import tempfile


def msg(n):
    x = (n * 2654435761 + 1) & 0xFFFFFFFF
    if x == 0:
        x = 1
    out = bytearray()
    for _ in range(n):
        x ^= (x << 13) & 0xFFFFFFFF
        x ^= x >> 17
        x ^= (x << 5) & 0xFFFFFFFF
        out.append(x & 0xFF)
    return bytes(out)


LENS = list(range(0, 141)) + [183, 184, 185, 233, 234, 235, 236, 239, 240, 241, 255, 256, 257, 511, 512, 513, 1000,
                              4095, 4096, 4097, 65537]
ED_LENS = [1, 2, 3, 31, 32, 33, 63, 64, 65, 111, 112, 113, 127, 128, 129, 192, 255]


def main():
    here = os.path.dirname(os.path.abspath(__file__))
    out = sys.argv[1] if len(sys.argv) > 1 else os.path.join(here, "vectors", "xcheck_openssl.txt")
    lines = ["# cross-check vectors (test/ota/gen_xcheck.py): H = Python hashlib, E = OpenSSL 3 Ed25519. Not test keys of"
             " the firmware: throw-away keys made for this file only."]
    for n in LENS:
        m = msg(n)
        lines.append("H %d %s %s" % (n, hashlib.sha256(m).hexdigest(), hashlib.sha512(m).hexdigest()))
    td = tempfile.mkdtemp()
    # + 150 fresh keys with message lengths 1 + (i * 37) % 700 (second review: OpenSSL round trips over long messages)
    for i, n in enumerate(ED_LENS * 2 + [128] * 4 + [1 + (j * 37) % 700 for j in range(150)]):
        k = os.path.join(td, "k%d.pem" % i)
        subprocess.check_call(["openssl", "genpkey", "-algorithm", "ed25519", "-out", k], stderr=subprocess.DEVNULL)
        der = subprocess.check_output(["openssl", "pkey", "-in", k, "-pubout", "-outform", "DER"])
        pub = der[-32:]
        m = os.urandom(n)
        mf = os.path.join(td, "m")
        with open(mf, "wb") as f:
            f.write(m)
        sig = subprocess.check_output(["openssl", "pkeyutl", "-sign", "-inkey", k, "-rawin", "-in", mf])
        assert len(sig) == 64
        lines.append("E %s %s %s" % (pub.hex(), m.hex(), sig.hex()))
    with open(out, "w", newline="\n") as f:
        f.write("\n".join(lines) + "\n")
    print("wrote %s (%d lines)" % (out, len(lines)))


if __name__ == "__main__":
    main()
