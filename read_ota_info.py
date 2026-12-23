#!/usr/bin/env python3
"""Read and decode the CarNav OTA Info characteristic (OTA_PROTOCOL.md section 4.1, 28 bytes). READ ONLY.

Works on macOS: CoreBluetooth hides MAC addresses, so the adapter is found by its advertised name (CarNav-XXXX).

Setup (once):   pip3 install bleak --break-system-packages
Run:            python3 read_ota_info.py
                python3 read_ota_info.py --name CarNav-9E40     (if several adapters are nearby)
"""
import argparse
import asyncio
import struct
import sys

from bleak import BleakClient, BleakScanner

INFO_UUID = "7d3a0013-5c2e-4b91-a6f4-2e8d19c0b7e3"
INFO_LEN = 28
FLAG_NAMES = ["WINDOW_OPEN", "SESSION", "PENDING_VERIFY", "KEYS", "INTERLOCK_OK", "MOCK"]


def decode(b):
    if len(b) != INFO_LEN:
        raise SystemExit("Info value is %d bytes, expected %d. Raw: %s" % (len(b), INFO_LEN, b.hex(" ")))
    (info_version, flags, state, reserved, last_err, window_left, board_id, running,
     min_version, next_offset, key0, key1, next_seq) = struct.unpack("<BBBBHHIIIIBBH", b)
    print("raw           : %s" % b.hex(" "))
    print("info_version  : %d (expected 1)" % info_version)
    print("flags         : 0x%02x" % flags)
    for bit, name in enumerate(FLAG_NAMES):
        print("   bit%d %-15s %s" % (bit, name, "SET" if flags & (1 << bit) else "clear"))
    print("state         : %d" % state)
    print("reserved      : %d (expected 0)" % reserved)
    print("last_err      : 0x%04x" % last_err)
    print("window_left_s : %d" % window_left)
    print("board_id      : 0x%08x" % board_id)
    print("running_version: %d" % running)
    print("min_version   : %d" % min_version)
    print("next_offset   : %d" % next_offset)
    print("key slot 0/1 : %d / %d" % (key0, key1))
    print("next_seq      : %d" % next_seq)


async def find(name_prefix):
    print("Scanning for %s* ..." % name_prefix)
    devices = await BleakScanner.discover(timeout=8.0)
    hits = []
    for d in devices:
        n = d.name or ""
        if n.startswith(name_prefix):
            hits.append(d)
    if not hits:
        print("No device named %s* found. Nearby devices:" % name_prefix)
        for d in devices:
            print("   %s  %s" % (d.name or "(no name)", d.address))
    return hits


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--name", default="CarNav", help="advertised name prefix (default CarNav)")
    args = ap.parse_args()

    hits = await find(args.name)
    if not hits:
        sys.exit(1)
    if len(hits) > 1:
        print("Several adapters found:")
        for d in hits:
            print("   %s  %s" % (d.name, d.address))
        print("Re-run with --name <exact name>.")
        sys.exit(1)

    dev = hits[0]
    print("Connecting to %s (%s) ..." % (dev.name, dev.address))
    async with BleakClient(dev, timeout=30.0) as client:
        value = await client.read_gatt_char(INFO_UUID)
        decode(bytes(value))


if __name__ == "__main__":
    asyncio.run(main())
