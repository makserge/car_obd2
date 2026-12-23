# OTA from the adapter's own web UI: design (2026-11-30, DESIGN ONLY, nothing implemented)

**2026-12-03: the car image runs the PERMANENT web UI (section 8); the pin test of section 7 is removed.**

**Change 2026-12-04 (user request; `cn_ota.h`, `cn_ota.c`):** the Wi-Fi / BLE OTA interlocks no longer use the "car running" 12 V upper limit (>= 13.0 V) nor the "car asleep / bus quiet >= 30 s" requirement. Only an adapter that is itself transmitting blocks an update (`bus_active = gate_open || polling`). The 12 V floor for BEGIN / FINISH / REBOOT is `CN_OTA_V12_MIN_MV` = 12.0 V (was 12.2 V); the running-session abort floor stays 12.0 V. A car-awake adapter, foreign bus traffic and the 12 V level above the floor no longer matter; the window closes only when the adapter polls. Reason: the ID.3's Li-ion 12 V (13..15 V awake, 12.06..12.7 V asleep, adapter unpowered when the car sleeps) made the old conditions almost never met together. Unchanged: image hash, signature policy, anti-rollback, link-secure, window time, session limits, rollback after a failed self-test. Older wording below (13 V, 12.2 V, asleep, 30 s quiet) is superseded by this note.

Rule of the design: **the web page is one more transport for the existing `cn_ota` core.** It adds no new trust decision. An
unsigned, downgraded, TX-declaring or badly timed image is refused exactly as over BLE (OTA_DESIGN.md sections 2-7, OTA_PROTOCOL.md).

## 1. How the GPS logger does it (facts from `C:\dev\my\gps-logger\firmware\src`)

- WiFi (`wifi_connector.cpp`): STA only, two stored networks, tries the last good one first; if none connects, WiFiManager opens the
  setup AP `GPSLogger-Setup-xxxx` (open, no password, `setConfigPortalTimeout(180)`). It needs a LAN because it syncs tracks to a backend.
- Own UI (`web_server_ui.cpp`): Arduino `WebServer`, one embedded HTML page (status, calendar, settings, WiFi, debug-log viewer + download
  `/api/log`, OTA panel). Opened by IP on the LAN. Reachable only while awake on WiFi (parked/charging, 5 min windows).
- OTA: `POST /update` (multipart field `firmware`) streams into `Update.begin(UPDATE_SIZE_UNKNOWN)` / `Update.write` / `Update.end(true)`,
  then reboots; the page polls `GET /api/ota/status`. **No signature, no version check, no login**: whoever reaches the page can flash anything.
  `Update.end()` only validates the ESP image format. Rollback is the Arduino default (no self-test).
- Its protections are all transport-level: (a) `requestAllowed()` checks Host is an IP / local name and, for POST, that Origin/Referer
  names the same host (blocks drive-by cross-site POST to `/update`, "null" origin refused); (b) refuses while a sync pass runs
  (`rejectIfSyncing`, `syncManager.isSyncing()`); (c) in the WiFiManager portal `/update`, `/u`, `/erase` are overridden with 403 (the AP
  is open, 3 minutes, anyone in range could flash). WiFiManager registers its routes after the callback and `WebServer` uses the first
  match, so the overrides win; hiding the menu buttons alone would not have been enough. Reason: OTA only on the device's own UI on a
  LAN the owner already joined.
- `otaEnabled` exists in `config.h` / `config_manager.cpp` (default true, persisted) but no handler reads it: a dead flag. Do not copy it.

Lessons taken: own page + status-poll pattern, Origin check, 403 on the open setup path, refuse while busy. Not taken: unauthenticated,
unsigned, always-available OTA. The adapter sits on a CAN bus in a car; the bar is much higher.

## 2. Proposed adapter web UI

**WiFi mode: own SoftAP (WPA2-PSK, never open), no STA, default and only mode in v1.** Why: the car has no known WiFi; no credentials to
store or leak; no captive-portal / WiFiManager (the thing the GPS logger had to neuter); the AP exists only inside the window; the phone
needs no internet. Costs: phone loses mobile data while joined (acceptable, 1-3 min); some Android versions drop an AP without internet
(user taps "stay connected"). Joining a home WiFi (STA) is a later option, not v1: it needs stored credentials and a larger attack surface.
AP: SSID `CarNav-<last 4 of MAC>`, password = per-device 10-char key printed on the label (same source as the BLE passkey label), channel 1,
hidden = no (hidden adds nothing), max 1 station (`max_connection=1`), fixed 192.168.4.1, no DNS captive hijack, no mDNS.

**Pages** (one embedded HTML + JSON API, ~12 KB, no external assets, strict CSP):
1. Status: firmware version, running slot, rollback state, V12, car state (safety core mode), bus fps, uptime, reset reason, `TX built: no`.
2. Log viewer: tail of the debug ring (`cn_dlog`, RTC no-init ring that survives deep sleep and watchdog resets, `hal_dlog_print`) plus an
   in-RAM ESP_LOG ring (new, 8 KB, hooked with `esp_log_set_vprintf`, tee to UART). `GET /api/log?since=N` polling and download. Read-only.
   The page shows the previous boot's reason and the trial/rollback outcome, which is what the owner needs without a cable.
3. OTA: file picker (`.cnota`), progress bar, result text with the numeric refusal code (the same 0x01xx codes as BLE, translated).
4. No config editing, no WiFi settings, no erase / re-pair endpoints in v1. Everything is read-only except OTA upload and "close window".

**How it is switched on** (a window opened by a deliberate local act, never always-on): reuse the existing OTA window gesture (no-button
board: two power-on resets in a row; button board: hold >= 3 s) and `cn_ota_window_from_boot`. Today that gesture opens the 15 min BLE OTA
window; add a second, separate gesture-free choice: **WiFi starts only when the window is open AND the phone asks for it over the bonded
BLE link** (a new OTA control opcode `WIFI_ON`, answered with the AP password hash hint and a one-time token) OR, simpler and default, the
gesture variant "window opened with the WiFi hold" (button board: hold >= 6 s; no-button board: three-then-... is already the re-pair count,
so no-button boards use the BLE opcode only). Rationale: a bonded phone is already proven to be the owner's; WiFi is never started by a
radio-side stranger. Window rules unchanged: 15 min, RAM only, closes on reboot; closes at once only when the adapter transmits (gate open / polling; 2026-12-04, was bus active / car awake / V12 >= 13 V).
WiFi stops when the window closes (AP down, stack deinit, RAM returned). Radio energy: AP idle is ~100-130 mA vs ~30 mA budget, so the
window is meant for a parked car and the 12.0 V floor (2026-12-04, was 12.2 V) covers battery protection.

**Authentication** (the web has no BLE bond, so we need an equivalent of `link_ok`):
- Layer 1: WPA2-PSK with the label key (stops casual joiners). Layer 2: **per-window token**: when the window opens by gesture, the
  adapter generates a random 128-bit token with `esp_random` (hardware RNG, WiFi/BT on so true-random) and shows it via the BLE bonded
  link or, for the gesture-only path, as a 6-digit code blinked / printed on UART and on the label-less boards fallback = BLE only.
  Every mutating call carries `X-CN-Token`; compared in constant time; 3 wrong tries lock the window's web side (AP down).
- Token in a custom header (not cookie, not query): a cross-site page cannot set it without a CORS preflight, which we never answer, so
  **CSRF is closed structurally**; additionally copy the GPS logger's Host/Origin check. GET status/log are unauthenticated but only on the AP.
- HTTPS: **not in v1.** ESP32-S3 can do TLS (esp_https_server, mbedtls, ~40-50 KB RAM extra, 2-4 s handshake) but the browser would show a
  self-signed warning, and the cert/private key would sit in the flash of every unit or be per-device generated (RNG/NVS cost). Security
  does not rest on the channel: image authenticity is the Ed25519 signature, so a sniffer or MITM on the AP can read logs/status and
  steal the token (hence the token is short-lived and single-session), but cannot make an unsigned image run. WPA2 already encrypts the link
  to a bystander. Limit honestly: log content is readable by whoever has the WiFi key; the log therefore must carry no bond keys, passkey or token.

**Reuse of `cn_ota` (the key requirement).** `cn_ota.c` is portable C with no IDF calls; BLE reaches it through `ota_glue` byte hooks into
`cn_ota_on_control` / `cn_ota_on_data` on the OTA task. Add `components/cn_ota_web` (or `main/ota_web.c`) with a thin adapter:
`PUT /api/ota/upload` (raw body, `Content-Type: application/octet-stream`, `Content-Length` required, not multipart: no parser, no
temp buffers). The handler reads the first 128 + 64 byte header+signature and calls the SAME BEGIN path (`cn_ota_on_control(BEGIN)` with the
env snapshot from `ota_glue_set_env`), then feeds the image in 2 KB chunks as CHUNK with CRC computed locally by the handler, then FINISH.
The OTA task, not the HTTP task, owns the flash writer (`esp_ota_*` via the existing glue), the hash, `cn_ota_interlock_*`, the 12.0 V floor (2026-12-04; the 30 s bus quiet rule is gone), anti-rollback floor, staging into the inactive slot, fw-info/TX_BUILT check, key table, board id, mock refusal, self-test.
Same refusal codes. `link_ok` for BLE becomes `transport_ok` = (bonded encrypted link) OR (web: window open + token valid + the one allowed
station); it is the only new input and `scripts/check_ota.sh` gets a rule that no flash write is reachable except through `cn_ota`.
The page never calls `Update.*` / `esp_ota_*` itself. Unsigned image: header magic/signature fails in BEGIN, before any erase.
One session at a time across both transports (BEGIN while one exists: 0x0106); a BLE session and a web upload exclude each other.
Mid-HTTP interlock: the handler checks `cn_ota_session_active` after every chunk; on abort it replies 409 with the code and drains/closes.

**Limits.** Body <= slot (1 MB = `CN_OTA_SLOT_SIZE`) + 192 B; larger Content-Length refused with 413 before reading. Idle 60 s and total 10 min as BLE
(a 1 MB upload at AP rates of ~300-500 KB/s takes seconds; the BLE limits are generous). Max 1 HTTP connection upload, HTTP task stack and
buffer 2-4 KB, no keep-alive reuse, socket timeout 10 s.

**Coexistence and RAM.** ESP32-S3 shares one 2.4 GHz radio between WiFi and BLE; NimBLE advertising and a WiFi AP coexist via the software
coexistence, with reduced throughput and occasional BLE latency, fine for a 3-minute update. WiFi + lwIP + httpd cost roughly 60-90 KB heap
internal (not measured, S3 has 512 KB SRAM and the app is ~0.5 MB flash); NimBLE with 1 connection is already up. Mitigation: while the
web window is on, BLE keeps only the bonded link (no pairing window), and the WiFi stack is created at window open and fully torn down
(`esp_wifi_deinit`) on close; check free heap >= 100 KB before starting, else refuse with "low memory". Image size grows by ~150-250 KB
(WiFi/lwIP/httpd): must still fit the 1 MB slot (current ~0.53 MB mock): check, and watch `CONFIG_ESP_WIFI_*` buffer counts (static RX 6, dynamic 8).

**Bus active / ignition mid-upload.** The existing `cn_ota_tick` + `cn_ota_window_close_reason` abort the session, close the window, polling stays off,
nothing is activated (the image is only written to the inactive slot, `esp_ota_set_boot_partition` is called only in FINISH). The web side
then reports the code over the still-up AP for 5 s grace, and the AP stops. The core wakes the car-side path as it always does; WiFi is
shut down so no RF load stays on a car that woke. FINISH/REBOOT interlocks (gate closed, not polling, V12 >= 12.0 V; 2026-12-04, was core asleep + 30 s quiet) apply identically. **Rollback**: unchanged,
the new image boots PENDING_VERIFY, self-test (60-180 s, BLE up required, zero TX refused) confirms or the bootloader/esp_timer rolls back. Self-test
is not weakened: a web-flashed image must still bring BLE up, and WiFi is off after the update because the window closed at reboot.

## 3. Threat model (10 lines)

1. Open/weak WiFi: AP is WPA2 with a per-device key; the window is minutes long and needs a local act or the bonded phone. 2. Anyone who joins
can read status/logs but cannot flash without the window token. 3. Malicious upload: unsigned/foreign image refused at BEGIN, before erase;
signature, key slot, board id, version floor, TX_BUILT, mock refusal as BLE. 4. Replay of an old signed image: anti-rollback floor + running version.
5. Drive-by website (CSRF): custom token header + no CORS preflight answer + Origin/Host check; AP is a private network, no DNS rebinding
surface (Host must be 192.168.4.1). 6. Token theft by a sniffer on the AP: needs the WPA2 key; token single-use per window, 3-try lockout. 7. DoS
(fill slot, hold the session): bounded by 10 min / 60 s idle, one station, one session; worst case an aborted update. 8. Sniffed logs: no secrets
in the ring; WPA2 protects bystanders. 9. Safety: no CAN path from the web side, TX stays unbuilt and unsigned images cannot declare it; WiFi
never starts with car awake. 10. Out of scope (as OTA_DESIGN.md section 1): stolen owner key, physical access, signed-but-bad firmware, no secure boot.

## 4. Work plan

| # | Work | Files |
|---|---|---|
| 1 | Web transport: `ota_web.c` (httpd handlers, token, window/AP lifecycle), HTTP-to-`cn_ota` adapter, `transport_ok` input | `main/ota_web.c/.h` (new), `main/ota_glue.c/.h` (accept a second byte-source, session exclusion), `main/CMakeLists.txt` |
| 2 | Portable pure parts: token compare/lockout, upload framing (header/sig/chunks/CRC, size limits, 413), error-code map, status JSON | `components/cn_ota/include/cn_ota_web.h`, `src/cn_ota_web.c` (no IDF calls) |
| 3 | Log ring: ESP_LOG tee into 8 KB RAM ring + `cn_dlog` print to buffer | `main/weblog.c` (new), `components/hal_esp32s3` hook |
| 4 | HTML page + status/log/OTA JSON, CSP | `main/web_ui_html.h` (embedded) |
| 5 | Window gesture / BLE `WIFI_ON` opcode, heap check, AP stop on window close | `components/ble_gatt` (opcode), `main/main.c`, `components/cn_ota` |
| 6 | sdkconfig: WiFi, lwIP, httpd, coex; size check vs 1 MB slot; RAM report | `sdkconfig.defaults`, `partitions.csv` (only if too big) |
| 7 | Repo checks: no `esp_ota_*`/`Update` outside the glue, web handler calls only the `cn_ota` entry points, no `twai_*` reachable; add mutation tests | `scripts/check_ota.sh`, `scripts/selftest_ota_checks.sh` |
| 8 | Docs: OTA_PROTOCOL.md (web transport), BENCH_CHECKLIST.md, README | md files |

**Host tests** (run today on this PC: WSL distro `cyp-test` has gcc 14.2, python3, make, nm, openssl, so `make test`, `scripts/test_ota.sh`,
`check_ota.sh` and `ota_sign.py` all work; the Windows side has no gcc): unit tests for `cn_ota_web.c` (framing, header/sig first, size and
Content-Length limits, truncated body, wrong CRC, token compare, 3-try lockout, window closes mid-upload, bus active mid-upload, FINISH
refusal codes identical to BLE via a shared table, unsigned image never reaches the flash fake), a fake-flash end-to-end test driving the same
`test/ota` harness through the web adapter, mutation round for the new checks, and `curl`-driven tests of the pure state machine via a tiny
host stub. **Hardware only**: SoftAP bring-up, WPA2 join from a real phone, coexistence with NimBLE, heap and image size, throughput, current draw
with WiFi on, AP teardown, real mid-upload ignition-on abort, watchdog/rollback of a web-flashed image, Android "no internet" behaviour, cert/browser
behaviour, the log ring across a real brown-out.

## 5. Open questions for the owner

1. **WiFi mode?** Recommend own WPA2 SoftAP only (no home-WiFi STA) in v1.
2. **How does the phone prove itself to the web side?** Recommend: window opened by the existing gesture and the token delivered over the bonded BLE link (new `WIFI_ON` opcode), not a typed code; WiFi never starts without the bonded phone or a physical button hold.
3. **HTTPS?** Recommend no in v1 (signature carries the trust; WPA2 + token cover the rest); revisit if the log ever carries secrets.
4. **Are logs readable by anyone on the AP?** Recommend yes after joining the AP (WPA2 key), read-only, and scrubbed of keys/passkey/token; upload and "close window" need the token.
5. **Window length and radio energy?** Recommend WiFi window <= 10 min inside the existing 15 min OTA window, closed at once on session end, only with V12 >= 12.0 V (2026-12-04, was 12.2 V) and a hard stop if V12 drops below 12.0 V.

## 6. Implementation status (2026-11-30)

Implemented with the owner's recommendations (own WPA2 SoftAP only, token handed over the bonded BLE link, no HTTPS in v1, read-only
scrubbed logs, window <= 10 min, deliberate opening, closes when the adapter transmits (gate open / polling); 2026-12-04, was bus active / car awake / V12 >= 13 V) and two additions: a switchable
debug log page and the same car values as the Android app. Where the implementation differs from the text above:

- **AP passphrase and token are both random per window** and travel only over the bonded BLE link (opcode `WIFI_ON`, notification `0x86`,
  OTA_PROTOCOL.md CONTRACT v4 section 5.6); there is no label key and no gesture-only WiFi start (the button-hold variant is not built).
- **Everything under `/api/` needs the token**, including status, values and log (the design said status / log were open to anyone on
  the AP). Only the static page (`/`, `/app.js`, `/app.css`) loads without it.
- **Upload body = header | signature | image** (the page moves the signature of the `.cnota` file to the front): a BEGIN needs header and
  signature together, and the signature is the LAST 64 bytes of the file, so a raw file stream cannot start the session.
- **Owner-accepted pin mode**: the OTA window never opens there (unchanged). The same boot gesture opens a read-only gate so WIFI_ON still
  works for status / values / log; an upload is then refused by the OTA core (`0x0101`). No OTA rule was weakened.
- The WiFi window also ends 5 s after an update session that the page opened ended (design question 5: "closed at once on session end").
- Files: `components/cn_web` (portable core, host-tested), `main/ota_web.c` (IDF glue), `main/ota_glue.c` (second byte source for the same
  `cn_ota`, under `CONFIG_CARNAV_WEB_UI`), `scripts/check_web.sh` (+ self test), `test/web/test_web.c`.
- Status: host-tested (portable core + upload through the real OTA core with a fake flash). The glue is compile-checked only. SoftAP,
  WPA2 join, coexistence, heap, image size, throughput and everything on the car: hardware-only, BENCH_CHECKLIST.md items 21..29.
- **Compiled with ESP-IDF 5.5.5** (scratch build dir, `build_idf` untouched): the whole firmware with `CONFIG_CARNAV_WEB_UI=y` compiles and links
  (xtensa gcc 14.2, no warning in the new files). Two integration facts found only by that build: (1) the WiFi PHY library exports a symbol
  `hal_init`, which collided with the project's `hal_init()` at link time; with the option on, `hal_esp32s3.h` renames the symbol (`#define hal_init
  cn_hal_init`, no behaviour change, nothing renamed with the option off); (2) component REQUIRES cannot use `CONFIG_*` in the early expansion,
  so `main/CMakeLists.txt` reads the option from the sdkconfig file. **Image size: 1 039 056 bytes of the 1 048 576 byte OTA slot (9.5 KB free)
  versus 547 088 bytes without the option; the design's 150..250 KB estimate was too low (about +492 KB).** It fits, with almost no margin.
  Never linked into a flashed image, never run.

## 7. Pin test page: REMOVED (2026-12-03)

The pin test / RX test of 2026-11-30 (Kconfig `CARNAV_PIN_TEST`, `CARNAV_PIN_CANDIDATES`, `CARNAV_PIN_BENCH`; `cn_pinscan.c`, `hal_pinscan.c`,
`hal_pinbench.c`, `pinscan_glue.c`, the page script, `test/web/test_pinscan.c`, `scripts/check_pinscan.sh` + its self test, `pin.defaults`) is gone:
the pins are verified (`CARNAV_PINS_VERIFIED`, 2026-12-02). The compile-time board pin gate stays (`board_pins_check.h`, `board_pins_sig.h`,
`scripts/check_pins.sh`). `tools/ota_sign.py` no longer looks for the bench symbol and no longer runs `check_pinscan.sh`; `check_tx_tokens.sh`
now preprocesses the web / main sources with the web options on instead of the pin files. The image sizes measured with the pin test are history.

## 8. Permanent web UI (2026-12-03, Kconfig `CARNAV_WEB_PERMANENT`, default y with `CARNAV_WEB_UI`, which is now default y)

Owner decisions of 2026-12-03 replace the BLE-triggered window for the car image (`car.defaults`). The windowed mode of sections 2..6 stays
available with `CARNAV_WEB_PERMANENT=n` (unchanged, still tested).

- **When the AP is up.** `cn_webwin_set_permanent` + `cn_webwin_tick` (portable, `components/cn_web/src/cn_web_core.c`). The AP `CarNav-XXXX` comes
  up at boot (power-on or CAN wake; after a timer wake of the voltage poll it waits for the car), stays up while the car is awake and for
  `CARNAV_WEB_PARK_HOLD_MIN` (default 300 min) after the car was last seen awake; then AP and HTTP server go down. The next wake (rising edge of
  "awake") brings them back. "Awake" (`cn_web_car_awake`) = the core's car-awake adapter state (it follows the silent-bus V12 rule,
  `CARNAV_SILENT_BUS_V12`), polling, the gate open, foreign traffic >= 2 frames/s, or a valid V12 >= 13.0 V. "Close WiFi" on the page turns it
  off until the next wake.
- **12 V low always wins.** A valid V12 >= 6 V and < 12.0 V (`CN_OTA_V12_ABORT_MV`, the core's undervoltage level) closes the AP at once and
  cancels the park hold; it comes back only at the next wake with V12 >= 12.0 V.
- **Deep sleep.** While the AP is wanted the web task sets `ota_glue_set_web_hold(true)`; `ota_glue_hold_awake()` (the single hold input of the
  core, set right before every `cn_fsm_tick`) then also returns true, so the core's quiet sleep (10 min, or 30 min with a BLE link, without
  traffic) and a requested sleep (BLE `REQUEST_ADAPTER_SLEEP`) are DEFERRED until the park hold ends or V12 drops; then the deferred sleep happens
  at once. The undervoltage sleep (V12 < 12.0 V for 60 s while asleep) is never held, so a weak battery puts the adapter to sleep exactly as before
  (and the AP is already down by then). Cost: the adapter stays awake with an idle SoftAP up to 5 h after every drive (not measured; roughly
  0.5 W from 12 V, about 0.2 Ah per park).
- **Open by default.** No passphrase stored = open AP. The WiFi page sets a WPA2 passphrase (8..63 printable ASCII) or clears it (empty = open):
  `POST /api/wifi/psk` with the passphrase as the body, validated by `cn_web_psk_valid`, stored in NVS (namespace `cn_web`, key `psk`); the AP
  restarts 1.5 s later. The page shows only "open" / "protected" (`/api/status` `web.ap`), never the passphrase; it is a registered secret of the
  log scrubber (which still blanks `password=` / `psk=` values). One station at a time (unchanged).
- **No token, no window.** `cn_web_authorize` keeps the Host / Origin / Referer checks (DNS rebinding, cross-site requests) and the "AP on" rule
  and skips the token: no lockout, no 10 min limit. BLE `WIFI_ON` (0x06) is answered with RESP error **0x0161** (`CN_WEB_ERR_PERMANENT`), no
  credentials notification, nothing changes (OTA_PROTOCOL.md 5.6).
- **Firmware upload: raw image.** `POST /update`, body = the application image (`build_car/carnav_adapter.bin`), Content-Type
  `application/octet-stream`. The page also takes a signed `.cnota` package and cuts it in the browser to its image (layout header 128 | image |
  signature 64, `image_len` from header bytes 20..23); the signature is NOT checked (owner choice). Gate (`cn_web_raw_update_check`, before a byte
  is read): Host / Origin, AP on, 4096 B <= size <= one slot, and the adapter must not transmit: `cn_ota_interlock_commit` (gate closed, not polling, V12 >= 12.0 V with a car; 2026-12-04, was core asleep, bus quiet >= 30 s,
  nothing awake, V12 < 13.0 V, V12 >= 12.2 V); otherwise **409** with the reason. The first byte must be 0xE9. Every received block
  re-checks `cn_ota_interlock_session` (gate open / polling or V12 < 12.0 V: abort, the slot is discarded; 2026-12-04, was also car wakes, bus active, V12 >= 13 V); the boot switch and the
  restart re-check the commit rules. Flash only through `ota_glue_web_raw_*` = the cn_ota flash writer (never the running slot, `esp_ota_end`
  validates the image, `fl_activate` stays the only `esp_ota_set_boot_partition`), refused while a cn_ota session exists and vice versa. The new image
  boots PENDING_VERIFY: its self-test confirms it or the bootloader rolls back (unchanged). If the car woke between the write and the restart, the
  adapter resets into the new image at its next sleep entry (`ota_glue_reset_instead_of_sleep`). No anti-rollback floor check on this path (an older
  image can be put back); the floor is still raised by the self-test of a confirmed image. The signed `PUT /api/ota/upload` route still exists (it
  needs the cn_ota window).
- **Dashboard.** The values page is now a dashboard like the app's `VehicleScreen.kt`: the same tile rows (charge displayed / real, HV power, battery
  temperature min / max, cell voltage min / max / delta, 12 V and its charge estimate, speed, outside temperature, odometer, range, charging state
  and power), big value + unit, a tile greyed (opacity 0.4) when any part is not fresh, with the age of the oldest stale part, "no data" when the bus
  is not read, a MOCK banner, a connection line (bus link, car state, AP mode, park hold left, adapter 12 V) and the rest of the catalogue as small
  tiles. **Not on the web page: per-cell voltages and the DTC read.** Both need a CAN request through `cn_poller` (`cn_poller_cells_start` /
  `cn_poller_dtc_start`), started today only for the bonded BLE link inside the owner task; serving them over HTTP would add a new trigger of a CAN
  request (from an open network), which INV-4 excludes. The cell min / max / delta tile comes from the regular poll.
- **Debug log.** Unchanged and working without the token: level + categories, RAM only, quiet after every boot and whenever the AP goes down.
- **Checks.** `scripts/check_web.sh` WEB-7 (+ self test, 54 mutations): `CN_WEB_PERMANENT` only from its option; the open AP only on an empty
  passphrase inside the permanent glue (the windowed glue stays WPA2 only); V12 low before anything turns the AP on; the park hold bounded; the raw
  update gated before the body, per block and before the boot switch; NVS only in `psk_load` / `psk_store`. The INV-4 checks are unchanged in
  meaning (no new CAN TX path; `check_tx_tokens.sh` now also preprocesses main / web sources with the web options on).
- **Tests** (`test/web/test_web.c`): `web_perm_park_hold`, `web_perm_wake_sources`, `web_perm_v12_low`, `web_perm_psk_valid`,
  `web_perm_raw_interlock`, `web_perm_dispatch`, `web_perm_raw_update_check`, `web_perm_status_json`. The glue (`main/ota_web.c`, the raw path in
  `main/ota_glue.c`) is compile-checked only; SoftAP open / WPA2 join, NVS, the restart and everything on the car are hardware items.
- **Build** (README_BUILD.md): `"-DSDKCONFIG_DEFAULTS=sdkconfig.defaults;sdkconfig.defaults.web;car.defaults"`, one `reconfigure`, then `build`.
  Measured 2026-12-03 (ESP-IDF 5.5.5, `build_car`): **`carnav_adapter.bin` = 960 528 bytes of the 1 048 576 byte OTA slot, 88 048 bytes (86.0 KB, 8 %) free; the windowed variant (`CARNAV_WEB_PERMANENT=n`, same defaults otherwise) is 957 184 bytes and compiles cleanly too**; no compiler warning in the changed files (the only warning is the known NimBLE `ble_store_nvs.c` array-bounds one).

## Addendum 2026-12-03: release bonding from the page

`POST /api/bond/release` with the body `release` (permanent mode only) makes the adapter forget its BLE bond and open the pairing window for 10 minutes,
exactly like the Control opcode 0x23 (OTA_PROTOCOL.md). It is refused with `409` while the access point is open: an open network would let anyone nearby take
the adapter over, so the owner first sets a WPA2 passphrase on the page. The usual Host / Origin / Referer checks apply, a missing or wrong body is `400`,
a GET is `405`. The glue reaches BLE only through the hook `ota_web_set_release_hook` (main.c sets `ble_gatt_release_bond`).

## Bench image (CARNAV_BENCH_USB_POWER, never for a car)

With USB power only the 12 V sense input reads about 0 V and the safety core puts the adapter to sleep about 250 ms after boot (by design; a sleeping chip
drops USB, Wi-Fi and BLE). `bench.defaults` (`CONFIG_CARNAV_BENCH_USB_POWER=y`) makes the HAL report 12.6 V when the reading is below 6 V so the adapter stays
awake on the table. The image carries the marker `BENCH-USB-POWER-V12`; `tools/ota_sign.py` refuses to sign it. Build: the car defaults plus `bench.defaults`
(`-B build_bench`).
