# CarNav OBD2 adapter firmware

Firmware for a WiCAN S3 v300 board (ESP32-S3, 4 MB flash) plugged into the OBD socket of a VW ID.3. It reads vehicle
values and fault codes and hands them to the CarNavigationHelper Android app over BLE, or shows them on its own web page.

Current version: `0.3.0-10w` (`components/hal_esp32s3/include/cn_fw_version.h`).

## What it does

- Reads UDS data with service `0x22` only, through a single transmit gate (read-only). It does not poll on its own:
  the app or the web page asks for a batch.
- Stops polling when the 12 V supply is low, falls fast or cannot be read.
- BLE GATT with one bonded phone (Just Works pairing by default, accept list).
- Web page on its own access point `CarNav-XXXX`, `http://192.168.4.1/`: status, car values, fault codes, log, update.
- Deep sleep with a timer wake on the 12 V level.
- Over-the-air update with rollback.

The frequently changing details of the BLE and web layouts are in [WIRE.md](WIRE.md).

## Repository layout

| Path | Contents |
|---|---|
| `components/safety_core` | ISO-TP, the single TX gate, car-awake detection, adapter state machine (portable C11) |
| `components/cn_poller` | UDS poller and client |
| `components/cn_codec` | BLE wire format, signal store |
| `components/ble_gatt` | BLE service and pairing |
| `components/cn_web` | Web page, access rules and JSON (portable) |
| `components/cn_ota` | Update verification and state machine |
| `components/hal_esp32s3` | Board pins and ESP-IDF hardware layer |
| `components/mock_can` | Mock ECU for tests and bench builds |
| `main` | ESP-IDF application glue |
| `test`, `scripts` | Host tests, source checks, mutation tests |
| `tools` | Package signing and source manifest |

## Build

ESP-IDF **5.5.5**, target `esp32s3`. The component manager must be off.

```sh
. ~/esp/esp-idf/export.sh
export IDF_COMPONENT_MANAGER=0
D="sdkconfig.defaults;sdkconfig.defaults.web;car.defaults"
idf.py -B build_car -DSDKCONFIG=build_car/sdkconfig "-DSDKCONFIG_DEFAULTS=$D" set-target esp32s3
idf.py -B build_car -DSDKCONFIG=build_car/sdkconfig "-DSDKCONFIG_DEFAULTS=$D" reconfigure
idf.py -B build_car -DSDKCONFIG=build_car/sdkconfig "-DSDKCONFIG_DEFAULTS=$D" build
```

The `reconfigure` step is required for a new build directory.

| Defaults file | Purpose |
|---|---|
| `sdkconfig.defaults` | Base settings. On its own it builds a **mock CAN** image |
| `sdkconfig.defaults.web` | Trims needed by the web build |
| `car.defaults` | Car image: real polling, permanent web page, verified pins |
| `bench.defaults` | Added after `car.defaults` for a USB-powered bench. **Never use it in a car** |

The app slot is 1 MB ([partitions.csv](partitions.csv)). Check the image size before flashing.

The pins in `board_config.h` were verified for one board. For any other board follow
[PIN_VERIFICATION.md](PIN_VERIFICATION.md) first.

Platform notes: [README_BUILD.md](README_BUILD.md) (Windows), [README_BUILD_MACOS.md](README_BUILD_MACOS.md) (macOS).

## Flash

The first flash is by USB cable (`idf.py -B build_car -p /dev/cu.usbmodemXXXX flash`). After that the web page can take
`build_car/carnav_adapter.bin`. Do not run `erase_flash`: it removes the bond, the settings and the anti-rollback floor.

## Tests

```sh
make test          # core tests and source checks
make sanitize      # the same with ASan and UBSan
make test-poller
make test-codec
```

The checks were developed on Linux (WSL, gcc 14). On macOS some of them need GNU `sed` and some do not work, see
[README_BUILD_MACOS.md](README_BUILD_MACOS.md).

## Documents

| Document | Contents |
|---|---|
| [WIRE.md](WIRE.md) | Current wire layouts and behaviour, newest release first |
| [OTA_DESIGN.md](OTA_DESIGN.md), [OTA_PROTOCOL.md](OTA_PROTOCOL.md) | Update design, threat model and protocol |
| [OTA_WEB_DESIGN.md](OTA_WEB_DESIGN.md) | Web page and access point |
| [PIN_VERIFICATION.md](PIN_VERIFICATION.md) | How to verify the pins of a board |
| [BENCH_CHECKLIST.md](BENCH_CHECKLIST.md) | Bench tests before the car |

Some older documents refer to reviews and plans that are not part of this repository.

## License

Source files are marked `SPDX-License-Identifier: Apache-2.0`.
