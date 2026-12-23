# Bench checklist: verify the pins in about an hour (short form of PIN_VERIFICATION.md)

Rule: **the adapter is not connected to a car** until every step here passed. Bench supply 12 V with a 200 mA limit, USB-CAN adapter
or a second CAN node, never the OBD port. The firmware stays the mock build (the default) until step 6.

**TX is commented out (2026-11-18).** The firmware cannot transmit: the TWAI transmit call in `hal_can_tx` is commented out
(marker `REAL-TX-DISABLED`), NORMAL controller mode is refused, and the core stays listen-only (Status `last_error` 0x0005 =
TX disabled, reported once; not a bus fault). Every step below is a listen-only test and is done with TX commented out.
Re-enabling is step 8 and PIN_VERIFICATION.md "TX is commented out".

## Tools
Multimeter with continuity buzzer, fine probes, the board schematic or photos of both sides, bench supply, logic analyser (or
oscilloscope), USB-CAN adapter (500 kbit/s), two 120 ohm resistors if the adapter does not terminate.

## 1. Find the pins (power off) - write the values into the table at the end
| What | How | Expected for profile V300 |
|---|---|---|
| Transceiver | read the marking (TJA1051, TJA1042, TCAN1042, SN65HVD230, MCP2562, ...) and the datasheet pins TXD / RXD / S or STB / VCC | - |
| CAN TX | continuity transceiver TXD to the ESP32-S3 module pad, map pad to GPIO | GPIO6 |
| CAN RX | continuity transceiver RXD to the module pad | GPIO5 |
| Standby / silent pin | continuity of S/STB/Rs: to GND, 3V3, a resistor, or a module pad (which GPIO)? | none (-1) |
| 12 V sense | divider midpoint to a module pad; must be GPIO1..10 (ADC1), channel = GPIO - 1 | GPIO7, channel 6 |

Not allowed: TX, RX, standby, ADC, wake, LED, button on GPIO19/20 (USB), GPIO43/44 (console), GPIO33..37 (flash/PSRAM); RX or standby on
GPIO0/3/45/46. The build refuses these.

Standby pin: part with true standby (TJA1042, TCAN1042, MCP2562: HIGH = standby) and a pad -> set GPIO and level 1. Silent pin (TJA1051 S,
SN65HVD230 Rs) or no pad -> leave -1.

## 2. Divider (adapter powered from the bench supply, mock firmware)
Measure the voltage at the ADC pad at 6.00, 12.00 and 14.00 V. Ratio = supply / pad voltage (expected 7.25, about 1.66 V at 12 V; must
be constant within 1 %). Pad voltage must stay under 3.1 V at the highest supply (18 V gives 2.5 V). Offset = constant difference.
Constants: `BOARD_V12_DIV_X1000` (ratio x 1000, 7.25 = 7250) and `BOARD_V12_OFFSET_MV`.

## 3. TXD and standby with the ESP held in reset (EN low)
TXD must read HIGH (about 3.3 V): a pull-up of about 10 kohm to 3V3. If not, add one before any car. Standby pin (if reachable) must read the
standby level. For stage B open the TXD line physically (cut jumper or lifted resistor) so silence is guaranteed by hardware.

## 4. Edit one file, then check
`components/hal_esp32s3/include/board_config.h`, block `WICAN_S3_V300`: `BOARD_CAN_TX_GPIO`, `BOARD_CAN_RX_GPIO`, `BOARD_CAN_STBY_GPIO` (-1 =
none) + `BOARD_CAN_STBY_LEVEL`, `BOARD_V12_ADC_GPIO` + `BOARD_V12_ADC_CH_NUM`, `BOARD_V12_DIV_X1000`, `BOARD_V12_OFFSET_MV`, and change
`BOARD_PROFILE_NAME` from "(unverified)" to "(verified <date>)". Then, in WSL:

```
wsl.exe -e sh -c "cd /mnt/c/dev/my/carnav-adapter-fw && sh scripts/check_pins.sh && make test"
```

## 5. Logic analyser (real build needs step 6 first)
TXD / standby / RXD / CAN-H / CAN-L. 100 power cycles (20 by hand if no relay), 10 brown-outs (12 V to 4 V and back), 10 watchdog resets,
10 deep-sleep wakes: TXD never LOW, no dominant level from the adapter. Listen-only with the USB-CAN adapter sending 1000 frames: TXD stays
HIGH, the adapter sees ACK errors on its own frames (we must not ACK). Receive test: 1000 frames, then 10 minutes at 50 % bus load: no
reset, frame count matches, no "RX ring overflow".

## 6. Record the signature and switch real mode on (only after 1 to 5 passed)
```
sh scripts/check_pins.sh --signature          # prints the #define BOARD_PINS_VERIFIED_SIGNATURE line
```
Paste that line over `#define BOARD_PINS_VERIFIED_SIGNATURE 0` of the profile block. Then `CONFIG_CARNAV_PINS_VERIFIED=y` (menuconfig or
`sdkconfig.defaults`) and `CONFIG_CARNAV_MOCK_CAN=n`, rebuild from a fresh sdkconfig (README_BUILD.md). Any later change of a pin, level,
ratio or offset changes the signature and stops the build until this list is repeated.

## 7. Before the car (stage B, passive listen-only)
ADC two-point calibration (12.00 / 14.00 V within +-50 mV; 12 -> 7 -> 12 V steps do not crash it); sleep current over one hour; BLE pairing
(first phone pairs, window closes, second phone refused, bonded phone reconnects, re-pair gesture wipes the whole bond); a second
independent logger on the OBD port in the car shows zero frames, ACKs or error frames from the adapter over several lock, sleep and wake
cycles. Supervised sessions only.

## 8. Re-enable the transmit (stage C only, owner decision, after 1 to 7)
Follow PIN_VERIFICATION.md "TX is commented out": uncomment the five lines of the `REAL-TX-DISABLED` block in `hal_can_tx` and
delete the three refusal lines, set `HAL_REAL_TX_BUILT 1`, change the INV-4 rule back to exactly ONE live call in
`scripts/check_hal_tx.sh`, `scripts/check_glue_invariants.sh`, `scripts/selftest_glue_invariants.sh`, `scripts/check_elf_tx.sh`
and the glue tests that expect a refusal, then in WSL:

```
wsl.exe -e sh -c "cd /mnt/c/dev/my/carnav-adapter-fw && make test && make sanitize && make test-poller"
```

Rebuild, and repeat the logic-analyser test (step 5) with the transmit enabled before any car.

## Fill in
| Item | Value | Date |
|---|---|---|
| Transceiver part | | |
| CAN TX GPIO | | |
| CAN RX GPIO | | |
| Standby pin (GPIO or none) / level | | |
| 12 V ADC GPIO / channel | | |
| Divider ratio x1000 / offset mV | | |
| TXD pull-up (kohm) / standby pull | | |
| Recorded signature | | |
| Logic analyser TX silence | | |
| USB-CAN receive test | | |

## 9. OTA (2026-11-19, OTA_DESIGN.md) - bench only, never in a moving vehicle
Bench supply **12.4 .. 12.6 V** (BEGIN, FINISH and REBOOT need **12.2 <= V12 < 13.0 V** as soon as a valid reading >= 6 V was
seen since boot (the `car_seen` latch); **12.0 V is below the floor and every BEGIN is refused `0x0105`**; 13.0 V or more means
"car running", `0x0104`) or USB power only (V12 < 6 V and no CAN frame since boot: "no car attached", allowed), USB-CAN adapter on
the bus but silent, a bonded phone with the OTA client (later task) or a BLE test tool that can write the OTA characteristics
(OTA_PROTOCOL.md). Keep the serial console open. A supply that is switched between 12.4 V and 5 V mid-test counts as "car seen":
the later readings below 6 V are then refused `0x0105`, not treated as bench.

1. **First OTA-capable image by cable** (README_BUILD.md "OTA"): `idf.py -B build_idf flash` writes bootloader (with rollback),
   `partitions.csv` and the factory app. Log: `fw version 2 (0.2.0), min 0, confirmed, keys NONE` (or `yes` after the key
   ceremony). Bond still present (NVS kept its place).
2. **Window**: unplug/replug twice (the first boot shorter than 60 s of uptime; the time the adapter is unpowered between the two
   plug-ins is not measured, see OTA_DESIGN.md section 6): `OTA window OPEN for 900 s`. Once only, or a software reset: no window.
   Note the real behaviour once: plug in, unplug after 20 s, wait 10 minutes, plug in again: the window opens (the counter survives).
   Info characteristic: flag WINDOW_OPEN, `running_version` 2.
3. **Wrong key rejected**: sign an image with a second, throw-away key (`keygen --key-id 9` into a temp dir) and BEGIN: RESP
   `0x0118` (unknown id) or `0x0119` (same id, other key); `esp_ota_begin` never logged, the boot partition unchanged.
   A package with `tx_enabled` (`--allow-tx-for-negative-test`): `0x0115`.
4. **Good update**: owner-signed package (`ota_sign.py sign --elf ...`, release gate passed) with a higher version: ACKs every
   4 KB, FINISH `0`, REBOOT. New image logs `PENDING_VERIFY`, then `new image confirmed (self-test passed)` after 60 s or a little
   more (CONTRACT v3); Info `min_version` = new version. Note the transfer time and the **BEGIN latency (Ed25519; reviewer
   estimate 0.1 to 0.5 s, never measured)** for the gap list and OTA_DESIGN.md section 2. At MTU 196 (force it in the phone
   tool) the BEGIN RESP must report `chunk_max` 183 and a 184-byte chunk must be NAK `0x0124`.
5. **Interrupted update recovers**: cut the bench supply (a) half-way through the transfer, (b) between FINISH and REBOOT,
   (c) right after REBOOT before the confirmation (within 60 s). (a): old image boots, Info shows no session; (b): the new image
   boots pending (it was activated) and confirms; (c): the bootloader rolls back to the old image. Repeat (a) 10 times.
   Brown-out: ramp 12 V -> 5 V -> 12 V during the transfer: a complete image always boots.
6. **Rollback on a bad image**: a signed test build that fails its self-test (e.g. built with BLE start forced to fail, one whose
   NimBLE host never syncs, or one that calls the HAL transmit) boots pending, logs `self-test FAILED`, TXD stays HIGH through
   the restart (logic analyser: the rollback goes through the HAL reset hook), and the bootloader returns to the previous image
   within 180 s. A downgrade package (version <= running or <= min) is refused `0x0117`.
7. **Window closes** (supply 12.4 .. 12.6 V): open the window, then (a) wait 15 min, (b) let the USB-CAN adapter send 10 frames/s,
   (c) raise the supply to 13.5 V: the window closes ((b) `0x0103`, (c) `0x0104`); a running transfer is aborted with EVENT and the slot is not
   activated.
8. **Never while the bus is active**: with the USB-CAN adapter sending, BEGIN is refused `0x0103`; with it silent, BEGIN works
   only after 30 s of silence and with the core in LISTEN_ONLY_ASLEEP (Status `adapter_state` 1). Since v3.2 FINISH and REBOOT need
   the same: send one single frame from the USB-CAN adapter after the last chunk: FINISH is refused `0x0103` (state stays 2) for 30 s,
   then works.
9. **Resume** (supply 12.4 .. 12.6 V as above): switch the phone's Bluetooth off for 20 s mid-transfer, back on, reconnect, BEGIN
   again with the same package: RESP gives the resume offset, the transfer completes. Off for more than 60 s: the session is gone
   (`0x0140`). With the supply at 12.0 V or 12.1 V this whole section fails with `0x0105` (below the 12.2 V floor); between 12.0 and
   12.2 V a running session survives but FINISH / REBOOT wait.
10. Logic analyser on TXD during steps 4 to 6 and 11: TXD never LOW (the OTA path has no transmit; TX stays commented out).
11. **Deep sleep with an image waiting (review M4, CONTRACT v3)**. The bootloader is built with
   `CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP=y`, so a deep-sleep wake boots the image that ran before the sleep without
   the rollback logic; the firmware must therefore reset instead of sleeping. (a) READY, REBOOT never sent: let the bench go
   quiet so the core asks for sleep (or send REQUEST_ADAPTER_SLEEP): the log shows `OTA: new image activated (starts now):
   reset instead of deep sleep`, the adapter restarts (no `deep sleep` line), the NEW image boots `PENDING_VERIFY`. (b) New
   image on trial (first 60 s after its boot): send REQUEST_ADAPTER_SLEEP (quiet bus): since v3.2 the sleep is DEFERRED, the log
   shows no `reset instead of deep sleep`, the image confirms itself at about 60 s and the adapter then deep-sleeps (Info
   `running_version` stays the NEW version). (b2) the same with the bench supply dropped below 12.0 V (the undervoltage sleep is
   not deferred): `image on trial (rolls back): reset instead of deep sleep`, then the OLD image boots. (c) After the confirmation the adapter deep-sleeps normally and
   10 timer wakes boot the confirmed image (fast path, no validation). TXD HIGH throughout (logic analyser), sleep current as in
   section 7. (d) Owner decision input (OTA_DESIGN.md section 10 item 5): measure the timer-wake time and the average sleep
   current with the option on and, in a scratch build, off.
12. **REBOOT interlocked (CONTRACT v3)**: after FINISH `0`, let the USB-CAN adapter send 10 frames/s and send REBOOT: RESP
   `0x0103`, no restart, Info `state` 5. Same with 13.5 V: `0x0104`. Stop the frames, wait for the window to close (15 min) and
   send REBOOT: `0x0101`; the new image then starts at the next power cycle or sleep entry (step 11a).
13. **FINISH interlocked**: stream the whole image, then send 10 frames/s and FINISH within 100 ms: RESP `0x0103`, `state` 2,
   nothing activated (`esp_ota_set_boot_partition` never logged); the next tick ends the session (EVENT `0x0103`).
14. **V12 rule after a car was seen**: with frames seen since boot, disconnect the 12 V sense (or force the ADC fault) and
   send BEGIN: `0x0105`. On USB power with no frame since boot BEGIN is allowed (bench case).
15. **v3.1 12 V floor**: bench supply 12.1 V: BEGIN `0x0105`; 12.3 V: BEGIN ok; lower to 12.1 V mid-transfer: the transfer
   continues, FINISH `0x0105`; raise to 12.3 V: FINISH `0`; lower to 11.9 V during a session: EVENT `0x0105` within 100 ms, and
   the safety core sleeps after its 60 s undervoltage hold. After REBOOT at 12.3 V the new image boots without the T3 sleep and
   confirms. Record the real divider reading against the supply (the 200 mV margin assumes a calibrated reading).
16. **v3.1 no sleep during a session**: phone connected, wait 9 min 30 s of quiet bus, BEGIN, switch the phone's Bluetooth off for
   50 s (shorter than the 60 s idle timeout `CN_OTA_IDLE_MS`, so the session is still there; the quiet bus is then at about 10 min 20 s,
   past the 10 min no-phone limit: no `deep sleep` in the log), back on within 60 s of the loss, resume BEGIN: RESP with the resume
   offset. (Off for more than 60 s ends the session with `0x0140`, see step 9; that is not what this step tests.) After ABORT the adapter
   sleeps within seconds (quiet > 10 min, no phone).
17. **Watchdog and rollback timer (round 3 M3, bench only, test builds)**: (a) a signed test build of a pending image whose owner task
   blocks (e.g. `vTaskDelay(portMAX_DELAY)` at the top of the loop): the task watchdog must RESET the chip after about 5 s
   (`Task watchdog got triggered` followed by a reboot, reset reason TASK_WDT; before round 3 only the message appeared) and the
   bootloader must boot the OLD image; repeat 10 times. (b) the same test build with the owner task spinning while it still feeds the
   watchdog (it never runs its self-test): at 190 s the log shows `rollback watchdog: the image was not confirmed ...`, then the
   restart, and the OLD image boots. (c) a blocked OTA task during a session: after 5 s the watchdog resets the chip; with the watchdog
   disabled in a scratch build the core must stop being held awake after 15 s (no deep sleep prevented for good).
   (d) Log `uxTaskGetStackHighWaterMark` of the `cn_ota` task (6144-byte stack) during BEGIN: the Ed25519 verification path is
   estimated at 3.5 to 4 KB, unmeasured (round-3 I4); record the real minimum free stack.
   (e) (round 4) Logic analyser on TXD during (a), (b) and (c): the task-watchdog panic reset and the timer's stage-2 plain
   `esp_restart()` do NOT run the HAL reset hook, so TXD is not driven recessive and pad-held by the firmware on these two paths; it
   must stay recessive (HIGH) through the reset only because of the board TXD pull-up (section 8). Record the TXD level and the
   time TXD is not driven; stage 1 of the timer (posted restart through the owner task) does run the hook. (f) With a scratch build
   that sets `CONFIG_ESP_TASK_WDT_INIT=n`: the log shows `task watchdog: ... could not be subscribed` for both tasks and a pending
   image fails its self-test and rolls back (the release gate refuses such a configuration; this only proves the on-target path).
18. **FINISH / REBOOT need a quiet bus (v3.2, L1)**: see step 8 (one single frame from the USB-CAN adapter after the last chunk:
   FINISH `0x0103`, state 2, accepted again after 30 s); same for REBOOT after FINISH (`0x0103`, state 5).
19. **Mock / real images (v3.2, L5)**: BEGIN with the host test package of a MOCK build on this real adapter (and a real package on
   the mock build): RESP `0x0116`, no `esp_ota_begin` in the log. `ota_sign.py sign` of a mock image with a production key is refused.
20. **Deferred sleep request during the trial (v3.2, L4)**: see step 11(b) / (b2).

## Web UI (CARNAV_WEB_UI, 2026-11-30): HARDWARE-ONLY items
Everything below is NOT proven by any host test. What the host tests cover is the portable core (window rules, token / lockout, Host /
Origin, limits, log switches and scrubbing, values JSON, upload through the real OTA core with a fake flash) and the check scripts;
the IDF glue (`main/ota_web.c`) is compile-checked only (see README_BUILD.md and the report), never run.
Build with `CONFIG_CARNAV_WEB_UI=y` (off by default); bench supply 12.3 V, CAN bus quiet, USB-CAN adapter on the bus.
21. **Image size**: MEASURED in a scratch ESP-IDF 5.5.5 build (2026-11-30, owner-accepted real build + `CONFIG_CARNAV_WEB_UI=y`): 1 039 056 bytes (0xfdad0) in a 1 048 576 byte slot = 9 520 bytes free (0.9 %), versus 547 088 bytes with the option off, i.e. the web UI adds about 492 KB, not the 150..250 KB the design estimated. It FITS but with no margin: any growth (or a WiFi option change) breaks the OTA slot and the partition table cannot be changed over the air. Trim (`CONFIG_ESP_WIFI_*` buffers, WPA3 / SAE, lwIP, mbedtls) before this is flashed to the car. Still to record on the device: the growth
   (WiFi / lwIP / httpd, expected 150..250 KB) and the free heap at idle and with the window open (design: >= 100 KB needed at open).
22. **WIFI_ON over the bonded link** (a BLE tool such as nRF Connect, MTU 247): subscribe to OTA Control, write `06`: RESP
   `81 06 0000 01 ...` then `86 <ttl 2 bytes> <token 16> <passphrase 10 ASCII>`. Refusals: no gate (`0101`), not bonded (ATT `05`, never
   reaches it), V12 >= 13 V (`0104`), 12.1 V (`0105`), a frame on the bus in the last 30 s (`0103`), MTU 23 (`0108`), firmware without
   the option (`0150`). In the owner-accepted pin mode the gate is the two-power-up gesture only (no OTA window there): the WiFi window
   opens, the page shows status / values / log, an upload is refused `0x0101` and the OTA window stays closed.
23. **SoftAP**: SSID `CarNav-XXXX` (BT MAC bytes 4..5), WPA2, a wrong passphrase never joins, one station only (a second phone cannot
   join), `http://192.168.4.1/` loads on Android and a PC, Android's "no internet, stay connected" prompt behaviour, every `/api/*`
   without token: 401, with a wrong token three times: the AP disappears at once (lockout), curl with `Host: evil` / `Origin: null`: 403.
24. **Window limits**: AP gone after 10 min (the page countdown matches); gone within 100 ms of: a CAN frame burst, the car waking
   (door / key fob), V12 >= 13 V, V12 < 12.0 V, the OTA window closing; the page shows the reason for 5 s; BLE stays up and a new WIFI_ON
   gives a NEW passphrase and token. Radio: BLE advertising / bonded link keeps working with the AP up (coexistence), BLE command latency
   measured; AP teardown returns the heap (compare free heap before / after three windows); no leak, no watchdog reset.
25. **Current draw** with the AP idle (design estimate 100..130 mA) and during an upload, on the bench supply; confirm the 12.2 V floor /
   12.0 V hard stop protect the car battery in a real parked car (window length x current).
26. **Upload end to end**: a signed `.cnota` from the page: bit-exact in the inactive slot, FINISH, restart button, PENDING_VERIFY boot,
   self-test confirms (BLE comes up, WiFi is OFF after the restart because the window died), `min_version` raised. Throughput (design
   estimate 300..500 KB/s). Unsigned / wrong-board / TX-enabled / downgrade packages: refused with the page showing the numeric code,
   nothing written (log shows no `esp_ota_begin`). Ignition on (V12 >= 13 V) or a bus burst DURING the upload: transfer aborts, window
   closes, nothing activated, old image boots. Pull the phone's WiFi mid-upload: 60 s idle abort.
27. **Log page on hardware**: default quiet after every boot and after every window (no line shown); level `info` then shows the
   `carnav` / `cn_ble` / `cn_ota` lines and the core debug-log (RTC) entries incl. the previous boot's `boot` event; categories switch
   per component; download and clear work; `debug` shows nothing extra in the default sdkconfig (`LOG_MAXIMUM_LEVEL_INFO`, the page
   says so); grep a downloaded log for the passphrase, the token, the BLE passkey and bond / key material after a pairing and an OTA
   run: none present; UART output is unchanged by the hook (tee) and by the level switches (only ever more verbose than boot).
28. **Car values page against the car**: with the real bus read (not the current error-passive state) every dashboard signal of the
   Android app shows the same text, unit and freshness as the app for the same moment; with the bus not read (error passive / no
   traffic / bus off) every bus-derived signal shows "no data" and no number; `V12_ADAPTER` keeps showing the adapter's own measured V12.
29. **No bus effect**: logic analyser / second node on the bus with the window open, the page polled at 1 Hz for 10 min, log level
   `debug`, an upload: TX stays recessive, `hal_tx_refused_count` stays 0, the CAN error counters do not move.

## Pin test page (CARNAV_PIN_TEST / CARNAV_PIN_BENCH, 2026-11-30): HARDWARE-ONLY items
**REMOVED 2026-12-03** (pins verified; OTA_WEB_DESIGN.md section 7): the text below is history, none of it is in the tree any more.

Host tests cover the engine, the routes, the gates and the check scripts with a FAKE pin / TWAI layer (`test/web/test_pinscan.c`, `scripts/check_pinscan.sh`).
`hal_pinscan.c`, `hal_pinbench.c`, `pinscan_glue.c`, the controller hand-over in `hal_esp32s3.c` and the scan task in `ota_web.c` are compile-checked
only (scratch ESP-IDF 5.5.5 builds), never run. Build `CONFIG_CARNAV_WEB_UI=y` + `CONFIG_CARNAV_PIN_TEST=y` (stage 1); the bench image adds
`CONFIG_CARNAV_PIN_BENCH=y` and is NEVER signed or put in a car.
30. **Image sizes on the real build** (numbers of the scratch build are in OTA_WEB_DESIGN.md section 7 / the report): the slot must keep a margin; re-measure
   after any WiFi / lwIP option change.
31. **Stage 1 on a known good bus** (bench CAN source, 500 kbit/s, a USB-CAN adapter sending, transceiver breakout wired RX to GPIO a, TX to GPIO b from the
   candidate list): force ticked, the scan finds RX = GPIO a at 500000; repeat at 250k / 125k / 1M and with the slow switch (100k / 83.3k); a wrong
   wire (RX on a pin outside the list) gives `no CAN activity found`; a pin with a floating wire never produces a TWAI run unless it toggles.
32. **Controller hand-over**: with the normal firmware listening (error-passive on the wrong pin is fine) start the scan: `hal_scan_hold` is granted within
   a second (else the page says "controller could not be released"), the TWAI interrupt count and the heap are unchanged afterwards, the normal listen restarts on
   its own pins, TXD (GPIO of the profile) is recessive (high) on a scope before / during / after the scan, no dominant bit on CANH / CANL at any time
   (logic analyser on TXD and the bus). A deep sleep request during a scan must not leave TXD floating (hold_quiet_pins re-drives it).
33. **Console pins**: with GPIO43 / 44 in the list, UART console output pauses during their scan and resumes right after (UART0 pins restored); USB serial
   output is unaffected; no garbage / reset on the UART afterwards. Candidate pins keep an input pull-up until the reboot (check leakage on an unwired pin: none).
34. **Gates on the device**: scan refused (409 with the reason) with the window closed, during an update upload, without bus activity and without force; an
   upload attempt during a scan is refused 409; closing the window or pressing stop mid-scan ends it within about one second and the controller is back;
   V12 >= 13 V / bus burst closes the window and with it the scan. No effect on the BLE link or the 500 ms status during the scan except the CAN data.
35. **Bench stage (bench image only)**: refused without the tick, with the bus active, with V12 >= 13 V, with the car awake; with the transceiver alone on the
   bench and the supply at 12.5 V: exactly the TXD pin shows ECHO (3 of 3 pulses), all other candidates `no echo`; a pin driven by the transceiver RXD
   is `driven (skipped)` and never pulsed (scope on RXD: no contention); each pulse is one 1 ms low then high on the TXD pad only (logic analyser on all candidate
   pins: one pin at a time, never two, never the RX pin, never GPIO7 / GPIO21); the CAN bus lines show the dominant bits only because the transceiver is
   alone. The release gate must refuse this image (`tools/ota_sign.py`: `hal_pinbench_*` symbol, `OTA_SDKCONFIG` with the bench option).
36. **Report / apply hint**: the downloaded `carnav-pintest.txt` matches the page, is plain text, names no token / passphrase, and is empty again after a reboot
   (RAM only). Applying its pins by hand (board_config.h profile + PIN_VERIFICATION.md section 6) is the only way they change.
