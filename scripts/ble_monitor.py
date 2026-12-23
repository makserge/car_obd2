#!/usr/bin/env python3
"""Read-only BLE monitor for the CarNav adapter (run on the Mac: pip install bleak).

Connects to the adapter, reads Devinfo, subscribes to Status (and Vehicle data) notifications and logs everything
to the screen and to a CSV file. It NEVER writes to the adapter (no control characteristic, no OTA), so it cannot
change anything on the car or in the firmware.

Usage:
    python3 ble_monitor.py                 # scan for the service, connect to the first adapter found
    python3 ble_monitor.py --address XX    # a given address (on macOS the CoreBluetooth UUID of the device)
    python3 ble_monitor.py --csv log.csv --poll 2

Status record (16 bytes, little endian, cn_codec.h): adapter_state, can_link, car_state, flags, v12_mv u16,
uptime_s u32, last_error u16, poll_profile, qualify_s, 2 bytes reserved.
An uptime that goes DOWN means the adapter restarted: it is flagged with RESTART and the previous record is kept
in the log. The cause of a restart is only in the serial log (USB cable, idf.py monitor), not over BLE.

The characteristics need an encrypted link: pair/bond the adapter once first (macOS asks for pairing when the
first protected read happens; confirm it).
"""
import argparse
import asyncio
import csv
import struct
import sys
import time

from bleak import BleakClient, BleakScanner


def cn_uuid(n: int) -> str:
    # e3b7c019-8d2e-f4a6-914b-2e5c nn 00 3a 7d, bytes as in ble_gatt.c CN_UUID (little endian 128 bit)
    b = bytes([0xE3, 0xB7, 0xC0, 0x19, 0x8D, 0x2E, 0xF4, 0xA6, 0x91, 0x4B, 0x2E, 0x5C, n, 0x00, 0x3A, 0x7D])
    h = b[::-1].hex()
    return f"{h[0:8]}-{h[8:12]}-{h[12:16]}-{h[16:20]}-{h[20:32]}"


SVC = cn_uuid(0x01)
DEVINFO = cn_uuid(0x02)
STATUS = cn_uuid(0x03)
VDATA = cn_uuid(0x04)

ADAPTER = {0: "?", 1: "LISTEN_ONLY_ASLEEP", 2: "?", 3: "?", 4: "?", 5: "?", 6: "FAULT"}
CAN_LINK = {0: "off", 1: "?", 2: "?", 3: "?", 4: "error passive", 5: "?", 6: "?"}
CAR = {0: "unknown", 1: "asleep"}


def decode_status(b: bytes) -> dict:
    if len(b) < 14:
        return {"error": f"short record ({len(b)} bytes)", "raw": b.hex()}
    ast, link, car, flags = b[0], b[1], b[2], b[3]
    v12, up, err = struct.unpack_from("<HIH", b, 4)
    return {
        "adapter_state": ast, "adapter": ADAPTER.get(ast, str(ast)),
        "can_link": link, "can": CAN_LINK.get(link, str(link)),
        "car_state": car, "car": CAR.get(car, str(car)),
        "flags": flags,
        "v12_v": None if v12 == 0xFFFF else v12 / 1000.0,
        "uptime_s": up, "last_error": err,
        "profile": b[12], "qualify_s": b[13], "raw": b.hex(),
    }


def decode_devinfo(b: bytes) -> dict:
    if len(b) < 20:
        return {"error": f"short record ({len(b)} bytes)", "raw": b.hex()}
    return {"proto": f"{b[0]}.{b[1]}", "fw": f"{b[2]}.{b[3]}.{b[4]}", "fw_build": struct.unpack_from("<H", b, 6)[0],
            "mac": ":".join(f"{x:02X}" for x in b[8:14]), "hw_rev": b[14], "mock": b[15],
            "capabilities": hex(struct.unpack_from("<I", b, 16)[0]), "raw": b.hex()}


class Monitor:
    def __init__(self, csv_path: str):
        self.last = None
        self.f = open(csv_path, "a", newline="")
        self.w = csv.writer(self.f)
        if self.f.tell() == 0:
            self.w.writerow(["time", "event", "adapter", "can", "car", "flags", "v12_v", "uptime_s", "last_error", "raw"])

    def on_status(self, data: bytes, event: str = "status"):
        s = decode_status(bytes(data))
        if "error" in s:
            print(time.strftime("%H:%M:%S"), s)
            return
        if self.last and s["uptime_s"] < self.last["uptime_s"]:
            event = "RESTART"
            print(f"*** adapter restarted: uptime {self.last['uptime_s']} s -> {s['uptime_s']} s "
                  f"(previous: {self.last['adapter']}, {self.last['can']}, {self.last['car']}, v12 {self.last['v12_v']})")
        changed = self.last is None or any(s[k] != self.last[k] for k in ("adapter_state", "can_link", "car_state", "flags", "last_error"))
        if changed or event == "RESTART":
            print(time.strftime("%H:%M:%S"), f"{event}: adapter={s['adapter']} can={s['can']} car={s['car']} "
                  f"flags={s['flags']:#04x} v12={s['v12_v']} V uptime={s['uptime_s']}s last_error={s['last_error']:#06x}")
        self.w.writerow([time.strftime("%Y-%m-%d %H:%M:%S"), event, s["adapter"], s["can"], s["car"], s["flags"],
                         s["v12_v"], s["uptime_s"], s["last_error"], s["raw"]])
        self.f.flush()
        self.last = s

    def on_vdata(self, data: bytes):
        print(time.strftime("%H:%M:%S"), "vehicle data:", bytes(data).hex())
        self.w.writerow([time.strftime("%Y-%m-%d %H:%M:%S"), "vdata", "", "", "", "", "", "", "", bytes(data).hex()])
        self.f.flush()


async def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--address")
    ap.add_argument("--csv", default="adapter_log.csv")
    ap.add_argument("--poll", type=float, default=2.0, help="seconds between status reads (in addition to notifications)")
    a = ap.parse_args()

    address = a.address
    if not address:
        print("scanning for the adapter service ...")
        dev = await BleakScanner.find_device_by_filter(lambda d, ad: SVC in [u.lower() for u in (ad.service_uuids or [])], timeout=20)
        if not dev:
            sys.exit("adapter not found: powered? advertising? already connected to a phone (only one client at a time)?")
        address = dev.address
        print("found", dev.name, address)

    mon = Monitor(a.csv)
    while True:
        try:
            async with BleakClient(address) as c:
                print("connected; reading devinfo")
                print("devinfo:", decode_devinfo(await c.read_gatt_char(DEVINFO)))
                await c.start_notify(STATUS, lambda _, d: mon.on_status(d, "notify"))
                try:
                    await c.start_notify(VDATA, lambda _, d: mon.on_vdata(d))
                except Exception as e:  # vehicle data may not be subscribable before the bus is read
                    print("vehicle data notify not available:", e)
                while c.is_connected:
                    mon.on_status(await c.read_gatt_char(STATUS), "poll")
                    await asyncio.sleep(a.poll)
        except Exception as e:
            print(time.strftime("%H:%M:%S"), "disconnected/error:", e, "- retrying in 3 s")
            await asyncio.sleep(3)


if __name__ == "__main__":
    try:
        asyncio.run(main())
    except KeyboardInterrupt:
        pass
