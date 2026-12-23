# OTA firmware update: design and rationale (2026-11-19, revised after the adversarial review of the same day)

Wire protocol and package layout: `OTA_PROTOCOL.md` (CONTRACT v3). This file says WHY. Nothing here has run on hardware.

**Review 2026-11-19 (second pass) and what changed** (details in the sections named):
- M1 weak public keys accepted (all-zero / identity / small order / non-canonical let a forged S = 0 signature verify): the
  verifier now refuses them, the key-table check decodes every key, the PC tool checks keys (sections 2, 3).
- M2 FINISH / REBOOT not interlocked: both now run the session interlocks; a REBOOT is re-checked when it executes (section 6).
- M3 self-test confirmed an image whose BLE never came up: it now needs the host synced and advertising / a secure link, 60 s
  minimum, 180 s deadline (section 5).
- M4 `CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP` defeats the rollback on deep-sleep wakes: the firmware resets instead of
  sleeping while an image is on trial or activated (section 5).
- M5 the TX guard of a signed image is self-declared: `ota_sign.py sign` now has a release gate (ELF bound to the image, nm,
  repository checks, refuse on failure or skip), the checks also look at preprocessed code; section 7 says honestly what that
  does and does not prove.
- M6 `chunk_max` ignored the MTU (section 6 / CONTRACT v3); L1 V12 blind spot; L2 undetected check mutations; L3 rollback
  without the TXD-recessive reset; L4 documentation mismatches; L5 stale `dist/` image.

**Second review (same day) and what changed (CONTRACT v3.1 notes):**
- M1 the 11.8 V floor sat below the safety core's undervoltage level (12.0 V: 60 s sleep while asleep, and boot rule T3 puts
  a quiet boot below 12.0 V to sleep at once, which a pending image turns into a rollback). Decision: raise the OTA floor
  (BEGIN / FINISH / REBOOT) to **12.2 V** and abort a session below 12.0 V; the alternative "suppress the core's
  undervoltage sleep while an image is pending" was not taken because it weakens a battery-protection rule of the safety
  core for an update feature. `main.c` asserts at compile time that the floor is >= the core level + 200 mV.
  (2026-12-04: floor lowered to 12.0 V = the core level, +200 mV no longer required; see section 6.)
- M2 the core deep-slept during a PAUSED session after 10 min of quiet uptime: new owner-task input
  `cn_fsm_set_hold_awake()` defers the quiet and requested sleep of LISTEN_ONLY_ASLEEP (not the undervoltage sleep) while a
  session exists; bounded by the 10 min session limit.
- M3 the release gate bound .bin and ELF only through `app_elf_sha256`, and the checks ran on the working tree: now the .bin
  must be byte-identical to `esptool elf2image` of the ELF with the project's parameters, and the IDF build writes a source
  manifest (`tools/source_manifest.py`, post-build) that must belong to the ELF and match the tree at signing time.
- L1 header-borne tokens; L2 REBOOT reset hook ran in the OTA task (now posted to the owner task); L3 queue depth 49 (full
  window at MTU 196); L4 cumulative advertising time and a structural OTA-service check in the self-test; L5 more crypto
  vectors (RFC 8032 tests 2, 3, SHA(abc); 188 OpenSSL keys; all non-canonical / small-y encodings).

**Third review (2026-11-20) and what changed (CONTRACT v3.2 notes in `OTA_PROTOCOL.md`):**
- M1 `check_elf_tx.sh` passed vacuously under WSL (the Windows `nm.exe` ends lines with CR LF and the `$`-anchored grep never matched):
  CRs are stripped before matching (also in the other scripts that parse `nm`), and `selftest_checks.sh` / `test_ota.sh` feed CR LF
  nm output with a forbidden symbol and require a failure.
- M2 an indented `#undef` / `#define HAL_REAL_TX_BUILT 1` after the fw-info record passed every release-gate check: now a final
  `_Static_assert(HAL_REAL_TX_BUILT == 0)` ends `hal_esp32s3.c` (it must be the last code, checked by `check_hal_tx.sh`), any other
  directive / `-D` mentioning the macro is refused, the run-time refusal also follows the fw-info record's TX_BUILT bit
  (`h_tx_disabled`), `check_ota.sh` host-compiles the hardware layer (so the assert fires inside the gate), and the gate runs
  `test_glue.sh`.
- M3 the task watchdog did not reset the chip: `CONFIG_ESP_TASK_WDT_PANIC=y` (+ panic reboot), an independent `esp_timer` rolls a
  PENDING_VERIFY image back 10 s after the self-test deadline even if the owner task hangs, and the hold-awake of a session is
  bounded (OTA task heartbeat, session limit). Section 5.
- L1 FINISH / REBOOT now also need the core asleep and 30 s of bus silence (decision in section 6; removed again 2026-12-04); L3 gesture wording (section 6);
  L4 sleep requests during the trial are deferred (section 5); L5 mock / real images are refused on the device (`0x0116`) and the
  tool refuses to sign a mock image with a production key (section 7); L6 `test_ota.sh` fails without nm / python3 (`CN_ALLOW_SKIP=1`
  allows a skip); L7 the source manifest covers the generated sdkconfig and the check scripts (section 7); L8 queued BEGIN holds the
  core awake before the OTA task has processed it (section 5).

**Rule: never update in a moving vehicle.** The firmware enforces it (section 6), but the rule stands on its own: update on the
bench, or in a parked car with the ignition off, doors locked or not, and nobody driving.

## 1. Threat model

What OTA protects against:
- **A foreign image.** Only packages signed by the owner's Ed25519 private key are accepted. The private key never enters the
  repository, the phone app or the adapter. An attacker with the phone, the app, a sniffed BLE session or the repository cannot
  produce an accepted image.
- **A modified or truncated image.** SHA-256 of all bytes (signed through the header) before activation; per-chunk CRC-32 for
  early retransmission; ESP-IDF image validation in `esp_ota_end`.
- **A downgrade** to an older, possibly vulnerable, signed image: `fw_version` must exceed both the running version and the
  NVS floor; the floor is raised only after the new image proved healthy.
- **An image that DECLARES it can transmit on CAN.** A header with `tx_enabled`, or an image whose own fw-info record says
  `TX_BUILT`, is refused. Enabling the CAN transmit stays a deliberate USB-cable flash (PIN_VERIFICATION.md). Note the limit
  (section 7): both flags are written by the build itself; the device cannot inspect the code of a signed image. What keeps a
  transmitting image out of the air path is that the owner only signs images that passed the release gate of `ota_sign.py`.
- **Updating at the wrong time.** OTA is off by default and needs a local physical gesture, the bonded encrypted link, a
  non-transmitting adapter (gate closed, not polling) and V12 >= 12.0 V (section 6; changed 2026-12-04, was quiet bus, core asleep, V12 below the DC/DC level).
- **A bricked adapter.** Write to the inactive slot only, two slots + factory, bootloader rollback, self-test before
  confirmation, power loss at every step leaves a bootable image (section 5, tested against a bootloader model).

What it does NOT protect against:
- **Theft or misuse of the owner's private key** (or the owner signing a bad image). Mitigation: key on an offline medium, key
  rotation (section 3); a signed but broken image is still caught by the self-test / rollback only if it fails the self-test.
- **Physical access to the board.** No Secure Boot V2 and no flash encryption: anyone with a USB cable or a SPI programmer can
  flash anything and read NVS (bond keys, passkey). This is the existing state of the project and is unchanged; OTA does not
  make it worse because the cable path already allows everything. Enabling Secure Boot / flash encryption is an owner decision
  (eFuses are irreversible) and a bench item.
- **The bootloader and the partition table.** They are never updated over the air; a bug there needs the cable.
- **Just Works pairing.** In the default `JUST_WORKS` mode an attacker present during the first pairing window can become the
  bond. That attacker still cannot produce a signed image, so OTA authenticity does not depend on the BLE pairing method; the
  link security only limits who can START a transfer (denial of service, wear). PASSKEY mode is recommended (README).
- **Denial of service** by a bonded phone (aborting, refilling the slot): bounded by the window, timeouts and the queue.
- **Bugs in the signed firmware itself** (logic that passes the self-test). Bench testing remains the defence.
- **Signed code that hides a transmit path.** A signature authenticates the owner, not the behaviour. The release gate and the
  repository checks are lint-level guards against ACCIDENTS (a re-enabled call, a TX build signed by mistake, a stale image)
  and against the simple evasions the review tried (token pasting, raw register stores, vtable slots in the OTA code); they are
  not a proof against a deliberately obfuscated transmit path in code the owner chooses to sign.

## 2. Authenticity: Ed25519 over a signed header

Decision: **Ed25519 (RFC 8032, pure)**, detached 64-byte signature over the 128-byte header; the header carries the image SHA-256.

Why:
- Small, deterministic, no RNG needed to sign, no parameter choices, no malleable encodings once S < L is enforced (done).
- **Strict decoding (review M1).** TweetNaCl-style verification is cofactorless and accepts any 32 bytes that decode as a point.
  With a public key of small order (all-zero, the identity `01 00..`, the order-2 point `ec ff..7f`, the order-4 / order-8
  points, or a non-canonical encoding such as `ed ff..7f` / `ee ff..7f`) a signature with a small-order R and S = 0 verifies
  for a large fraction of messages (the reviewer forged 128-byte headers within 512 tries). `cn_ed25519_verify` now refuses:
  S >= L; A or R with y >= p; x = 0 with the sign bit set; any A with [8]A = identity (all 8 torsion points, every encoding);
  R equal to one of the 8 canonical small-order encodings. `cn_ed25519_pubkey_ok` exposes the A rules for the key-table check.
  OpenSSL-made signatures over 40 random keys and the RFC vector still verify (`ota_crypto_xcheck_vectors`).
- The verification code is small portable C with no allocation (`components/cn_ota/src/cn_ed25519.c`, about 400 lines with
  SHA-512 in `cn_sha2.c`). It follows **TweetNaCl** (public domain, Bernstein, Janssen, Lange, Schwabe et al.); licence note at
  the top of the file. It was re-implemented for this project in TweetNaCl's structure (verify only), with the curve constants
  regenerated from their definitions, UB-free shifts (UBSan clean), `-Wconversion` casts, and the RFC 8032 `S < L` check
  that TweetNaCl omits. No network download was used.
- The PC tool needs no third-party package: `tools/ota_sign.py` contains the RFC 8032 reference algorithm (pure Python,
  standard library only). Three independent implementations agree in the tests: the Python reference, the C verifier and
  OpenSSL 3 (`scripts/test_ota.sh`), plus the RFC 8032 test vector 1 in both.
- ECDSA P-256 was the alternative: it needs a good random nonce when signing (or RFC 6979), DER handling, and a larger
  verifier; mbedtls from ESP-IDF is not available to the host tests without vendoring it. Secure Boot V2 (RSA/ECDSA in the
  ROM) burns eFuses irreversibly and covers only the cable path for us; it is complementary, not a replacement (section 1).
- Signing the header (not the whole image) lets the device verify the signature in BEGIN, **before any flash is erased or
  written**, and stream the image through SHA-256 without buffering it. The package file layout is header | image | signature
  as requested; the phone sends header + signature together in BEGIN.

Verification cost: one Ed25519 verification per BEGIN (plus three point doublings for the small-order check). NOT MEASURED on
the S3: the TweetNaCl-style 16-limb arithmetic is slow; the reviewer's estimate is 0.1 to 0.5 s at 240 MHz, earlier text in
this file said "a few tens of ms" without a measurement. The phone allows 10 s for the BEGIN RESP. Measure it on the bench
(BENCH_CHECKLIST.md 9.4) and correct this paragraph.

## 3. Keys, key ids and rotation (key ceremony)

- The production key table is `components/cn_ota/src/cn_ota_keys.c`: **two slots** `{ key_id, public_key[32] }`. Today both are
  EMPTY (id 0): every BEGIN is refused with `0x0107` until the owner provisions a key. That is deliberate: no key is invented.
- Key ids are 1..239. Ids 0xF0..0xFF are reserved for the **public test keys** (deterministic, published in
  `test/ota/vectors/testkeys.hex`), used by the host tests only. `scripts/check_ota.sh` (rule OTA-4, run by `make test` and by
  the release gate of `ota_sign.py sign`; it does not run inside `idf.py build`) fails if a test key id or test key bytes appear
  in the production table, if an empty slot holds key bytes, if two slots share an id, or if a used slot holds a key that is
  all-zero, of small order or does not decode canonically (host helper `scripts/ota_keycheck.c` built from the tree's own
  verifier). `ota_sign.py keygen`, `pubkey` and `sign` apply the same key rule (`checkpub` checks a pasted key).
- The header's `key_id` selects the slot; an unknown id is refused (`0x0118`) before the signature is computed.

Key ceremony (owner's PC, once; WSL or any Python 3.8+):
```
mkdir -p ~/carnav-keys && chmod 700 ~/carnav-keys          # OUTSIDE the repository (the tool refuses a path inside it)
python3 tools/ota_sign.py keygen --key-id 1 --out ~/carnav-keys/carnav_ota_key1.txt
#   prints the public key and the line   C slot : { 0x01, { 0x.., ... } }
# paste that line over "/* slot 0 */ { 0x00, { 0 } }," in components/cn_ota/src/cn_ota_keys.c, then:
wsl.exe -e sh -c "cd /mnt/c/dev/my/carnav-adapter-fw && make test"
# copy ~/carnav-keys/carnav_ota_key1.txt to two offline media (USB stick in a drawer, paper print of the seed line)
```
The key file is a text file (`seed=` hex). Anyone holding it can sign firmware for the adapter: keep it offline, never in the
repository, never in a cloud folder, never on the phone.

Signing a release (after `idf.py build`; in WSL / Linux: the release gate runs `sh` scripts and `gcc`):
```
python3 tools/ota_sign.py sign --key ~/carnav-keys/carnav_ota_key1.txt --image build_idf/carnav_adapter.bin \
    --elf build_idf/carnav_adapter.elf --out carnav_0.3.0.cnota      # --nm <xtensa nm> if it is not at the default path
python3 tools/ota_sign.py verify --key ~/carnav-keys/carnav_ota_key1.txt carnav_0.3.0.cnota
python3 tools/ota_sign.py inspect carnav_0.3.0.cnota
```
The tool takes board, version, version string, mock and TX flags from the image's fw-info record (section 7) and refuses a
TX-enabled image. Before it signs, the release gate (review M5) requires: the file is an ESP-IDF app image whose
`esp_app_desc_t.app_elf_sha256` equals the SHA-256 of the given ELF (so the checked ELF is the signed image); `nm` of that ELF
shows no `twai_node_transmit` / `twai_transmit*`; and `scripts/check_hal_tx.sh`, `check_tx_callers.sh`, `check_tx_tokens.sh`,
`check_ota.sh` and `check_elf_tx.sh --strict` pass on the working tree. Any failure, and any check that reports a skip, refuses.
The repository checks look at the tree as it is now: sign right after building it, from the same tree.

Rotation (new key id 2): (1) keygen `--key-id 2`; (2) put it into the free slot 1, raise `CN_FW_VERSION_NUM`, build, sign with
key 1, update; (3) from now on sign with key 2; (4) a later firmware empties slot 0 (signed with key 2). A compromised key is
retired the same way, as long as the owner still controls one valid key; otherwise the cable is the recovery path. Ids are
never reused.

## 4. Integrity and anti-rollback

- SHA-256 (FIPS 180-4, `cn_sha2.c`) over the streamed image, compared at FINISH; then the fw-info check; then `esp_ota_end`
  (ESP-IDF image validation); only then `esp_ota_set_boot_partition`.
- Version rule: `fw_version > max(running version, NVS floor)`. The floor (`cn_ota`/`minv` in NVS) is raised to the running
  version **only after the self-test passed** (section 5), so an automatic rollback to the previous image still works.
- The running version is read from the image's own fw-info record (`hal_fw_info()`), not from a separate constant that could
  drift. `CN_FW_VERSION_NUM` lives in `components/hal_esp32s3/include/cn_fw_version.h` (2 = 0.2.0, the first OTA-capable image).
- Why not the eFuse secure-version counter (`CONFIG_BOOTLOADER_APP_ANTI_ROLLBACK`): irreversible, limited counter, and tied to
  Secure Boot. NVS is erasable with the cable (`idf.py erase-flash` also deletes the bond), which is acceptable because the
  cable path is trusted anyway (section 1). `scripts/check_ota.sh` refuses the eFuse option until the owner decides otherwise.
- NVS can also be erased by the firmware itself: `hal_init` erases the whole NVS partition on `ESP_ERR_NVS_NO_FREE_PAGES` /
  `ESP_ERR_NVS_NEW_VERSION_FOUND` (`hal_esp32s3.c`, nvs init), which loses the anti-rollback floor together with the bond and the
  counters (round-3 I2). A downgrade then needs a fresh pairing (physical access: window, bond) and a package signed by the owner's key
  with a version above the running image only; an older version is still refused, because the running image's own version is the other
  half of the rule. Accepted.

## 5. Atomicity, rollback and the self-test

Partition table (`partitions.csv`, 4 MB flash unchanged): nvs 0x9000/24 KB (unchanged: bonds and counters survive), otadata
0xF000/8 KB, phy_init, factory 0x20000/1 MB, ota_0 0x120000/1 MB, ota_1 0x220000/1 MB, 0.9 MB free. The mock image is about
0.53 MB.

- The OTA writes only `esp_ota_get_next_update_partition()`, and `fl_begin` refuses it if it is the running partition.
- `CONFIG_BOOTLOADER_APP_ROLLBACK_ENABLE=y`: after `esp_ota_set_boot_partition` the new image boots `PENDING_VERIFY`. A reset
  that goes through the bootloader's normal path (watchdog, brown-out, panic, power loss, software reset) before it confirms
  itself makes the bootloader mark it ABORTED and boot the previous image.
- **Deep sleep is NOT such a reset (review M4, checked in the ESP-IDF 5.5.5 sources).** `sdkconfig.defaults` sets
  `CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP=y` (HIGH-1: a quiet, fast timer-wake boot every 10 s for the 12 V poll; the
  option skips the image hash check, which would cost about the whole app's SHA-256 on every wake). With it,
  `bootloader_start.c` calls `bootloader_utility_load_boot_image_from_deep_sleep()` first: on reset reason DEEP_SLEEP it boots
  the partition stored in RTC memory by the last full boot (`bootloader_common_get_rtc_retain_mem_partition`) and never runs
  `select_partition_number()`, i.e. never turns PENDING_VERIFY into ABORTED and never starts a newly activated slot. The old
  text "any reset incl. deep sleep rolls back" was wrong. Decision (keeps the fast-wake current budget and the deep-sleep
  safety design untouched): **the firmware never enters deep sleep while an image is on trial or activated in this boot.**
  `main.c` `real_sleep` (the only deep-sleep entry of the running image; the timer-wake fast path only runs after a deep-sleep
  entry) asks `ota_glue_reset_instead_of_sleep()` and, if true, calls the hardware layer's reset hook instead: TWAI node
  deleted, standby asserted, TXD driven recessive and pad-held, `esp_restart()`. The bootloader then runs the full selection:
  an activated image starts as PENDING_VERIFY; an image on trial is rolled back. The core only asks for sleep when the car is
  asleep (or the 12 V is too low), so the reset happens on a quiet bus. Consequences: a READY image whose REBOOT was refused
  starts at the latest when the car lets the adapter sleep; an image whose trial is cut short by a sleep request (e.g. a
  latched undervoltage guard right after the REBOOT) is rolled back and the update must be repeated (safe direction). The mock
  build never deep-sleeps (it restarts), so it behaves the same. Alternative not taken: disabling the option (every 10 s wake
  would validate the 0.5 MB image: more sleep current; and a pending image would still deep-sleep once from its own fast path).
  Owner decision recorded in section 10; bench step BENCH_CHECKLIST.md 9.11.
  **Round 3 (L4): requested / quiet sleep is deferred, not turned into a rollback, while the image is on trial.** The first
  design reset instead of every sleep entry of a pending image, so a REQUEST_ADAPTER_SLEEP right after the phone reconnected to the
  new image rolled a good update back. Now `ota_glue_hold_awake()` holds the core awake (the same input as the session hold) while
  the image is PENDING_VERIFY and uptime < 180 s + 10 s; the sleep request stays latched in the core and is executed after the
  self-test confirmed the image (the reset-instead-of-sleep rule then no longer applies); a car wake before that clears the
  latched request (round-4), the phone has to ask again. Bounded: at 190 s the image has been
  confirmed or rolled back. Not deferred: the undervoltage sleep (battery protection; it still ends a pending image by a reset, the
  safe direction) and the sleep entry of an image that was only activated (REBOOT refused), which keeps resetting.
- **Hung tasks (round 3, M3).** The ESP-IDF default of `CONFIG_ESP_TASK_WDT_PANIC` is n: a task-watchdog timeout only prints a
  message. A signed image whose owner task deadlocks would then never reach its 180 s self-test deadline, never roll back, never sleep.
  Two independent mechanisms now exist: (1) `CONFIG_ESP_TASK_WDT_PANIC=y` with `CONFIG_ESP_SYSTEM_PANIC_PRINT_REBOOT=y`: a task that
  does not feed the 5 s watchdog (owner task, OTA task, idle tasks) resets the chip, the bootloader rolls a pending image back;
  (2) an `esp_timer` (esp_timer task, independent of the owner and OTA tasks) armed at boot of a PENDING_VERIFY image fires at
  190 s (self-test deadline + 10 s), marks the image invalid, posts the HAL-hook restart and, because a hung owner task would
  never run it, restarts plainly 2 s later; it does nothing for an image that is confirmed or being confirmed. The second path
  also covers a task that keeps feeding the watchdog but never reaches the self-test. A plain restart does not hold TXD recessive
  by the hook, but the controller is listen-only and the transmit is not built, so the pin is not driven either way.
  A hung OTA task cannot keep the core awake for good: the session hold requires a fresh OTA-task heartbeat (15 s) and ends at the
  session limit + 30 s (`ota_glue_hold_awake`). Not covered by the host tests: the real watchdog reset and bootloader on the chip
  (bench: BENCH_CHECKLIST.md 9.17).
- **Boot-time ordering (round 3, I3).** `ota_glue_start` records "pending" and the restart hook, and arms the rollback timer, before it
  parses the fw-info record, so a (hypothetical) image without a parseable record is still rolled back by a failed self-test.
- **Self-test** (every boot; it confirms a pending image): `cn_ota_selftest_eval`. PASS needs at least **60 s** uptime
  (`CN_OTA_SELFTEST_MIN_MS`, was 10 s), at least 500 owner-task iterations (each feeds the task watchdog), `hal_init` ok and the
  safety core not in FAULT, **BLE really up** (review M3: `ble_gatt_health()`: the NimBLE host synced, i.e. `on_sync` ran and got
  an address, AND advertising has been running for >= 30 s or a secure bonded link was established since boot; the old input
  was "ble_gatt_start() returned OK", which only means the stack was initialised), **zero** transmit / NORMAL-mode requests
  refused by the hardware layer (`hal_tx_refused_count()`), and an image whose fw-info says it cannot transmit. FAIL, or no PASS
  by **180 s** (`CN_OTA_SELFTEST_DEADLINE_MS`, was 60 s), of a pending image calls `esp_ota_mark_app_invalid_rollback()` and then
  restarts through the hardware layer's reset hook (review L3: TXD recessive, as for every software reset; plain `esp_restart`
  only if no hook is set). PASS calls `esp_ota_mark_app_valid_cancel_rollback` and raises the NVS floor. While the image is on
  trial, poll profiles are refused. After an update the owner's bond exists, so the image advertises (accept list) and the
  phone usually reconnects within seconds.
- Power loss (modelled in `test/ota/sim_boot.c` after the ESP-IDF otadata layout: ota_seq, label, state, crc written in that
  order, crc over the sequence): during the image write the old otadata still selects the old image; during the otadata write
  a torn entry has a bad crc and is ignored; after it the new image boots pending and is either confirmed or rolled back; a
  torn confirmation leaves it pending, so the next boot rolls back (safe direction). The tests cut the power after n flash
  bytes for n over the whole update (every byte of the first and last 300 bytes, every chunk boundary, every 97th byte) and
  during the confirmation, and require a complete image to boot every time.
- The REBOOT command restarts through the active HAL's reset hook (real mode: TXD held recessive first, as for every
  software reset), and only when the interlocks pass (section 6).

## 6. Safety interlocks

**Change 2026-12-04 (user request; `cn_ota.h`, `cn_ota.c`):** the interlocks no longer use the "car running" 12 V upper limit (>= 13.0 V, `CN_OTA_V12_RUNNING_MV`) nor the "car asleep / bus quiet >= 30 s" requirement. Only an adapter that is itself transmitting blocks an update: `bus_active = gate_open || polling`. The 12 V floor for BEGIN / FINISH / REBOOT is `CN_OTA_V12_MIN_MV` = 12.0 V (the safety core's undervoltage level; was 12.2 V = +200 mV); the running-session abort floor stays 12.0 V. A car-awake adapter, foreign bus traffic and any 12 V level above the floor no longer matter; the window closes only when the adapter polls. Reason: on 2026-12-04 the ID.3's Li-ion 12 V (13..15 V awake, 12.06..12.7 V asleep, the adapter loses power when the car sleeps) made the old conditions almost never met together (refused at 13 V and above, refused at 12.3 V, accepted at 12.7 V but the restart refused). Unchanged: image hash, signature policy, anti-rollback, link-secure, window time, session limits, rollback after a failed self-test. Where the text and table below still mention the old rules (13 V, 12.2 V, core asleep, 30 s quiet, car awake, foreign frames), the rules of this note apply.

| Rule | Value / mechanism | Why |
|---|---|---|
| OFF by default | state DISABLED after every boot | no OTA attack surface in normal use |
| Local enable: no-button board (V300) | **two power-on resets in a row**: the stored power-on counter (NVS byte `pc`, the re-pair counter; three = re-pair, unchanged) reaches 2. It is cleared after 60 s of uptime and before any deep sleep, so the first boot must have been shorter than 60 s and without a deep sleep. **The unpowered time between the two plug-ins is not measured** (round-3 L3) | reuses the tested gesture pattern; needs physical access to the OBD plug. Honest limit: a car does not produce a power-on reset by itself, but one short plug-in (e.g. fitting the adapter) followed, days later, by a single plug-in also opens the window. The ESP32-S3 has no battery-backed clock, and a power-on reset wipes the RTC memory, so a timestamp cannot survive an unplug; code and docs now say the same. The window still needs the bonded secure link and an owner-signed package |
| Local enable: board with button | hold >= 3 s (opens the pairing window without a bond, the OTA window always) | same gesture as pairing |
| Window length | `CN_OTA_WINDOW_MS` = 15 min, RAM only | closes on reboot by construction |
| Window closes at once | gate open or polling (`bus_active`); since 2026-12-04 not car awake, foreign frames or V12 | only an adapter that transmits blocks the update |
| BEGIN needs | window, secure bonded link, gate closed, not polling, and (V12 >= **12.0 V** (`CN_OTA_V12_MIN_MV`; 2026-12-04, was 12.2 V, v3.1 11.8 V) or no car battery < 6 V / no reading before any car was seen); no longer core asleep, 30 s quiet, V12 < 13.0 V | the floor equals the safety core's undervoltage level (12.0 V) |
| Sleep during a session (v3.1, v3.2) | `cn_fsm_set_hold_awake(ota_glue_hold_awake())` set right before every `cn_fsm_tick`: quiet / requested deep sleep deferred while a session exists or a BEGIN is queued (bounded: the OTA task's heartbeat must be younger than 15 s, at most 10 min 30 s per session); undervoltage sleep unchanged, and the session itself aborts below 12.0 V | a PAUSED session must survive the documented 60 s resume window at any time in the 15 min window |
| During the session | same bus / car / V12 rules abort it (EVENT) and close the window; polling forced OFF, poll profiles refused; listen-only receive continues (needed to watch the bus) | the update never coexists with a transmitting adapter (2026-12-04: was "awake car") |
| FINISH (v3, v3.2) | `cn_ota_interlock_commit` (= `cn_ota_interlock_session` + the 12.0 V floor `CN_OTA_V12_MIN_MV`; 2026-12-04: no longer core asleep / 30 s quiet / 12.2 V) on the environment of the command, BEFORE the hash is finalised / the image validated / otadata switched; refused = RESP with the code, session kept (RECEIVING), the next tick applies the session rules | the reviewer activated an image with the car awake at 40 frames/s and 14.2 V because the tick had not run yet |
| REBOOT (v3, v3.2) | READY + window open (expiry counted) + `cn_ota_interlock_commit` (as FINISH); re-checked when the delayed restart executes (cancelled with EVENT) | no restart on command while the car is awake or running; a refused image starts at the next reset / sleep entry |
| V12 blind spot (v3) | after a CAN frame or a valid V12 >= 6 V was seen since boot (`cn_ota_env_t.car_seen`, latched in `main.c`), an invalid / < 6 V reading refuses BEGIN / FINISH / REBOOT and aborts a session (`0x0105`) | a broken divider or ADC must not disable the 12 V floor (2026-12-04: the "car running" upper limit is gone); bench without a car stays allowed |
| Chunk size (v3) | `chunk_max` = min(MTU - 3, 244) - 10 of the session's BEGIN connection; longer chunks NAK | the old fixed 234 was wrong below MTU 247 |
| One session | a different BEGIN while a session exists: `0x0106`; MAX_CONNECTIONS = 1 already | no interleaving |
| Timeouts | idle 60 s (also the resume limit), total 10 min | bounded exposure; 1 MB at 2 KB/s fits |
| Link | every OTA attribute needs the single bonded identity on an encrypted link (`link_ok`), like every CarNav attribute | only the owner's phone starts or feeds a session |

(Superseded 2026-12-04, see the change note above: only gate open / polling and the 12.0 V floor remain.) Decision on the 12 V sense vs bus activity: both were used. The bus-activity and safety-core-state rules are the primary
signal (they are what the core already trusts for "car awake"); V12 >= 13.0 V (DC/DC converter on) catches a running or
charging car whose bus the adapter might not see (e.g. gateway filtering). V12 below 6 V or unreadable means no car battery
(bench, USB power) and is allowed.

**Decision round 3 L1 (superseded 2026-12-04: FINISH / REBOOT no longer check "core asleep" / "30 s bus quiet"): FINISH / REBOOT did check "core asleep" and "30 s bus quiet".** The protocol text always said they do; the code
checked only "not active" (gate / polling / car awake / >= 2 frames/s). The safe direction is to check: the activation and the
restart then happen under the same observed state in which the session started. Costs: one condition, no extra state; a phone that
sends FINISH while a frame arrived in the last 30 s is answered `0x0103` and retries (the session is kept, the 10 min session limit is
the only bound). It does not cut a running session (the section 6 tick rules are unchanged, so a lone frame does not abort an update
that has already transferred 900 KB). Residual: if the core goes to FAULT mid-session the adapter still reports "not asleep", so
FINISH / REBOOT are refused until the session times out, the new image is not activated and the update is repeated later.

## 7. The fw-info record and the TX interlock

Every image contains exactly one 64-byte fw-info record (`hal_esp32s3.c`, `s_fw_info`): magic, board id, version, flags, version
string. Its `TX_BUILT` bit is `HAL_REAL_TX_BUILT`: re-enabling the transmit the documented way (PIN_VERIFICATION.md) marks the
image, `ota_sign.py` refuses to sign it, and the device refuses it at FINISH even if a header was forged to say otherwise
(the header is signed, so that needs the owner's key and a deliberate `--allow-tx-for-negative-test`). The OTA core holds the
magic inverted, so its own code is never a second match. **A TX-enabled build is installed by USB cable only.**

What is enforced where (review M5; the v2 text overstated it as "refused"):

| Claim | Enforced by | Strength |
|---|---|---|
| An image that says TX_BUILT / tx_enabled is never accepted over the air | device: header check (BEGIN) and fw-info check (FINISH) | hard, but the flag is self-declared by the build |
| The signed image is the ELF that was checked | `ota_sign.py sign`: SHA-256(ELF) == `app_elf_sha256`, AND (v3.1) the image is byte-identical to `esptool elf2image` of the ELF with the project's flash parameters | hard for the tool path (the owner could still sign by hand, or point `--esptool` at something else) |
| The checks ran on the source that was built | (v3.1; round 3 L7) the IDF build writes `source-manifest.txt` (SHA-256 of every firmware source / config file, of the generated `sdkconfig` the build used, of `scripts/`, `tools/` and `test/` (the gate's own checks and their stand-ins), + the ELF hash, `tools/source_manifest.py`); a stale sdkconfig (no rollback / no watchdog panic) or a check script edited after the build no longer matches, and `check_ota.sh` applies its OTA-5 rules to the effective sdkconfig too (`OTA_SDKCONFIG`, set by the gate); `sign` refuses if it belongs to another ELF or the tree changed since | accident guard: the manifest is not signed; an edit reverted before signing, or a forged manifest, is not detected |
| The ELF does not link the TWAI transmit API | `ota_sign.py sign` (nm) and `check_elf_tx.sh --strict` | public entry points only; the on-chip driver's internal transmit routine and `twai_hal_set_tx_buffer_and_transmit` are always linked (driver vtable / ISR), see the script header |
| No firmware source calls the transmit API, writes TWAI TX registers or raw TWAI addresses, even through macros | `check_hal_tx.sh` (text), `check_tx_tokens.sh` (preprocessed, whole firmware, mock + real config), `check_tx_callers.sh` (poisoned compile, now also of `main.c`, `ble_gatt.c`, `ota_glue.c` against the IDF stand-ins) | lint-level: run-time computed addresses, function-pointer arithmetic on the HAL table, or inline assembly are not detectable this way |
| The OTA code (core + glue) cannot reach the CAN side | `check_ota.sh` OTA-1: text and preprocessed tokens (no `hal_*`, `twai*`, `TWAI*`, gate / FSM / ISO-TP), no CAN header, nm of the core, nm allowlist of the glue object | strong for the OTA files; says nothing about other files of a signed image |
| All of the above ran before signing | the release gate refuses on any failure or skip | only if the owner signs with the tool, from the tree that was built |

The real CAN transmit stays commented out (`REAL-TX-DISABLED`, `HAL_REAL_TX_BUILT 0`), the pin gate and the real-mode refusal are
unchanged by the OTA work.

**Round 3 hardening of the same claims.** (M2) `HAL_REAL_TX_BUILT` cannot be redefined past the checks: exactly one directive that names
it (the canonical `#define ... 0`), no `-D`, a `_Static_assert(HAL_REAL_TX_BUILT == 0, ...)` as the very last code of
`hal_esp32s3.c` (compile-time, after any redefinition), `check_ota.sh` host-compiles the hardware layer (mock and real stand-in
config) so the assert is evaluated inside the gate, the gate also runs `test_glue.sh`, and `h_tx_disabled()` follows the fw-info
record's TX_BUILT bit as well as the macro (a record that says "no TX" can never go with a node that may transmit).
(M1) The ELF `nm` output is stripped of CRs before matching (a Windows `nm.exe` through WSL), in `check_elf_tx.sh` and every other
script that parses `nm`; the self tests feed CR LF output with a forbidden symbol. (L5) A mock image is refused by the device on a
real build (`0x0116`) and the reverse, and `ota_sign.py` refuses to sign a mock image with a production key (id < 0xF0); only the
public test keys may sign mock images. Limit: all of these remain lint-level guards against accidents, as section 9 says.

## 8. Implementation structure

| Part | File | Notes |
|---|---|---|
| Portable core | `components/cn_ota/` (`cn_ota.c/.h`, `cn_sha2.c/.h`, `cn_ed25519.c/.h`, `cn_ota_keys.c/.h`) | no ESP-IDF, FreeRTOS, NimBLE or CAN dependency; single owner (the OTA task) |
| ESP-IDF glue | `main/ota_glue.c/.h` | OTA task + queue, `esp_ota_*` flash writer, NVS floor, self-test step, BLE byte hooks |
| BLE glue | `components/ble_gatt/src/ble_gatt.c` | OTA service (Control / Data / Info), raw bytes to hooks, `link_ok` first, notifications; no link to the OTA core or the CAN side (INV-11 unchanged) |
| Wiring | `main/main.c` | environment snapshot, gesture, polling refusal, self-test inputs, REBOOT via the HAL reset hook |
| Identity | `components/hal_esp32s3/include/cn_fw_version.h`, `hal_fw_info()`, `hal_tx_refused_count()` | |
| Partitions | `partitions.csv`, `sdkconfig.defaults` | |
| PC tool | `tools/ota_sign.py` | keygen, pubkey, sign, verify, inspect, vector, selftest; stdlib only |

Data flow: BLE host task -> `ota_glue_ble_*` copies into a 49-entry queue (`OTA_Q_DEPTH`, a full 8 KB window at MTU 196 plus Control writes) -> OTA task (`cn_ota_on_control/on_data/tick`) ->
flash hooks. The owner task posts a plain `cn_ota_env_t` snapshot (states, bus quiet time, frame rate, V12); the OTA side never
calls the safety core.

## 9. Invariants checked by `make test` (`scripts/check_ota.sh`, `scripts/check_tx_tokens.sh`, self test `scripts/selftest_ota_checks.sh`)

(2026-11-30: the web UI transport has its own guards, `scripts/check_web.sh` + `scripts/selftest_web_checks.sh`, run by `scripts/test_web.sh`: no CAN path, flash only through cn_ota, window / token rules, quiet scrubbed log, everything behind `CARNAV_WEB_UI`; OTA_WEB_DESIGN.md section 6.)

These are lint-level guards: text and token rules, host compiles, symbol lists and a behavioural helper. They catch accidents
and the specific evasions the 2026-11-19 review tried (its mutations A, B, C, D, E, H, I, L, N, P all fail the checks now; the
self test proves each rule with a mutation); they are not a proof of the code. They run in `make test`, `make sanitize` and the
release gate of `ota_sign.py sign`, NOT inside `idf.py build`.


OTA-1 no CAN-side reference / header in the OTA code, no platform header in the core, nm of the host-built core shows only
memcpy/memset/memcmp; OTA-2 flash opened only after the signature check, `sig_ok` set once, activation only after `sig_ok`,
SHA-256, fw-info and image validation, one Ed25519 call whose result decides, `esp_ota_*` / raw flash writes only in
`ota_glue.c` with one boot switch, `fl_begin` refuses the running slot, no bypass switch anywhere; OTA-3 tx_enabled and
TX_BUILT refused, TX_BUILT = `HAL_REAL_TX_BUILT`, exactly one plain fw-info magic; OTA-4 production keys clean (no test key,
no duplicate, empty slots zero), glue passes `cn_ota_prod_keys`, no private key file in the repository; OTA-5 partitions and
rollback options; OTA-6 polling refused / forced off during a session, self-test counts transmit refusals, confirmation and
floor only in the self-test step. Existing invariants are unchanged; `check_glue_invariants.sh` now also requires `link_ok`
first in the three OTA callbacks. The pin gate and the real-mode refusal are untouched.

Added after the review: OTA-1 also on the preprocessed sources (macro-built tokens, raw TWAI addresses), `hal_*` / `TWAI*`
forbidden in the OTA files, nm allowlist of the host-built glue; OTA-2 `cn_ota_sig_check` returns OK only from the verifier's
result, `cn_ed25519_verify` returns success only from its final comparison after the S / R / A checks, `pub_decode`,
`point_small_order` and the x = 0 rule present; OTA-3 the TX refusals are exact unconditional lines; OTA-4 key decoding and
verifier behaviour (`scripts/ota_keycheck.c`); OTA-5 partition overlap and alignment; OTA-6 exact self-test assignments, BLE
health from `ble_gatt_health`, rollback through the reset hook; OTA-7 FINISH / REBOOT / delayed-restart interlocks, MTU-bound
chunks, the deep-sleep reset. `check_tx_tokens.sh` covers the whole firmware after macro expansion.

Round 3: OTA-3 the hardware layer host-compiles (final `_Static_assert`), `check_hal_tx.sh` refuses any other directive naming
`HAL_REAL_TX_BUILT`; OTA-5 `CONFIG_ESP_TASK_WDT_PANIC=y`, panic reboot, a 2..20 s task watchdog, the same rules on the effective
sdkconfig (`OTA_SDKCONFIG`); OTA-6 the owner loop sets `cn_fsm_set_hold_awake(.., ota_glue_hold_awake())` on the line before
`cn_fsm_tick`, the hold is bounded (heartbeat, session limit, trial deadline, queued BEGIN counted before the OTA task runs), the
rollback timer exists, is armed for a pending image before the fw-info parse, marks the image invalid, restarts plainly in
stage 2 and stops on confirmation; OTA-7 FINISH / REBOOT needed the core asleep and 30 s of bus silence (removed 2026-12-04, see section 6), `do_begin` refuses a
MOCK / real mismatch before the signature check. `selftest_ota_checks.sh` has a mutation for each (checkers ota, tok, hal, otasdk).

## 10. Not verified (needs hardware) and owner decisions

Not verified (v3.1 additions: the 12.0 V threshold (2026-12-04: single floor, was 12.2 V / 12.0 V) against the real divider and a real battery under the write
load, the hold-awake path with a real car going to sleep, REBOOT through the owner task, the structural self-test on target):
real flash erase/write timing and `esp_ota_*` behaviour, the bootloader rollback on the chip (only the model is
tested), brown-out during a write, BLE throughput / MTU / connection interval with a real phone, Ed25519 time on the S3 (reviewer
estimate 0.1 to 0.5 s, unmeasured), the self-test thresholds on the target (60 s / 180 s, 30 s advertising), the interlocks with a
real car bus and the real 12 V divider, the reset-instead-of-deep-sleep path and the deep-sleep fast boot of the bootloader on the
chip (read from the IDF sources, not observed). See `BENCH_CHECKLIST.md` section 9 and `GAPS-2026-11-19.md` / `GAPS-2026-11-20.md`. Round 3 adds to the unverified list: the real task
watchdog reset of a blocked owner task and of a blocked OTA task (the host fakes only prove the glue logic), the 190 s rollback
timer on the chip, `uxTaskGetStackHighWaterMark` of the 6144-byte OTA task during BEGIN (Ed25519 scalar multiplication; estimate
3.5 to 4 KB, unmeasured: log it on the bench, round-3 I4), the deferred sleep request on a real car.

Owner decisions: (1) run the key ceremony (section 3) - until then OTA is refused; (2) Secure Boot V2 / flash encryption /
eFuse anti-rollback (irreversible; not enabled); (3) PASSKEY pairing for an OTA-capable adapter (recommended); (4) the window
gesture (two power-on resets) and the thresholds in `cn_ota.h` if the bench shows a reason to change them; (5) keep
`CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP=y` with the reset-instead-of-sleep rule (current choice, section 5) or switch it
off (simpler bootloader semantics, more sleep current: measure both on the bench, BENCH_CHECKLIST.md 9.11); (6) sign only
through `ota_sign.py sign` with its release gate, from the tree that was built (section 7: a signed image is arbitrary code).

## 11. Round 4 notes (re-check of the round-3 fixes, 2026-11-20)

- **Session hold bookkeeping (N1, N2).** `ota_glue_hold_awake()` reads the OTA heartbeat inside the critical section and only then the
  clock, and clamps a (still possible) negative age to 0, so a heartbeat published on the other core between the two reads can no longer
  make the unsigned difference wrap and cut the hold for the rest of the session. `publish()` bumps `s_sess_serial` for every new session
  (inactive -> active, or another `session_start_ms`); the owner restarts its hold clock when the serial changes, so an ABORT followed by
  a BEGIN inside one 100 ms owner tick no longer inherits the old session's start. Glue tests `r4_*` plus `scripts/selftest_glue_hold.sh`
  (mutations of `ota_glue.c` that must fail them).
- **Task watchdog gate (N3).** `CONFIG_ESP_TASK_WDT_INIT=y` and the 2..20 s timeout are checked in `sdkconfig.defaults` and in the effective
  sdkconfig. Both `esp_task_wdt_add(NULL)` results go through `ota_glue_wdt_report()`: a failure is logged and the self-test of a
  PENDING_VERIFY image then FAILS (rollback), so an image whose watchdog cannot be armed is not kept. The independent 190 s timer still
  covers the pending image either way.
- **Latched sleep request (re-check I-d).** A REQUEST_ADAPTER_SLEEP that the trial / session hold deferred used to survive a car wake
  and fire at the next LISTEN_ONLY_ASLEEP entry. It is now dropped at T4 (`cn_adapter_fsm.c`, one line; sleeping is the safe direction,
  and the phone can ask again). Core test `a_deferred_sleep_request_does_not_survive_a_car_wake`.
- **Unhooked resets (re-check I-c).** The task-watchdog panic reset and the rollback timer's stage-2 `esp_restart()` do not run the HAL
  reset hook (TXD driven recessive and pad-held). They are the same class as any panic or brown-out and rely on the board TXD pull-up
  (BENCH_CHECKLIST.md section 8 table). Stage 1 of the timer posts the hooked restart to the owner task first. Bench step 9.17(e) checks
  TXD on these paths with a logic analyser.
- **Left as is (re-check Info).** I-b (a rollback timer that fires while the owner is confirming and a confirm that then fails leaves the
  image PENDING_VERIFY without an independent timer): needs the owner blocked inside the confirm call for more than 10 s after a PASS
  before 180 s; it still rolls back at the next reset and the trial hold ends at 190 s. Not changed, to keep the timer logic as proven.
  I-f (mock builds cannot be updated over the air) is intended, see OTA_PROTOCOL.md v3.2-2.
