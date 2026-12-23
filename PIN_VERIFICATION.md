# Pin verification: the weekend procedure

## TX is commented out (2026-11-18, owner decision)

The real CAN transmit is **commented out** in this firmware, in addition to every other gate. Even a real-mode build with
verified pins cannot put a frame on the bus:

- `components/hal_esp32s3/src/hal_esp32s3.c`, function `hal_can_tx`: the only call of the TWAI transmit API sits inside a
  comment block that starts with the marker `REAL-TX-DISABLED`. The function still does all its checks (single shot, mode,
  node, length) and the TX-slot handling, then releases the slot and refuses the frame (returns -1). The owner task logs
  `real CAN transmit is disabled in this build (commented out until the bench tests passed)` (at most once per minute) and
  writes a `tx_disabled` entry to the debug log.
- `HAL_REAL_TX_BUILT 0` in the same file: NORMAL controller mode is refused as well (a node in normal mode would ACK every
  frame and could send error frames), and the HAL tells the core through `cn_hal_t.tx_disabled`. The core then never asks for
  NORMAL mode: with the car awake, a bonded phone and a profile it stays in CAR_AWAKE_PASSIVE (listen-only) and reports
  error code `0x0005` (TX disabled) ONCE per boot in Status `last_error`. That is not a bus fault: no FAULT state, no
  error-passive / bus-off code, no retries.
- Checks: `scripts/check_hal_tx.sh` (INV-4: ZERO live calls of `twai_node_transmit` / `twai_transmit` in `components/` and
  `main/`, exactly ONE `REAL-TX-DISABLED` marker in `hal_esp32s3.c`, inside a comment, `HAL_REAL_TX_BUILT 0`),
  `scripts/check_glue_invariants.sh` (the same plus the static-frame rule), `scripts/selftest_glue_invariants.sh` (mutations that
  re-enable the call, drop or duplicate the marker, accept NORMAL mode: all must fail), the host glue tests
  (`scripts/test_glue.sh`: the recorded TWAI transmit count stays 0 in every scenario, no node is ever created with TX routed),
  and `scripts/check_elf_tx.sh` (the built ELF contains no `twai_node_transmit`).

The listen-only bench tests of sections 1 to 5 below (pins, divider, pull-ups, logic analyser, USB-CAN receive) do NOT need
the transmit and must be done with it commented out.

**Re-enable steps** (only after sections 1 to 5 passed, the signature is recorded (section 6) and the owner decided that the
adapter may transmit, i.e. stage C of the field test plan):

1. In `hal_can_tx` (`hal_esp32s3.c`): delete the comment opener line(s) starting with `/* REAL-TX-DISABLED:` and the closing
   `*/` so that the five lines `if (twai_node_transmit(s_node, &s_txf, 0) != ESP_OK) { ... } return 0;` become code again, and
   delete the three refusal lines after the block (`cn_txslot_release(&s_txslot);`, `s_tx_refused++;`, `return -1;`).
2. In the same file set `#define HAL_REAL_TX_BUILT 1` (NORMAL mode allowed, `tx_disabled` false; the fw-info TX_BUILT bit follows it
   automatically) and change the final line of the file, `_Static_assert(HAL_REAL_TX_BUILT == 0, ...)`, to the new value ON PURPOSE
   (since round 3 it is the last code of `hal_esp32s3.c`, `check_hal_tx.sh` requires it, and no other directive may name the macro).
3. Change the INV-4 rules back to "exactly ONE live call, inside `hal_can_tx`, given `&s_txf` and a zero timeout":
   `scripts/check_hal_tx.sh` (sections 1 to 3, including the "exactly one directive / final `_Static_assert`" rules of round 3), `scripts/check_glue_invariants.sh` (sections 4 and 5), the TX mutations in
   `scripts/selftest_glue_invariants.sh`, and the glue tests that expect a refusal
   (`hal_can_tx_refuses_after_all_checks_and_never_calls_the_driver`, `hal_normal_mode_is_refused_while_tx_is_commented_out`,
   `main_real_tx_disabled_is_reported_once_and_stays_passive`) and `scripts/check_elf_tx.sh`.
4. Run `make test`, `make sanitize`, `make test-poller` in WSL; rebuild; repeat the logic-analyser test of section 4 with the
   transmit enabled before any car.

Status of every pin in this firmware: **UNVERIFIED**. The default profile `WICAN_S3_V300` comes from the supplied WiCAN S3 fork
(`TX = GPIO6, RX = GPIO5, 12 V sense = ADC1 channel 6 = GPIO7, divider ratio 7.25, offset 0.0 V, no standby pin, LEDs unused`).
The fork is only a reference; the owner board may differ. A wrong pin can put a dominant level on the car CAN bus. Until every
step below passed, a real-mode build (mock CAN off) does not compile. Since round 3 (MED-D) the gate is bound to the pin VALUES, not to a
global flag: the build needs BOTH `CONFIG_CARNAV_PINS_VERIFIED=y` AND a `BOARD_PINS_VERIFIED_SIGNATURE` in `board_config.h` that equals the
signature of the pin tuple compiled in (TX, RX, standby + level, ADC GPIO + channel, divider ratio + offset, divider enable + level, LEDs,
button + level, wake pin + level). Editing ANY of those values after the verification changes the signature and stops the build until this
procedure was repeated and the new signature recorded. The `WICAN_C3` profile is refused in real mode whatever the flag says. TX, RX,
standby, ADC, divider enable, wake, LED and button pins may not be GPIO19/20 (USB), GPIO43/44 (console UART0) or GPIO33..37 (octal
flash/PSRAM). The messages are:

```
#error "pins not verified against the schematic: set CARNAV_PINS_VERIFIED after the bench test"
#error "pin values differ from the verified ones (or were never verified): BOARD_PINS_VERIFIED_SIGNATURE ... record the value printed by 'sh scripts/check_pins.sh --signature'"
#error "WICAN_C3 profile is known-bad on an S3 board and is refused in real mode"
```

Mock builds (the default) always compile and never drive any CAN pin (no TX, no standby; `hal_early_silent` does nothing in a mock build,
`standby_set` is compiled out, and since round 3 (LOW-1) the mock build has its own reset hook that is a plain `esp_restart`: it no longer
asserts the profile's standby pin first).

Safety rule for the whole procedure: **do not connect the adapter to a car until section 6 is done.** All tests below are on the
bench with a bench supply (12 V, current limit 200 mA) and a USB-CAN adapter or a second CAN node, never on the OBD port.

## 0. What you need
- Multimeter with continuity buzzer and diode mode, fine probes, the board schematic or photos of both sides.
- Bench supply 12 V / 13.8 V adjustable, 200 mA limit.
- Logic analyser (8 channels, 10 MHz or more, 3.3 V threshold) **or** an oscilloscope.
- USB-CAN adapter (any slcan/candleLight type) at 500 kbit/s, or a second CAN node with 120 ohm termination.
- Two 120 ohm resistors if the USB-CAN adapter does not terminate. (The bus needs two terminations: 60 ohm CAN-H to CAN-L measured with power off.)
- The firmware: first flash the **mock** build (default) to prove the board boots, then the real build in step 5.

## 1. Find the pins (power OFF, no flash needed)

Identify the transceiver chip (marking on the package; typical: TJA1051, TJA1042, TCAN1042, SN65HVD230, MCP2562, SIT1051). Look up
its datasheet pins: TXD, RXD, S/STB/Rs (silent or standby), VCC, VIO.

| What | Method | Expected (profile V300) | Write down |
|---|---|---|---|
| **CAN TX** | continuity from transceiver **TXD** pin to the ESP32-S3 module pad; map the pad to the GPIO number with the module datasheet | GPIO6 | |
| **CAN RX** | continuity from transceiver **RXD** pin to the module pad | GPIO5 | |
| **Standby / silent pin** | continuity from the transceiver **S / STB / Rs** pin: to GND, to 3V3, to a resistor, or to a module pad? If it goes to a module pad, which GPIO | none (value -1) | |
| **12 V sense (ADC)** | continuity from the divider midpoint (between the two divider resistors) to a module pad; the pad must be GPIO1..GPIO10 (ADC1) | GPIO7 = ADC1 channel 6 | |
| **LED pins** | only for the record; the firmware does not drive LEDs | disabled | |
| **Strapping safety** | RX must not be GPIO0/3/45/46, standby must not be one of them | | |

Rules the build enforces (so a mistake in the table above stops the build with a message): standby != TX != RX != 12 V ADC pin, no strapping pin (GPIO0, 3, 45, 46) as RX or standby, ADC pin is an ADC1 pin (GPIO1..GPIO10) and the channel number equals GPIO - 1, TX is not GPIO45/46.

### Standby pin: what to do with the result
- **No standby pin on the transceiver module that the ESP can reach** (S pin tied to GND or to a pull-up/-down): leave `BOARD_CAN_STBY_GPIO` at `(-1)`. The firmware then never drives any standby pin. Silence relies on listen-only mode, TX not routed to the controller (`tx = -1`), and TXD held HIGH by the GPIO (see 3).
- **A pad exists and it is a true standby pin** (TJA1042, TCAN1042, MCP2562 STBY: HIGH = standby, no RXD data in standby): set `BOARD_CAN_STBY_GPIO` to that GPIO and `BOARD_CAN_STBY_LEVEL` to the level that means standby (1 for the parts above).
- **It is a silent pin (TJA1051 S, TCAN1051 S, SN65HVD230 Rs):** the receiver works with the pin HIGH, so a STBY-style drive is wrong for it. Leave it at -1 (hardware pull-up is the safe state) and tell the reviewer.
- **Never** point the standby pin at a pad that is also TX, RX or the ADC (the build refuses it).

## 2. Measure the divider (power from the bench supply, adapter powered, firmware mock)

1. Power the OBD pin 16 / 12 V input with 12.00 V. Measure the voltage at the ADC pad (the divider midpoint) against GND: V_pin. Ratio = 12.00 / V_pin. Expected 7.25 (about 1.66 V at 12 V). Repeat at 14.00 V and 6.00 V; the ratio must stay constant within 1 %.
2. The pad must never exceed 3.1 V at the highest supply you will ever see (18 V gives 2.5 V at ratio 7.25: fine).
3. Note the offset: if V_pin x ratio differs from the supply by a constant, that constant is the offset (default 0.0 V).
4. Put the measured numbers into `BOARD_V12_DIV_X1000` (ratio x 1000, 7.25 = 7250) and `BOARD_V12_OFFSET_MV` (millivolts, signed). They are separate constants on purpose.
5. Check the log line `ADC not calibrated`: if it appears, the chip has no eFuse ADC calibration and the 12 V readings are only ±10 %. Do a two-point calibration against the multimeter (12.00 V and 14.00 V) and fold it into ratio and offset.

## 3. Pull-ups and the reset behaviour of TXD and the standby pin (power on, firmware NOT running: hold EN/RESET low or flash nothing)

The firmware keeps TXD HIGH and the standby pin in standby only after it is running. Between power-on and the first instruction (about 0.2 to 0.5 s) and in every reset, the pins float unless the board has pull-ups. Measure with the ESP held in reset (EN low):

| Check | Expected | If not |
|---|---|---|
| TXD (transceiver pin) voltage | HIGH (about 3.3 V): a pull-up of about 10 kohm to 3V3 exists on TXD | the board relies on the ESP internal pull-up (about 45 kohm) or nothing: add a 10 kohm pull-up TXD to 3V3 before the car, or open the TXD line (cut jumper) for stage B |
| Standby pin (if the board has one that reaches an ESP pad) | at the **standby** level (HIGH for TJA1042-type) | add a 10 kohm pull-up (standby active-high) or pull-down (active-low) |
| RXD | HIGH when the bus is idle | RXD must not be on GPIO0/45/46 (build refuses) |

Document the result in this file under "Verified values" below. Strongly recommended for stage B: **physically open TXD** (cut jumper or lifted resistor) so silence is guaranteed by hardware.

## 4. Logic analyser tests of TX silence (mock build is not enough: flash the real build in step 5 first, with CARNAV_PINS_VERIFIED set)

Channels: TXD (transceiver pin), standby pin if any, RXD, CAN-H, CAN-L (through a 10:1 probe or the USB-CAN adapter).

1. 100 power cycles with the bench supply (automatic if you have a relay, else 20 by hand): TXD never LOW, no dominant on CAN-H/CAN-L from the adapter.
2. 10 brown-out dips (12 V to 4 V and back) and 10 real watchdog resets (a debug build that blocks the owner task, so the task watchdog fires; since round 3
   `CONFIG_ESP_TASK_WDT_PANIC=y`, so the timeout really resets the chip): same
   result. `esp_restart` is a SOFTWARE reset, not a watchdog reset, so do it as well but do not count it as the watchdog case. Since LOW-2 the
   firmware drives TXD HIGH and pad-holds it before its own `esp_restart` (the hold surviving a software reset is an assumption to confirm here);
   after a power-on or a brown-out reset, and during a task-watchdog reset, TXD still floats until `hal_early_silent`, so the external
   pull-up is mandatory.
3. 10 deep-sleep wakes (voltage 13.8 V for 5 s after 12.0 V): same result, TXD held HIGH during sleep.
4. `CARNAV_MOCK_CAN` off, state LISTEN_ONLY: TXD stays HIGH with the USB-CAN adapter sending 1000 frames at 500 kbit/s. The USB-CAN adapter must report **ACK errors on its own frames** when it is the only other node (the adapter must not ACK), and no error frames from the adapter.

## 5. Receive test (BLK-2)

1. USB-CAN adapter sends 1000 frames, 500 kbit/s, 11-bit ids, 8 bytes, then 10 minutes of continuous traffic at 50 % bus load.
2. Expected: no reset (the log shows no INT_WDT reset reason), the frame counter matches, `RX ring overflow` is never logged.
3. Unplug the USB-CAN adapter mid-stream: no crash; the core goes to FAULT or back to quiet handling as designed.

## 6. How to change the pins and set CARNAV_PINS_VERIFIED

1. Edit **one file**: `components/hal_esp32s3/include/board_config.h`, the block `WICAN_S3_V300`: `BOARD_CAN_TX_GPIO`, `BOARD_CAN_RX_GPIO`, `BOARD_CAN_STBY_GPIO` (-1 = none) and `BOARD_CAN_STBY_LEVEL`, `BOARD_V12_ADC_GPIO` + `BOARD_V12_ADC_CH_NUM` (channel = GPIO - 1), `BOARD_V12_DIV_X1000`, `BOARD_V12_OFFSET_MV`. Change the string in `BOARD_PROFILE_NAME` from "(unverified)" to "(verified <date>)".
2. Run `sh scripts/check_pins.sh` (WSL: `wsl.exe -e sh -c "cd /mnt/c/dev/my/carnav-adapter-fw && sh scripts/check_pins.sh"`) and `make test`. A wrong map fails the build with a message such as `pin map error: standby pin equals CAN TX`.
2b. **Record the signature** (MED-D). After steps 1 to 5 passed and the final values are in `board_config.h`, run
   `sh scripts/check_pins.sh --signature` (add `V300`, `C3` or `PRO` for another profile) and paste the printed line over the
   `#define BOARD_PINS_VERIFIED_SIGNATURE 0` of that profile block (it sits right below the pins). Any later edit of a pin, level, divider ratio or offset
   changes the computed signature and the real-mode build stops until this section was repeated. `scripts/check_pins.sh` proves this.
3. Turn the gate off **only after** steps 1 to 5 of this file passed: either `idf.py menuconfig` -> "CarNav hardware layer" -> "Pin map verified ... (REQUIRED for real mode)", or add the line `CONFIG_CARNAV_PINS_VERIFIED=y` to `sdkconfig.defaults` and rebuild from a fresh sdkconfig. Build with `CONFIG_CARNAV_MOCK_CAN=n` (menuconfig -> "CarNav application").
4. Without CARNAV_PINS_VERIFIED a real-mode build stops with `pins not verified against the schematic: set CARNAV_PINS_VERIFIED after the bench test`;
   with the flag but without the matching signature it stops with `pin values differ from the verified ones`.

## 7. Bench tests required before the car (stage B, passive listen-only)

Everything in sections 1 to 5 passed and is written down below, plus:

1. **ADC two-point calibration** done and `BOARD_V12_*` updated (12.00 V and 14.00 V within ±50 mV of the multimeter, cold-crank steps 12 V -> 7 V -> 12 V do not crash it).
2. **Current in deep sleep** with a PPK2 or a uA-range meter over one hour (README "Sleep current"). Accept or change `CARNAV_WAKE_POLL_PERIOD_S`.
3. **BLE pairing**: plug in with no bond, the first phone pairs inside the window, the window closes, a second phone is refused, the bonded phone reconnects after unplug/replug and after a power-off of the phone, the re-pair gesture (three power-on resets in a row, each with less than 60 s of uptime and no deep sleep in between, README "Pairing") deletes the
   WHOLE bond (round 3, MED-B: `ble_store_clear()`, was a NULL-key panic that could never have worked), the window opens, and a different phone
   pairs. **Not yet run on hardware**: check the log lines `re-pair gesture: all bonds deleted` and `bonded: pairing window closed`, then that the
   old phone is refused and the new phone reconnects after an unplug/replug. Also check that a failed wipe fails closed (the old bond keeps working).
4. **Second independent logger** in listen-only on the OBD port in the car: zero frames, ACKs and error frames from the adapter over several lock, sleep and wake cycles.
5. Supervised session only, adapter unplugged afterwards, until the overnight current in the car is measured.

**Listen-only "error passive" is an IDF artifact, not a bus fault (2026-12-03).** With `CONFIG_TWAI_ERRATA_FIX_LISTEN_ONLY_DOM=y`
(IDF default on the S3; it must stay on) IDF 5.5.5 starts every listen-only node with REC forced to 128 (`twai_hal_v1.c`), so
the driver reports ERROR_PASSIVE from the first moment, even on a silent, healthy bus. Before this was handled the core saw a
real error passive and never opened the gate: in the ID.3 the adapter stayed "car awake (passive)", can_link "error passive",
no data. `hal_esp32s3.c` now ignores the driver's passive state (and shows REC 128 as 0) only while the live node is
listen-only and the errata fix is compiled in (`cn_twai_lo_artifact`, `cn_hal_pure.h`). Real RX errors, error frames and
bus-off are still reported, and in NORMAL mode an error passive still faults (INV-10). Do not "fix" this by turning the
errata option off or by removing the filter. State / TEC / REC changes are logged (rate-limited, "TWAI state ...") and show
on the web Log page; the artifact line ends with "(listen-only errata artifact, ignored)".

## 8. Optional helper: autodetect RX / TX from the web "Pin test" page (2026-11-30, Kconfig `CARNAV_PIN_TEST`, default off)
**REMOVED 2026-12-03** (pins verified; OTA_WEB_DESIGN.md section 7): the text below is history, none of it is in the tree any more.


For the XIAO ESP32-S3 + SN65HVD230 breakout wired by the owner. Design and safety rules: OTA_WEB_DESIGN.md section 7. It REPLACES NOTHING above:
its result is a hint, you still change the pins by hand (section 6), re-run steps 1-5 and record the signature. Nothing is configured automatically.
- Candidates (Kconfig `CARNAV_PIN_CANDIDATES`): GPIO 1,2,3,4,5,6,8,9,43,44. GPIO7 (12 V sense) and GPIO21 (LED) are never touched. GPIO43 / 44 are the
  console UART: console output on them pauses while they are scanned (USB serial is unaffected) and is restored at once.
- **Stage 1, RX (normal build, listen-only, nothing is sent).** Build with `CONFIG_CARNAV_WEB_UI=y` and `CONFIG_CARNAV_PIN_TEST=y`. Car ignition ON
  (engine not running, V12 between 12.2 and 13.0 V), open the WiFi window with the phone (WIFI_ON, BENCH_CHECKLIST.md 22), open the page, tab
  "Pin test", tick **force** (the adapter shows no bus precisely because its RX pin is probably wrong), "Start RX scan". Per candidate pin a 100 ms
  edge probe, then (only for pins that toggle) a listen-only TWAI run at 500k / 250k / 125k / 1M (tick "also 100k / 83.3k" for the slow rates).
  Verdict `RX = GPIOn at X bit/s, N frames`, or `no CAN activity found: car asleep? wrong pins? wrong bitrate?`. Download the report
  (`carnav-pintest.txt`): it holds the table, the conditions and the lines to apply (`CONFIG_CARNAV_CAN_RX=n`, `CONFIG_CARNAV_CAN_BITRATE=n`; in this
  tree the pins are the profile macros `BOARD_CAN_RX_GPIO` / `BOARD_CAN_TX_GPIO` of `board_config.h`).
- **Stage 2, TX (BENCH ONLY, `CONFIG_CARNAV_PIN_BENCH=y`, a separate image that is never signed or put in a car).** Adapter on the bench supply
  (12.2 .. 12.9 V), the transceiver alone on the bench, CAN bus NOT connected to the car, car asleep. The page shows the TX block only in that image;
  tick "bus NOT connected to the car ..." and start. It needs the RX pin from stage 1 (same session) or the configured RX; it drives ONE candidate at
  a time low for about 1 ms (3 plain GPIO pulses, NOT a CAN transmit) and watches the RX pin for the echoed dominant bit: `TX = GPIOn`. A candidate
  that something else drives is skipped. Refused when the bus is active, the car is not asleep or V12 >= 13 V.
- Never run the pin test with the adapter connected to the car in a moving vehicle; it is for the parked, owner-attended case.
- Hardware-only, not proven by any host test: BENCH_CHECKLIST.md items 30..36.

## Verified values (fill in on the weekend)

| Item | Value | Date | By |
|---|---|---|---|
| Transceiver part | | | |
| CAN TX GPIO | | | |
| CAN RX GPIO | | | |
| Standby pin (GPIO or none) / polarity | | | |
| 12 V ADC GPIO / channel | | | |
| Divider ratio (x1000) / offset (mV) | | | |
| Recorded `BOARD_PINS_VERIFIED_SIGNATURE` (section 6, 2b) | | | |
| TXD pull-up present (kohm) / standby pull present | | | |
| Logic analyser TX silence (step 4) | | | |
| USB-CAN receive test (step 5) | | | |
