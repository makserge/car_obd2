# Building the CarNav adapter firmware (ESP32-S3, ESP-IDF 5.5.5, Windows)

Toolchain (user supplied, treated as read-only, nothing is downloaded or installed):

| What | Where |
|---|---|
| ESP-IDF 5.5.5 | `C:\dev\esp\idf-toolchain\idf\frameworks\5.5.5` |
| cmake 3.30.2, ninja 1.12.1, ccache 4.12.1 | `C:\dev\esp\idf-toolchain\idf\tools\...` |
| Python 3.12 env | `C:\dev\esp\idf-toolchain\idf\penvs\5.5.5` |
| Xtensa GCC 14.2.0 | `C:\dev\esp\xtensa-esp-elf\xtensa-esp-elf\bin` |

## Firmware build (PowerShell)

```powershell
cd C:\dev\my\carnav-adapter-fw
. .\scripts\idf_env.ps1            # sets IDF_PATH, IDF_TOOLS_PATH, IDF_PYTHON_ENV_PATH, PATH, IDF_COMPONENT_MANAGER=0
python "$env:IDF_PATH\tools\idf.py" -B build_idf set-target esp32s3
python "$env:IDF_PATH\tools\idf.py" -B build_idf build
```

`idf.py` is started through the Python of the IDF env (`...\penvs\5.5.5\Scripts\python.exe` is first on PATH).
The first configure takes about 2.5 minutes on this machine, a full build several minutes (cold ccache).
`-B build_idf` keeps the IDF build away from `build/` which the host tests use. Delete `build_idf/` and the
generated `sdkconfig` after use (about 1 GB). The finished images are copied to `dist/`, together with the generated `sdkconfig`
(`dist/sdkconfig`, hashed in `dist/source-manifest.txt` since round 3 L7). To keep the tree clean, build with
`-B <short dir outside the repo> -DSDKCONFIG=<dir>\sdkconfig` and pass that file to `tools/source_manifest.py --sdkconfig` /
`ota_sign.py sign --sdkconfig` (the CMake post-build step passes `${SDKCONFIG}` automatically).

Keep the repo path short: ESP-IDF object file paths are limited to 250 characters.

## Configuration

`idf.py -B build_idf menuconfig` (needs a terminal), or edit `sdkconfig.defaults` and rebuild from a fresh sdkconfig.

* CarNav application: `CARNAV_MOCK_CAN` (default y), `CARNAV_MOCK_SCENARIO` (default 2).
* CarNav hardware layer: board profile (`WICAN_S3_V300` default, `WICAN_C3` legacy, `WICAN_PRO_S3`), `CARNAV_PINS_VERIFIED`
  (default n: a real-mode build with `CARNAV_MOCK_CAN` off is REFUSED until it is set, see `PIN_VERIFICATION.md`), wake mechanism,
  poll period (`CARNAV_WAKE_POLL_PERIOD_S`, default 10 s), thresholds, bit rate. All pins live in
  `components/hal_esp32s3/include/board_config.h`, all marked unverified against the schematic.
* CarNav BLE: pairing mode `JUST_WORKS` (default) or `PASSKEY`, pairing window (default 600 s), accept list on/off.

A real (non-mock) firmware build, after the bench test: `CONFIG_CARNAV_MOCK_CAN=n` and `CONFIG_CARNAV_PINS_VERIFIED=y`
(menuconfig or extra lines in `sdkconfig.defaults` on a fresh sdkconfig), PLUS the value signature of the verified pins recorded in
`board_config.h` (`BOARD_PINS_VERIFIED_SIGNATURE`, print it with `sh scripts/check_pins.sh --signature`; round 3, MED-D; `WICAN_C3` is refused). Without
the flag the build stops with
"pins not verified against the schematic: set CARNAV_PINS_VERIFIED after the bench test"; with the flag but a stale or missing signature it stops with
"pin values differ from the verified ones".

## Host tests (no IDF needed)

```
wsl.exe -e sh -c "cd /mnt/c/dev/my/carnav-adapter-fw && make test"          # core, hal_pure, pairing, med, backoff tests + check scripts (pins, glue invariants and their selftest)
wsl.exe -e sh -c "cd /mnt/c/dev/my/carnav-adapter-fw && make test-codec"    # codec tests only (cn_codec + harness, nothing else)
wsl.exe -e sh -c "cd /mnt/c/dev/my/carnav-adapter-fw && make test-glue"     # hal_esp32s3.c / ble_gatt.c / main.c against test/fake_idf (also part of make test)
wsl.exe -e sh -c "cd /mnt/c/dev/my/carnav-adapter-fw && make test-poller"   # poller tests
wsl.exe -e sh -c "cd /mnt/c/dev/my/carnav-adapter-fw && sh run_tests.sh"    # codec tests, checks, then the safety core tests
```

The glue tests (`test/glue/`, `test/fake_idf/`) compile the three IDF files on the host against recording fakes; the real-mode build
there uses a host-only stand-in `board_config.h` (`test/fake_idf/cfg_real/`), never the real pin gate. `sh scripts/check_elf_tx.sh` checks
the built ELF (default `dist/carnav_adapter.elf`) for the absence of the TWAI transmit API (the real transmit is commented out).

The codec tests live in `test/codec/` (not `test/`): the existing build globs `test/*.c` into the safety core test
binary, and the codec test must be linked without the safety core to prove INV-11.

## OTA (2026-11-19): partition table, first image by cable, then over the air

Design: `OTA_DESIGN.md`; protocol: `OTA_PROTOCOL.md`. The build uses `partitions.csv` (`CONFIG_PARTITION_TABLE_CUSTOM`):

| Name | Type | Offset | Size |
|---|---|---|---|
| nvs | data/nvs | 0x9000 | 0x6000 (unchanged: bonds survive) |
| otadata | data/ota | 0xF000 | 0x2000 |
| phy_init | data/phy | 0x11000 | 0x1000 |
| factory | app | 0x20000 | 1 MB |
| ota_0 | app | 0x120000 | 1 MB |
| ota_1 | app | 0x220000 | 1 MB |

4 MB flash as before. `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`: the bootloader must be flashed once BY CABLE (it is never
updated over the air). Because the partition table and sdkconfig changed, build from a fresh sdkconfig:

```powershell
cd C:\dev\my\carnav-adapter-fw
. .\scripts\idf_env.ps1
Remove-Item -Recurse -Force build_idf, sdkconfig -ErrorAction SilentlyContinue
python "$env:IDF_PATH\tools\idf.py" -B build_idf set-target esp32s3
python "$env:IDF_PATH\tools\idf.py" -B build_idf build
python "$env:IDF_PATH\tools\idf.py" -B build_idf -p COMx flash monitor     # bootloader + partition table + factory app
```

`idf.py flash` writes the bootloader, the partition table, an empty otadata (so the factory app boots) and the app into
`factory`. It does not erase NVS (bond, passkey, re-pair counter and the OTA anti-rollback floor stay). `idf.py erase-flash`
would delete all of them (the phone must pair again).

After that, updates go over the air:
1. Once: the key ceremony (`OTA_DESIGN.md` section 3) puts the owner's PUBLIC key into `components/cn_ota/src/cn_ota_keys.c`;
   flash that build by cable (until then every OTA BEGIN is refused with 0x0107).
2. Raise `CN_FW_VERSION_NUM` (and `CN_FW_VERSION_STR`) in `components/hal_esp32s3/include/cn_fw_version.h`, build.
3. In WSL / Linux (the release gate runs the repository's `sh` checks and `gcc`), right after the build, from the same tree:
   `python3 tools/ota_sign.py sign --key <path outside the repo>/carnav_ota_key1.txt --image build_idf/carnav_adapter.bin --elf build_idf/carnav_adapter.elf --out carnav.cnota`
   (`--nm /mnt/c/dev/esp/xtensa-esp-elf/xtensa-esp-elf/bin/xtensa-esp32s3-elf-nm.exe` if it is elsewhere). The gate refuses
   unless the ELF belongs to the image (`app_elf_sha256`), the image is byte-identical to `esptool elf2image` of the ELF
   (the IDF env's `python.exe -m esptool` is found automatically; `--esptool 'CMD'` otherwise), the build's
   `build_idf/source-manifest.txt` (written after linking by `tools/source_manifest.py`) belongs to the ELF and the tree has
   not changed since the build (since round 3 the manifest also covers the generated `sdkconfig`, `scripts/`, `tools/` and `test/`),
   `nm` shows no TWAI transmit symbol (CR LF output of a Windows nm is handled), and `check_hal_tx.sh`, `check_tx_callers.sh`,
   `check_tx_tokens.sh`, `check_ota.sh` (also applied to the effective sdkconfig), `test_glue.sh` and `check_elf_tx.sh --strict`
   pass without a skip. A MOCK image is refused for a production key (use `--test-key` only on the bench). `dist/` carries the
   manifest and the sdkconfig of its image next to the ELF.
4. Open the OTA window on the adapter (unplug/replug twice; the first plug-in shorter than 60 s of uptime, the unpowered gap is not
   measured), send the package with the phone app, which
   reboots the adapter (REBOOT is refused while the bus is active, V12 says running, or the window has closed: then the image
   starts at the next power cycle or sleep entry); the new image confirms itself after 60 s or a little more (BLE up, healthy),
   or the bootloader rolls back (no confirmation by 180 s).

A build with the CAN transmit re-enabled (`HAL_REAL_TX_BUILT 1`) marks its fw-info record `TX_BUILT`: the tool refuses to sign
it and the adapter refuses it. Such a build is flashed by cable only.

Host tests of the OTA part: `make test-ota` (also inside `make test`; `make sanitize` runs the binaries under ASan / UBSan):
the OTA core tests, the glue tests of `main/ota_glue.c`, the OTA invariants (`scripts/check_ota.sh`, `scripts/check_tx_tokens.sh`
and their mutation self test `scripts/selftest_ota_checks.sh`, run in parallel, `OTA_SELFTEST_JOBS`, default 4) and the PC tool
round trip incl. the release gate (Python 3 standard library and the host `gcc` / `nm`; OpenSSL is used for an extra
independent signature check when present). `sh scripts/check_elf_tx.sh --strict` fails (instead of skipping) without an ELF or
an nm. `test_ota.sh` also FAILS (non-zero, "OTA FAIL: no nm / no python3 found") when `nm` or `python3` is missing instead of skipping
the symbol check or the tool round trip silently; only the environment variable `CN_ALLOW_SKIP=1` accepts such a skip (it is printed
as SKIPPED). Do not set it in a release check.

## Car image (2026-12-03): permanent web UI, real polling, silent bus
```powershell
cd C:\dev\my\car_obd2-fw-2026-12-03
. .\scripts\idf_env.ps1
python "$env:IDF_PATH\tools\idf.py" -B build_car "-DSDKCONFIG=build_car/sdkconfig" "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.web;car.defaults" set-target esp32s3
python "$env:IDF_PATH\tools\idf.py" -B build_car "-DSDKCONFIG=build_car/sdkconfig" "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.web;car.defaults" reconfigure
python "$env:IDF_PATH\tools\idf.py" -B build_car "-DSDKCONFIG=build_car/sdkconfig" "-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.web;car.defaults" build
```
`car.defaults` = `CARNAV_WEB_UI`, `CARNAV_WEB_PERMANENT` (park hold 300 min), `CARNAV_REAL_POLLING`, `CARNAV_SILENT_BUS_V12` plus the shipped board / BLE
settings (GATE_22_ONLY, JUST_WORKS, ACCEPT_LIST, pairing window 600 s, WICAN_S3_V300, PINS_VERIFIED, WAKE_TIMER_VOLTAGE_POLL). **The `reconfigure` once
after `set-target` is required** for a fresh build directory: `main/CMakeLists.txt` reads `CARNAV_WEB_UI` / `CARNAV_REAL_POLLING` from the sdkconfig file,
which the first configure writes only at its end. Image: `build_car/carnav_adapter.bin` (size against the 1 048 576 byte OTA slot: OTA_WEB_DESIGN.md section 8).
Behaviour: OTA_WEB_DESIGN.md section 8 (open SoftAP `CarNav-XXXX` while the car is awake and 300 min after, http://192.168.4.1/, raw `.bin` upload
refused unless the car is parked).

## Web UI build (CARNAV_WEB_UI, default y since 2026-12-03; CARNAV_WEB_PERMANENT, default y)
`CONFIG_CARNAV_WEB_UI` adds WiFi, lwIP and esp_http_server and `main/ota_web.c`; `CONFIG_CARNAV_WEB_PERMANENT` selects the permanent AP (section 8 of
OTA_WEB_DESIGN.md), `=n` the windowed BLE `WIFI_ON` mode. Always add `sdkconfig.defaults.web` (WiFi / lwIP trims + silent assertions): without it the web image
nearly fills the slot. main/CMakeLists.txt reads the option from the sdkconfig of the build (component requirements are resolved before the configuration
exists), so after changing it configure again (`idf.py reconfigure`, and once after `set-target` on a fresh build directory). Default build:
`"-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.web"`. A build without the web UI: add a defaults file with `CONFIG_CARNAV_WEB_UI=n`.
With the option on, `hal_init` is renamed `cn_hal_init` at compile time (the WiFi PHY library has its own `hal_init`).
The pin test build (`CARNAV_PIN_TEST`, `pin.defaults`) was removed on 2026-12-03. Host checks: `sh scripts/test_web.sh` (runs `check_web.sh` and its self test).
