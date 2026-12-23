#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Deterministic SHA-256 manifest of the firmware source tree (second OTA review M3; Python 3.8+, standard library only).

The repository is not a git repository, so "the source the ELF was built from" is recorded explicitly: the ESP-IDF build runs
this script after linking (CMakeLists.txt, POST_BUILD of the ELF) and writes <build dir>/source-manifest.txt with
  elf_sha256=<SHA-256 of the linked ELF>
  sdkconfig_sha256=<SHA-256 of the generated sdkconfig the build used, or "none">   (round-3 L7)
  sdkconfig_note=<text>       what the line above covers
  tree_sha256=<SHA-256 over the sorted "sha256  path" lines below>
  <sha256>  <path>      one line per file of the firmware sources AND of the release gate's own checks (FILES / DIRS below:
                        components, main, idf_wrap, protocol, scripts, tools, test; sorted, '/' separators)
`tools/ota_sign.py sign` refuses unless the manifest belongs to the ELF it is given and the working tree still has exactly
the recorded files and contents, so the repository checks it runs look at the source that was built.
Limits (stated in OTA_DESIGN.md section 7): the manifest is not signed by anything; it detects accidents (a tree edited after
the build, the wrong build directory), not a deliberate forgery by someone who controls the build machine.
Round-3 L7: the generated sdkconfig that really configured the build (--sdkconfig, IDF default <repo>/sdkconfig or the file named
by -DSDKCONFIG) is hashed too, so a stale sdkconfig (no rollback, no watchdog panic, other CONFIG_CARNAV_* choices) is noticed;
sdkconfig.defaults alone is only the input of a FRESH configuration. Without a generated file the manifest says so
(sdkconfig_sha256=none: only sdkconfig.defaults, which is always hashed, covers the configuration). scripts/ and tools/ and
test/ (the release gate's checks, their stand-ins and tests) are part of the tree, so a check edited after the build is noticed.

  python3 tools/source_manifest.py --root <repo> --elf <elf> --out <manifest> [--sdkconfig <sdkconfig>]   write
  python3 tools/source_manifest.py --root <repo> --check <manifest> [--elf <elf>] [--sdkconfig <sdkconfig>]  verify (0 = matches)
"""
import argparse
import hashlib
import os
import sys

FILES = ("CMakeLists.txt", "partitions.csv", "sdkconfig.defaults")
DIRS = ("components", "main", "idf_wrap", "protocol", "scripts", "tools", "test")
SKIP_DIRS = {"__pycache__", ".git"}
SKIP_SUFFIX = (".pyc", ".swp", "~")
TAG = "# carnav source manifest v1"


def sha256_file(path):
    h = hashlib.sha256()
    with open(path, "rb") as f:
        for blk in iter(lambda: f.read(65536), b""):
            h.update(blk)
    return h.hexdigest()


def tree_entries(root):
    out = []
    for name in FILES:
        p = os.path.join(root, name)
        if os.path.isfile(p):
            out.append((name, sha256_file(p)))
    for d in DIRS:
        base = os.path.join(root, d)
        for dirpath, dirnames, filenames in os.walk(base):
            dirnames[:] = sorted(x for x in dirnames if x not in SKIP_DIRS)
            for fn in filenames:
                if fn.endswith(SKIP_SUFFIX):
                    continue
                full = os.path.join(dirpath, fn)
                rel = os.path.relpath(full, root).replace(os.sep, "/")
                out.append((rel, sha256_file(full)))
    out.sort()
    return out


def tree_hash(entries):
    h = hashlib.sha256()
    for rel, sha in entries:
        h.update(("%s  %s\n" % (sha, rel)).encode("utf-8"))
    return h.hexdigest()


def sdkconfig_lines(sdkconfig):
    if sdkconfig and os.path.isfile(sdkconfig):
        return ["sdkconfig_sha256=%s" % sha256_file(sdkconfig),
                "sdkconfig_note=generated sdkconfig used by this build (%s)" % os.path.basename(sdkconfig)]
    return ["sdkconfig_sha256=none",
            "sdkconfig_note=no generated sdkconfig was available: only sdkconfig.defaults (hashed in the tree list) covers the configuration"]


def render(root, elf, sdkconfig=None):
    ent = tree_entries(root)
    lines = [TAG, "elf_sha256=%s" % sha256_file(elf)] + sdkconfig_lines(sdkconfig) + ["tree_sha256=%s" % tree_hash(ent)]
    lines += ["%s  %s" % (sha, rel) for rel, sha in ent]
    return "\n".join(lines) + "\n"


def parse(path):
    with open(path, "r", encoding="utf-8") as f:
        lines = f.read().splitlines()
    if not lines or lines[0] != TAG:
        raise ValueError("not a source manifest: %s" % path)
    kv, ent = {}, []
    for ln in lines[1:]:
        if "=" in ln and "  " not in ln:
            k, v = ln.split("=", 1)
            kv[k] = v
        elif ln.strip():
            sha, rel = ln.split("  ", 1)
            ent.append((rel, sha))
    return kv, ent


def check(root, manifest, elf=None, sdkconfig=None):
    """[] if the tree (and the ELF and the sdkconfig, if given) match the manifest, else a list of problems"""
    kv, rec = parse(manifest)
    problems = []
    given = sdkconfig is not None
    if not given:                                 # default places: next to the manifest (dist/), then the IDF default <repo>/sdkconfig
        for c in (os.path.join(os.path.dirname(os.path.abspath(manifest)), "sdkconfig"), os.path.join(root, "sdkconfig")):
            if os.path.isfile(c):
                sdkconfig = c
                break
    if elf is not None and kv.get("elf_sha256") != sha256_file(elf):
        problems.append("the manifest was written for another ELF (elf_sha256 differs)")
    want = kv.get("sdkconfig_sha256")
    if want is None:
        problems.append("the manifest has no sdkconfig_sha256 line (written by an older tool: rebuild)")
    elif want != "none":
        if not sdkconfig or not os.path.isfile(sdkconfig):
            problems.append("the manifest covers a generated sdkconfig but none was found (give --sdkconfig / put it next to the ELF)")
        elif sha256_file(sdkconfig) != want:
            problems.append("sdkconfig: differs from the one the build used (sdkconfig_sha256)")
    elif given and os.path.isfile(sdkconfig):
        problems.append("a sdkconfig was given but the manifest records none")
    if tree_hash(rec) != kv.get("tree_sha256"):
        problems.append("the manifest is inconsistent (tree_sha256 does not match its own file list)")
    cur = dict(tree_entries(root))
    old = dict(rec)
    for rel in sorted(set(cur) | set(old)):
        if cur.get(rel) != old.get(rel):
            problems.append("%s: %s" % (rel, "added since the build" if rel not in old else
                                        "removed since the build" if rel not in cur else "changed since the build"))
    return problems


def main(argv=None):
    ap = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    ap.add_argument("--root", required=True)
    ap.add_argument("--elf")
    ap.add_argument("--out")
    ap.add_argument("--sdkconfig", help="the generated sdkconfig the build used")
    ap.add_argument("--check")
    a = ap.parse_args(argv)
    if a.check:
        p = check(a.root, a.check, a.elf, a.sdkconfig)
        for x in p:
            print("MISMATCH: " + x)
        print("source manifest %s" % ("matches" if not p else "does NOT match"))
        return 0 if not p else 1
    if not a.elf or not a.out:
        ap.error("--elf and --out are needed to write a manifest")
    text = render(a.root, a.elf, a.sdkconfig)
    with open(a.out, "w", encoding="utf-8", newline="\n") as f:
        f.write(text)
    print("source manifest written: %s" % a.out)
    return 0


if __name__ == "__main__":
    sys.exit(main())
