# Building the CarNav adapter firmware (ESP32-S3, ESP-IDF 5.5.5, macOS)

Status: this guide is a port of `README_BUILD.md` (Windows / WSL). The steps follow the repository's scripts and Makefile.
They have not been run end to end on macOS yet; record any difference you find here.

Toolchain (installed by you, nothing in this repository is downloaded or modified by the steps below):

| What | Where (default) |
|---|---|
| ESP-IDF 5.5.5 | `~/esp/esp-idf` (git clone, tag `v5.5.5`) |
| Python, CMake, Ninja, ccache, Xtensa GCC 14.2.0 | `~/.espressif/` (installed by `install.sh esp32s3`) |
| GNU sed, CMake, Ninja, dfu-util, Python 3.12 | Homebrew (`/opt/homebrew` on Apple Silicon, `/usr/local` on Intel) |
| Xcode command line tools (`clang`, `make`, `git`) | `xcode-select --install` |

## Prerequisites

```sh
xcode-select --install
# Homebrew: https://brew.sh
brew install gnu-sed cmake ninja dfu-util python@3.12
```

The repository scripts call `sed -i` without a backup suffix. That is GNU syntax. macOS ships BSD sed, which fails with
`invalid command code` or `can't read s/...`. Put GNU sed first on the PATH, in every shell that runs the tests:

```sh
echo 'export PATH="$(brew --prefix gnu-sed)/libexec/gnubin:$PATH"' >> ~/.zshrc
exec zsh
sed --version                  # must print "GNU sed"
```

## Get the source

```sh
mkdir -p ~/dev && cd ~/dev
unzip -q ~/Downloads/car_obd2.zip -x "__MACOSX/*"
cd car_obd2
```

Keep the repository path short. ESP-IDF limits object file paths to 250 characters. `~/dev/car_obd2` is fine.

## Host tests (no ESP toolchain needed)

```sh
cd ~/dev/car_obd2
make test              # core, hal_pure, pairing, med, backoff tests + all check scripts
make test-codec        # codec tests only (cn_codec + harness)
make test-glue         # hal_esp32s3.c / ble_gatt.c / main.c against test/fake_idf
make test-poller       # poller tests
make test-ota          # OTA core, glue, invariants and PC signing tool round trip
make sanitize          # ASan / UBSan runs of the test binaries
sh run_tests.sh        # codec tests, checks, then the safety core tests
```

The Makefile defaults to `CC=gcc`, which on macOS is Apple clang. To use clang explicitly:

```sh
make test CC=clang
```

A warning that only Apple clang reports and that `-Werror` turns into an error is a real finding. Report it instead of suppressing it.

## Firmware build

### ESP-IDF 5.5.5

```sh
mkdir -p ~/esp && cd ~/esp
git clone -b v5.5.5 --recursive --shallow-submodules https://github.com/espressif/esp-idf.git
cd esp-idf
./install.sh esp32s3
```

Each new terminal, before building:

```sh
. ~/esp/esp-idf/export.sh
export IDF_COMPONENT_MANAGER=0      # no registry access: the project uses no managed components
```

`scripts/idf_env.ps1` is the Windows equivalent. There is no macOS script in the repository, so `export.sh` does the same job.

### Configure and build

```sh
cd ~/dev/car_obd2
rm -rf build_idf sdkconfig          # fresh sdkconfig: partition table and sdkconfig changed (OTA)
idf.py -B build_idf set-target esp32s3
idf.py -B build_idf build
```

`-B build_idf` keeps the IDF build away from `build/`, which the host tests use.

The first configure takes a few minutes. A cold build takes longer. Both are faster with ccache, which `install.sh` sets up.

### Flash (first time: by cable)

Find the serial port:

```sh
ls /dev/cu.*
```

The S3's native USB usually shows as `/dev/cu.usbmodemXXXX`. A bridge chip usually shows as `/dev/cu.usbserial-XXXX`.

```sh
idf.py -B build_idf -p /dev/cu.usbmodemXXXX flash monitor
```

`flash` writes the bootloader, the partition table, an empty otadata (so the factory app boots) and the app into `factory`.
It does not erase NVS. Bond, passkey, re-pair counter and the OTA anti-rollback floor stay.

Do not run `idf.py erase-flash` unless you want the phone to pair again and all of that state reset.

## Configuration

`idf.py -B build_idf menuconfig` needs a terminal. Alternatively, edit `sdkconfig.defaults` and rebuild from a fresh `sdkconfig`.

* CarNav application: `CARNAV_MOCK_CAN` (default y), `CARNAV_MOCK_SCENARIO` (default 2).
* CarNav hardware layer: board profile (`WICAN_S3_V300` default, `WICAN_C3` legacy, `WICAN_PRO_S3`), `CARNAV_PINS_VERIFIED`
  (default n), wake mechanism, poll period (`CARNAV_WAKE_POLL_PERIOD_S`, default 10 s), thresholds, bit rate. All pins live in
  `components/hal_esp32s3/include/board_config.h`, all marked unverified against the schematic.
* CarNav BLE: pairing mode `JUST_WORKS` (default) or `PASSKEY`, pairing window (default 600 s), accept list on/off.

A real (non-mock) build needs `CONFIG_CARNAV_MOCK_CAN=n`, `CONFIG_CARNAV_PINS_VERIFIED=y` and the verified pin signature in
`board_config.h` (`BOARD_PINS_VERIFIED_SIGNATURE`). Print the signature with:

```sh
sh scripts/check_pins.sh --signature
```

Without the flag the build stops with "pins not verified against the schematic". With the flag but a stale or missing signature it stops with "pin values differ from the verified ones". Do this only after the bench test.

## OTA (2026-11-19): partition table, first image by cable, then over the air

Design: `OTA_DESIGN.md`. Protocol: `OTA_PROTOCOL.md`. The build uses `partitions.csv` (`CONFIG_PARTITION_TABLE_CUSTOM`).
The bootloader is updated only by cable, never over the air. Flash it once by cable as described above.

Signing an OTA image is **not supported on macOS** in this guide. Use Linux or WSL for the release gate, as the Windows guide
describes:

1. Build the image on the Mac, or copy `build_idf/` to a Linux machine. The build must come from the same tree.
2. On Linux or WSL, from the same tree:
   `python3 tools/ota_sign.py sign --key <path outside the repo>/carnav_ota_key1.txt --image build_idf/carnav_adapter.bin --elf build_idf/carnav_adapter.elf --out carnav.cnota`
   (add `--nm <path to xtensa-esp32s3-elf-nm>` if it is not on the PATH).
3. Keep the key outside the repository. `--test-key` is for the bench only.

Why not on macOS: `check_elf_tx.sh --strict` needs the Xtensa `nm`, and the default path in the script is a Windows path.
Also, Mach-O object files prefix every C symbol with an underscore (`_twai_transmit`). The symbol-grep patterns in
`check_tx_callers.sh`, `check_ble_deps.sh`, `check_ota.sh` and `test_ota.sh` expect no prefix, so on macOS they can pass
without matching anything. The host-side symbol checks are therefore not reliable on macOS. Run `make test` on macOS for
development, and run the full release gate on Linux or WSL.

## Known issues on macOS

| Issue | Effect | Status |
|---|---|---|
| Mach-O symbol prefix: `nm` reports `_name` where the scripts search for `name` | `make test` stops in `scripts/selftest_checks.sh` (INV-4), and the symbol-grep checks can pass without matching anything | Open. Run the release checks on Linux or WSL. Host unit tests are unaffected |
| `test/test_inv.c` INV-02: two `rnd()` calls in one argument list. C leaves the evaluation order unspecified, so clang and gcc gave different random sequences and the test failed on clang | Test failure (`polling_steps > 2000u`) on macOS clang | Fixed by `inv02_deterministic_draws.patch`: draws are sequenced explicitly, the coverage floor is 1000 (deterministic count 1635). Apply with `patch -p1 < inv02_deterministic_draws.patch` from the repo root |
| Same two-`rnd()` pattern in `test/codec/test_codec.c` (lines 104-106, 443) and `test/poller/test_poller.c` (lines 780, 819, 850) | Tests pass on gcc and clang, but the random data can differ between compilers | Open, cosmetic. Sequence the draws the same way as the INV-02 fix |
| `-Werror` on newer gcc (checked with gcc 13 on Linux): `test/test_dlog.c` uses `e.arg` that may be uninitialized | Build fails with `-Werror` under gcc only. Apple clang is not affected | Open. Use the default clang on macOS, or initialize `e` in the test |

To rebuild the unit test binary without the `nm` checks, run `make build/cn_tests` and then `./build/cn_tests`.

## Clean up

```sh
rm -rf build_idf sdkconfig          # about 1 GB; keep dist/ (it belongs to the Windows build)
```

## Troubleshooting

| Symptom | Cause | Fix |
|---|---|---|
| `sed: 1: ... invalid command code` or `can't read s/...` | BSD sed in use | `brew install gnu-sed`, put `gnubin` first on PATH (see Prerequisites) |
| `no nm for the ELF found` from `check_elf_tx.sh` | Xtensa `nm` not on the PATH | Expected on a plain Mac. Strict mode (`--strict`) fails. Use Linux or WSL for the release gate |
| `ota_sign.py` refuses to sign | Release gate failed, or the tree changed since the build | Rebuild from the current tree, then sign again |
| `Object file path too long` | Repository path too deep | Move the repository to a shorter path such as `~/dev/car_obd2` |
| `Permission denied` on `/dev/cu.usbmodem…` | Port in use by another program | Close other serial monitors; check `lsof /dev/cu.usbmodem*` |
| Build stops with "pins not verified against the schematic" | Real-mode build without `CARNAV_PINS_VERIFIED` | Expected for an unverified board. Use the mock build, or verify the pins first |
| `-Werror` failure with Apple clang only | Different warning set from GCC | Report it. Do not suppress it |
