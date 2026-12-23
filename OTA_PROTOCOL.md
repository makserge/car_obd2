# CONTRACT v4 - CarNav adapter OTA protocol (BLE GATT) and package format

Status: CONTRACT v4, 2026-11-30 (v3 of 2026-11-19 plus the web-UI opcode; nothing of v3 changed).

**Changes v3 -> v4 (additive; no UUID, existing opcode, byte layout or error-code value changed; a v3 phone is unaffected):**
1. **New Control opcode `0x06` WIFI_ON (1 byte)** (section 5.6) and **new notification type `0x86` WIFI** (section 4). It asks the
   adapter to open its own WPA2 WiFi window for the adapter web page (status, car values, switchable debug log, `.cnota` upload,
   OTA_WEB_DESIGN.md). It is **not an OTA command**: the OTA core never sees it; the glue answers it. Only the bonded secure link
   can send it (an unbonded link never reaches the OTA service).
2. New error code **`0x0160`** (WIFI_ON: not enough free memory for WiFi), section 9. `0x0150` (bad opcode) is what a firmware built
   without the web UI (Kconfig `CARNAV_WEB_UI` off, the default) answers to opcode `0x06`.
3. Section 11 describes the **web transport**: the page's upload is one more transport of the SAME OTA core, with the same
   refusal codes. The phone app does not implement WIFI_ON yet (Android side: documentation only, 2026-11-30).
4. Rule for adding an opcode (kept from v3 "Any change bumps the version"): the new opcode is in the Control well-formedness
   check (`cn_ota_ctl_wellformed`: exactly 1 byte, else ATT `0x80`), it never changes an OTA state, never touches flash, and the OTA
   interlocks are not weakened (WIFI_ON re-applies the BEGIN interlocks, section 5.6).

**Changes v2 -> v3 (no UUID, opcode, byte layout or error-code value changed; new refusal cases and rules only):**
1. **`chunk_max` follows the MTU** (sections 3, 4, 8). RESP bytes 12..13 = `min(MTU - 3, 244) - 10` for the ATT MTU of the
   connection on which the answered command arrived (MTU 247: 234, MTU 196: 183, MTU 23: 10). v2 always reported 234. The
   session keeps the `chunk_max` of its BEGIN (a resume BEGIN on a new connection recomputes it); a Data chunk whose payload is
   longer than that is dropped with NAK `0x0124`. The phone uses `min(RESP.chunk_max, its own MTU - 13)`.
2. **FINISH re-checks the session interlocks before anything is finalised or activated** (section 5.4): window open (and not
   expired), V12 not running, no unusable V12 reading after a car was seen (item 5), bus quiet / car asleep / gate closed / not
   polling (the firmware checked only "gate closed / not polling / car not awake / < 2 frames/s" until v3.2; since v3.2-1 it also
   checks "core asleep" and the 30 s of bus silence, as this sentence always said). Refusal: RESP `op` 0x04 with `err` `0x0101` / `0x0104` / `0x0105` / `0x0103` (first failing rule, order of the
   table below), `state` stays **RECEIVING** (2), `next_offset` = `image_len`; nothing was finalised, validated or activated,
   so the session can still finish. The section 7 rules keep running: a condition that persists ends the session at the next
   100 ms tick (EVENT `0x85` with the same code; bus / car / V12-running / expiry also close the window). The phone retries
   FINISH once the condition is gone (STATUS / Info still shows `state` 2) or sends ABORT.
3. **REBOOT needs the window open and the session interlocks OK** (section 5.5), in addition to state READY (`0x0151`
   otherwise). Refusal: RESP `op` 0x05 with `err` `0x0101` / `0x0104` / `0x0105` / `0x0103`, `state` stays **READY** (5), no
   restart. An accepted REBOOT is executed about 500 ms later only if the interlocks still pass then; otherwise it is cancelled
   with EVENT `0x85` carrying the code (state stays READY). A READY image that is not rebooted by command starts at the next
   reset of the adapter: power cycle, watchdog, or **the adapter's next sleep entry** (car asleep), which in v3 is replaced by a
   TXD-recessive software reset whenever an activated image waits (section 8.2). Nothing restarts the adapter on command while
   the bus is active or V12 says the car runs.
4. **STATUS at a small MTU** (section 5.2): the STATUS notification is 29 bytes and needs ATT MTU >= 32. At a smaller MTU (the
   default 23 before the MTU exchange) the device answers STATUS with RESP `op` 0x02, `err` `0x0108` instead of a silently
   dropped notification. Use a (long) read of OTA Info (28 bytes) or exchange MTU 247 first. RESP / ACK / NAK / EVENT fit MTU 23.
5. **V12 rule tightened** (section 7): once the adapter has seen the car since boot (any CAN frame, or a valid V12 >= 6.0 V),
   a missing / invalid V12 reading or a reading below 6.0 V no longer counts as "no car": BEGIN is refused `0x0105`, FINISH and
   REBOOT are refused `0x0105`, a session is aborted with EVENT `0x0105`. (v3 wording, superseded by v3.1-1 below: with a car
   BEGIN, FINISH and REBOOT need 12.2 <= V12 < 13.0 V.)
   Bench / USB power with no frame and no V12 >= 6.0 V since boot behaves as in v2 (allowed).
6. **Self-test and rollback timing** (section 8.2): a new image stays PENDING_VERIFY for at least **60 s** and confirms itself
   only when, in addition to the v2 conditions, its BLE host is synced AND it has been advertising for >= 30 s or has had a
   secure bonded connection; no PASS by **180 s** uptime = rollback. A PENDING_VERIFY image asked to deep-sleep before its
   self-test passed resets (TXD recessive) instead, which rolls it back. The phone allows up to 3 min after REBOOT before it
   concludes, and reads Info `running_version` / flag bit2 to see the result.

**v3.1 notes (second review, same day; wire format unchanged, semantics tightened):**
- v3.1-1 **12 V floor 12.2 V** (was 11.8 V): with a car (a CAN frame or a valid V12 >= 6.0 V seen since boot) BEGIN, FINISH and
  REBOOT need 12.2 <= V12 < 13.0 V, else `0x0105`; a running session is aborted with EVENT `0x0105` below **12.0 V** (between
  12.0 and 12.2 V it continues, but FINISH / REBOOT wait). Reason: the adapter's safety core sleeps after 60 s below 12.0 V and
  its boot rule puts the new image to sleep at once below 12.0 V, which rolled a good update back. Bench without a car battery
  (< 6 V, no frame) is unchanged (allowed). The accepted REBOOT is cancelled (EVENT `0x0105`) if V12 drops below 12.2 V in the
  500 ms before it executes.
- v3.1-2 **No deep sleep during a session**: while a session exists (RECEIVING, PAUSED, VERIFYING) the adapter does not enter
  its quiet / requested deep sleep (bounded by the 10 min session limit; undervoltage still applies). So a PAUSED session
  really is resumable for 60 s (idle timeout) during the whole window, also after 10 min of quiet uptime without a phone.
  REQUEST_ADAPTER_SLEEP (CarNav Control) sent during a session is executed after the session ends, unless the car wakes first (v3.2-3: a deferred request is dropped at a car wake, the phone has to send it again).
- v3.1-3 **REBOOT timing**: the restart is executed by the adapter's main task within about 100 ms after the 500 ms delay
  (it was the OTA task); nothing else visible changes.
- v3.1-4 **Self-test**: the 30 s of advertising are counted cumulatively since boot (a connection pauses but no longer resets
  them), and the image also checks that its OTA service is registered and its Info record shows its own board id and version.
  Timing unchanged: confirmation after >= 60 s, rollback if not confirmed by 180 s.
- v3.1-5 **Client guidance**: after REBOOT (or after a FINISH whose RESP was lost) judge the outcome only by Info
  `running_version` and flag bit2 after reconnecting, not by the absence of an error: a READY image also starts when the
  adapter next resets or would sleep. Info / STATUS `state` READY with bit1 (SESSION) clear means "activated, waiting for
  REBOOT"; a refused REBOOT keeps that state.

**v3.2 notes (third review, 2026-11-20; wire format unchanged, one new error value):**
- v3.2-1 **FINISH, REBOOT and the delayed restart now need the BEGIN bus conditions too** (round-3 L1): besides the window, V12 and
  "bus not active" they need the safety core still in `LISTEN_ONLY_ASLEEP` and **no foreign CAN frame for 30 s**. Refusal: RESP
  `0x0103`, `state` stays RECEIVING (FINISH) / READY (REBOOT), exactly like the other bus refusals; an accepted REBOOT is cancelled
  with EVENT `0x0103` if a frame arrives in the 500 ms before it executes. The running session itself is not cut by the 30 s rule
  (only 2 frames/s or a car-awake state end it, section 7). Reason: the activation and the restart belong to the same observed
  state in which the session started (a car that trickles frames below the wake detection, or a core that left the "car asleep"
  state, e.g. FAULT, must not see them). Cost: a stray frame delays FINISH by at most 30 s; the phone retries.
- v3.2-2 **New error `0x0116` `CN_OTA_ERR_MOCK_MISMATCH`** (round-3 L5): BEGIN is refused when the header's MOCK flag differs from
  the running build: a mock image on a real adapter, and a real image on a mock adapter. The check comes after the other header
  rules and before the signature check; the flash is never opened. `tools/ota_sign.py sign` additionally refuses to sign a MOCK image
  with a production key (key id < 0xF0); only the public test keys (host tests) may sign mock images. Consequence (intended, round-4
  note): a mock build trusts only production keys and no production key may sign a mock image, so mock builds can no longer be updated
  over the air; they are flashed by cable, and bench section 9 needs a real build (which needs the pin gate).
- v3.2-3 **Sleep requests during the trial** (round-3 L4): while the new image is PENDING_VERIFY and before its rollback deadline
  (180 s + 10 s margin) the adapter no longer turns a REQUEST_ADAPTER_SLEEP (or the quiet-time sleep) into a reset: the sleep is
  **deferred** (the request stays latched in the core) and happens after the self-test passed, unless the car wakes before that: a wake clears the latched request (round-4), and the phone has to send it again. The undervoltage sleep is not
  deferred and still ends a pending image by a reset (safe direction: rollback). A phone may therefore send REQUEST_ADAPTER_SLEEP
  at any time; it is executed after the confirmation (or dropped if the car wakes first; send it again then). If the image never passes, it rolls back at 180 s as before.
- v3.2-4 **A hung adapter task cannot strand a pending image** (round-3 M3): the task watchdog now resets the chip
  (`CONFIG_ESP_TASK_WDT_PANIC=y`, 5 s), and an independent timer rolls a PENDING_VERIFY image back 10 s after the 180 s deadline
  even when the owner task never ran its self-test. A hung OTA task no longer keeps the core awake: the session hold ends when the
  OTA task has been silent for 15 s and in any case 10 min 30 s after it started.
- v3.2-5 **Local gesture, exact meaning** (round-3 L3): "two power-on resets in a row" means: the stored power-on counter reached 2,
  i.e. the previous boot was a power-on reset that ended before 60 s of uptime and no deep sleep happened since. The time spent
  **unpowered between the two plug-ins cannot be measured** (the adapter has no battery-backed clock; a power-on reset wipes the RTC
  and the stored counter has no timestamp), so "within 60 s" bounds the uptime of the first boot, not the gap. See OTA_DESIGN.md
  section 4.

**Exact FINISH / REBOOT error semantics (v3; v3.1: the V12 rows use 12.2 V); the first matching row wins:**

| Command | Condition | RESP `err` | `state` in the RESP | Effect |
|---|---|---|---|---|
| FINISH | state != RECEIVING | `0x0151` | unchanged | none |
| FINISH | `next_offset` != `image_len` | `0x0130` | RECEIVING | none |
| FINISH | window closed or expired | `0x0101` | RECEIVING | none; the next tick ends the session (EVENT `0x0101`) |
| FINISH | V12 >= 13.0 V | `0x0104` | RECEIVING | none; next tick: EVENT `0x0104`, window closed |
| FINISH | car seen and V12 invalid / < 6.0 V, or (v3.1) 6.0 <= V12 < 12.2 V | `0x0105` | RECEIVING | none; below 12.0 V or unusable: next tick EVENT `0x0105` |
| FINISH | gate open, polling, car awake, >= 2 frames/s, or (v3.2) core not asleep / a foreign frame < 30 s ago | `0x0103` | RECEIVING | none; with >= 2 frames/s or car awake the next tick: EVENT `0x0103`, window closed |
| FINISH | SHA-256 / fw-info / image validation / boot switch fails | `0x0131` / `0x0132` / `0x0133` | IDLE (DISABLED if no window) | session ended, slot discarded |
| FINISH | all checks pass | `0x0000` | READY | image activated (otadata), starts at the next reset |
| REBOOT | state != READY | `0x0151` | unchanged | none |
| REBOOT | window closed or expired | `0x0101` | READY | none; the image starts at the next reset / sleep entry |
| REBOOT | V12 >= 13.0 V | `0x0104` | READY | none |
| REBOOT | car seen and V12 invalid / < 6.0 V, or (v3.1) 6.0 <= V12 < 12.2 V | `0x0105` | READY | none |
| REBOOT | gate open, polling, car awake, >= 2 frames/s, or (v3.2) core not asleep / a foreign frame < 30 s ago | `0x0103` | READY | none |
| REBOOT | all pass | `0x0000` | READY | restart ~500 ms later; cancelled (EVENT with the code) if a rule fails before |

**Changes v1 -> v2 (clarifications found while implementing; no byte layout, UUID, opcode, error value or constant changed):**
1. Section 3.1 / 5.1: a Control write with a wrong length (BEGIN != 193 bytes, other commands != 1 byte) or an unknown opcode is
   refused synchronously with ATT error `0x80` and gets no RESP. RESP `0x0108` is sent only for BEGIN with ATT MTU < 196.
   `0x0150` (bad opcode) is therefore never seen by a phone that honours the ATT error.
2. Section 5.1: exact BEGIN check order (as implemented and tested).
3. Section 3.1: an OTA Data write longer than 244 bytes is refused by the stack with ATT `0x0D`; with Write Without Response
   the phone does not see it, the chunk is simply missing (gap NAK).
4. Section 10: the test vector `tiny_v1` (fw_version 2) is accepted by a device running version 1. The first OTA-capable
   firmware is version 2 itself, so on a real adapter `tiny_v1` is answered `0x0117` (downgrade); `big_k2_v7` is accepted
   by version 2 (if its test key were provisioned, which production firmware never does).
5. Section 7: during a session the device also aborts on the window's own expiry at the next chunk (not only at the next
   100 ms tick).
6. Section 4.1: Info / STATUS bytes 26..27 (reserved = 0 in v1) now carry `next_seq` u16, so the "no ACK for 3 s: send STATUS
   and continue from next_offset / next_seq" rule of section 8 works without a resume BEGIN. A v1 client that ignores the
   field is unaffected (with a session it read 0 there before).

The adapter firmware and the Android client are written from this file. Any change bumps the version (v4, ...) and is
listed at the top. Rationale for every decision: `OTA_DESIGN.md`. Byte order everywhere: **little-endian**.
Offsets are in bytes from the start of the structure. "u8/u16/u32" are unsigned integers.

---

## 1. Overview

```
 owner PC                               phone (bonded)                               adapter
 tools/ota_sign.py sign  -> package.cnota  ->  BLE: OTA service 7d3a0010-...   ->   inactive OTA slot -> verify -> boot
```

* Only **signed** packages are accepted (Ed25519 over the 128-byte header; the header carries the SHA-256 of the image).
* OTA is **off by default**. It is possible only while the local **OTA window** is open (opened on the adapter itself, section 7),
  over the **bonded, encrypted** link, with the CAN bus quiet and the car not running. **Never update in a moving vehicle.**
* One session at a time; resumable after a disconnect; total and idle timeouts.
* A package whose header says `tx_enabled` is always refused (CAN transmit builds are flashed by USB cable only).

---

## 2. Package file (`.cnota`, produced by `tools/ota_sign.py sign`)

```
 +----------------------+---------------------------+-------------------------+
 | header (128 bytes)   | image (image_len bytes)   | signature (64 bytes)    |
 +----------------------+---------------------------+-------------------------+
 total size = 128 + image_len + 64
```

The phone sends `header` and `signature` together in BEGIN (section 5.1), then streams `image`. The device checks the signature
**before** it touches flash.

### 2.1 Header (128 bytes)

| Off | Size | Field | Rule on the device |
|---:|---:|---|---|
| 0 | 8 | `magic` = ASCII `CNOTAHDR` (`43 4E 4F 54 41 48 44 52`) | must match, else `0x0110` |
| 8 | 2 | `format_version` u16 = **1** | must be 1, else `0x0111` |
| 10 | 2 | `header_len` u16 = **128** | must be 128, else `0x0111` |
| 12 | 4 | `board_id` u32 (table 2.3) | must equal the running board, else `0x0112` |
| 16 | 4 | `fw_version` u32, monotonic integer | must be > max(running version, stored minimum), else `0x0117` |
| 20 | 4 | `image_len` u32 | 64 .. 1 048 576 (one OTA slot), else `0x0113` |
| 24 | 4 | `flags` u32: bit0 `TX_ENABLED`, bit1 `MOCK_BUILD`, bits 2..31 reserved = 0 | reserved bit set `0x0114`; bit0 set `0x0115` (always refused) |
| 28 | 1 | `key_id` u8 (1..239 production, 0xF0..0xFF public test keys) | must match a key slot of the running firmware, else `0x0118` |
| 29 | 1 | `sig_alg` u8 = **1** (Ed25519, RFC 8032, pure, no pre-hash) | must be 1, else `0x0111` |
| 30 | 2 | `reserved0` u16 = 0 | must be 0, else `0x0114` |
| 32 | 32 | `image_sha256` = SHA-256 of the `image_len` image bytes | checked at FINISH, else `0x0131` |
| 64 | 32 | `version_str`: printable ASCII (0x20..0x7E), 1..31 chars, NUL-terminated, NUL-padded | else `0x0114` |
| 96 | 32 | `reserved` = 32 zero bytes | must be zero, else `0x0114` |

### 2.2 Signature (64 bytes)

Ed25519 signature (R || S, RFC 8032) by the owner's private key over **exactly the 128 header bytes**. The image is covered through
`image_sha256`. Wrong or unverifiable signature: `0x0119`.

### 2.3 Board ids

| board_id | Board profile |
|---:|---|
| 1 | `WICAN_S3_V300` (owner board, default) |
| 2 | `WICAN_PRO_S3` |
| 3 | `WICAN_C3` (legacy; has no OTA image) |

### 2.4 Fw-info record inside the image (64 bytes)

Every OTA-capable firmware contains exactly **one** fw-info record (a `const` in the app). `ota_sign.py` reads the header fields
from it; the device finds it while the image streams in and checks it at FINISH (`0x0132` if missing, duplicated or different).

| Off | Size | Field |
|---:|---:|---|
| 0 | 16 | magic `43 4E 46 57 49 4E 46 4F A5 5A C3 3C 96 69 0F F0` (`CNFWINFO` + 8 fixed bytes) |
| 16 | 4 | `board_id` u32 (must equal header `board_id`) |
| 20 | 4 | `fw_version` u32 (must equal header `fw_version`) |
| 24 | 4 | `flags` u32: bit0 `TX_BUILT` (the build can transmit on CAN), bit1 `MOCK`; must equal header `flags` bits 0..1 |
| 28 | 4 | reserved = 0 |
| 32 | 32 | `version_str` (must equal header `version_str`) |

A record with `TX_BUILT` = 1 is refused (`0x0132`) even if the header flag is 0.

---

## 3. GATT

UUID scheme of the existing CarNav service (`7d3a00NN-5c2e-4b91-a6f4-2e8d19c0b7e3`); the OTA service is a **separate primary
service** (not part of the CarNav data protocol).

| Name | UUID | Properties | Security |
|---|---|---|---|
| OTA service | `7d3a0010-5c2e-4b91-a6f4-2e8d19c0b7e3` | primary | - |
| OTA Control | `7d3a0011-5c2e-4b91-a6f4-2e8d19c0b7e3` | Write (with response), Notify | encrypted (+ authenticated in PASSKEY builds), bonded identity |
| OTA Data | `7d3a0012-5c2e-4b91-a6f4-2e8d19c0b7e3` | Write Without Response (Write also accepted) | as Control |
| OTA Info | `7d3a0013-5c2e-4b91-a6f4-2e8d19c0b7e3` | Read | as Control |

Every access before the link is the single bonded identity is refused with ATT `0x05` (Insufficient Authentication), exactly like
the CarNav service. The OTA service is only advertised as part of the GATT table; the advertising data is unchanged.

**MTU.** The phone requests ATT MTU 247 right after connecting. BEGIN (193 bytes) needs MTU >= 196; with a smaller MTU BEGIN is
answered `0x0108`. Data chunk payload: `chunk_max` = min(MTU - 3, 244) - 10, at most **234** bytes. **v3:** the device computes it
from the MTU of the connection the command arrived on and reports it in every RESP (MTU 196: 183); the session uses the value
of its BEGIN (resume BEGIN: recomputed); longer chunks are NAK `0x0124`. STATUS (29 bytes) needs MTU >= 32 (section 5.2).

**Subscribe** to OTA Control notifications (CCCD) before the first command; a command without subscription gets ATT error `0x81`.

### 3.1 ATT errors on OTA Control / Data writes

| ATT error | Meaning |
|---|---|
| `0x05` | link is not the secure bonded link |
| `0x80` | malformed: empty write, unknown opcode (v4: opcodes 0x01..0x06), wrong length for the opcode (BEGIN 193, others 1) - no RESP follows |
| `0x81` | Control notifications not enabled |
| `0x82` | device busy: the OTA task's queue is full (retry after the next RESP / ACK) |
| `0x0D` | (OTA Data) write longer than 244 bytes |

All other results are reported by notification (section 4). Data is normally written without response: its errors come as NAK.

---

## 4. Notifications on OTA Control (device -> phone)

| Type | Len | Layout |
|---|---:|---|
| `0x81` RESP | 16 | `type`, `op` u8 (command answered), `err` u16, `state` u8, `flags` u8, `next_offset` u32, `next_seq` u16, `chunk_max` u16 (v3: min(MTU - 3, 244) - 10 of this command's connection), `window_bytes` u16 |
| `0x82` ACK | 8 | `type`, `state` u8, `next_offset` u32, `next_seq` u16 |
| `0x83` NAK | 10 | `type`, `state` u8, `err` u16, `next_offset` u32, `next_seq` u16 |
| `0x84` STATUS | 29 | `type`, then the 28-byte Info record (section 4.1) |
| `0x85` EVENT | 8 | `type`, `state` u8, `err` u16, `next_offset` u32 (device-side abort or state change, e.g. bus became active) |
| `0x86` WIFI | 29 | v4: `type`, `ttl_s` u16, `token`[16], WPA2 passphrase[10] (answer to WIFI_ON, section 5.6; needs ATT MTU >= 32) |

`next_offset` = number of image bytes accepted and written to flash; `next_seq` = sequence number the device expects for the chunk at
`next_offset`. `window_bytes` = maximum unacknowledged bytes the phone may have in flight (**8192**).

### 4.1 Info record (OTA Info read value, 28 bytes; also the body of STATUS)

| Off | Size | Field |
|---:|---:|---|
| 0 | 1 | `info_version` = 1 |
| 1 | 1 | `flags`: bit0 `WINDOW_OPEN`, bit1 `SESSION` (a session exists), bit2 `PENDING_VERIFY` (the running image is on trial, not yet confirmed), bit3 `KEYS` (at least one public key provisioned), bit4 `INTERLOCK_OK` (BEGIN would pass the interlocks now), bit5 `MOCK` (mock-CAN build), bits 6..7 = 0 |
| 2 | 1 | `state` (section 6) |
| 3 | 1 | reserved = 0 |
| 4 | 2 | `last_err` u16 (last OTA error, 0 = none) |
| 6 | 2 | `window_left_s` u16 (0 when closed) |
| 8 | 4 | `board_id` u32 |
| 12 | 4 | `running_version` u32 (fw-info `fw_version` of the running image) |
| 16 | 4 | `min_version` u32 (anti-rollback floor in NVS; a package needs `fw_version` > max(running, min)) |
| 20 | 4 | `next_offset` u32 (session progress, 0 without a session) |
| 24 | 1 | `key_id_slot0` (0 = empty) |
| 25 | 1 | `key_id_slot1` (0 = empty) |
| 26 | 2 | `next_seq` u16 (sequence number expected for the chunk at `next_offset`; 0 without a session) - **v2** (was reserved) |

---

## 5. Commands (phone -> device, OTA Control, Write With Response)

First byte = opcode. Every accepted command is answered by exactly one RESP (`0x81`) notification (STATUS by `0x84`).

### 5.1 `0x01` BEGIN (193 bytes) = `0x01` | header (128) | signature (64)

Checks in this order (first failure is reported, nothing is written to flash):
0. (ATT level) length 193, else ATT `0x80` and no RESP;
1. window closed (state DISABLED): `0x0101`; MTU >= 196, else `0x0108`;
2. state: no session, or a PAUSED/RECEIVING session with the **identical** 192 bytes of header and signature (= resume, see
   8.1); a different header while a session exists: `0x0106`; state VERIFYING / READY: `0x0151`;
3. interlocks (section 7), in this order: window `0x0101`, link `0x0102`, V12 running `0x0104`, bus / car state `0x0103`,
   V12 low `0x0105` (a resume stops here: success);
4. keys provisioned `0x0107`;
5. header rules of 2.1 in this order: magic `0x0110`, format / header_len / sig_alg `0x0111`, board `0x0112`, image_len
   `0x0113`, flags / reserved / version string `0x0114`, tx_enabled `0x0115`, anti-rollback `0x0117`;
6. key id `0x0118`, then signature `0x0119`;
7. flash: inactive slot opened (`0x0133` on failure).

Success: RESP `err` 0, `state` RECEIVING, `next_offset` 0 (new session) or the resume offset, `next_seq`, `chunk_max`, `window_bytes`.
The adapter stops polling (poll profile OFF, CAN controller listen-only) for the whole session. Allow up to **10 s** for the RESP.

### 5.2 `0x02` STATUS (1 byte)
Answered by STATUS `0x84`. Allowed in every state (also without a window). **v3:** the 29-byte STATUS needs ATT MTU >= 32; at a
smaller MTU (e.g. the default 23) the answer is RESP `op` 0x02 `err` `0x0108` (16 bytes, fits), never a silently dropped
notification; `last_err` is not changed by it. Read OTA Info (long read) instead, or exchange the MTU first.

### 5.3 `0x03` ABORT (1 byte)
Ends the session (if any); the partially written slot stays invalid; the boot partition is unchanged. RESP err 0 (or `0x0151` in
READY: the image is already activated; it starts at the next reset).

### 5.4 `0x04` FINISH (1 byte)
Requires `next_offset == image_len` (`0x0130`, session kept). **v3:** then the session interlocks are re-checked for the
environment of this command (window open and not expired `0x0101`, V12 running `0x0104`, V12 unusable after a car was seen
`0x0105`, bus / car / gate / polling `0x0103`): on failure RESP with that code, state stays RECEIVING, nothing is finalised or
activated, and the section 7 rules then apply at the next tick (table at the top of this file). Then: SHA-256 (`0x0131`),
fw-info record (`0x0132`), ESP-IDF image validation and boot-partition switch (`0x0133`). Any of these three ends the session.
Success: state READY. Allow up to **15 s**.

### 5.5 `0x05` REBOOT (1 byte)
Only in READY (`0x0151` otherwise). **v3:** and only with the window open (not expired) and the session interlocks passing:
otherwise RESP `0x0101` / `0x0104` / `0x0105` / `0x0103`, state stays READY, no restart (the activated image starts at the next
reset or sleep entry of the adapter, section 8.2). Accepted: RESP err 0, then the adapter restarts about 500 ms later into the
new image, through the hardware layer's reset hook (TXD held recessive); if the interlocks fail in those 500 ms the restart is
cancelled with EVENT `0x85` carrying the code.

---

### 5.6 `0x06` WIFI_ON (1 byte) - CONTRACT v4, only with the web UI built in (`CARNAV_WEB_UI`)

**Permanent web UI (2026-12-03, `CARNAV_WEB_PERMANENT`, the car image):** WIFI_ON is answered with RESP error `0x0161` and nothing else
(no `0x86` notification, nothing changes); the AP follows the car (OTA_WEB_DESIGN.md section 8). Everything below is the windowed mode.
Asks for the adapter's WiFi window (own SoftAP, WPA2-PSK, 1 station, 192.168.4.1, SSID `CarNav-XXXX` with XXXX = the last two bytes of
the Bluetooth MAC = Device Info `hw_id[4..5]`, upper-case hex). The ATT MTU must be >= 32 (the credentials notification is 29 bytes),
else RESP `0x0108`. Answered by RESP `op` 0x06 and, on success, by one **WIFI notification** (section 4) right after it.
Checks, in this order, first failure reported (nothing is started):
1. a **gate** is open: the OTA window, or - in the owner-accepted pin mode, where the OTA window never opens - the read-only gate of
   the same boot gesture (two power-ups, 15 min); no gate: `0x0101`. In the owner-accepted mode the web page then shows status, values
   and log but the upload is refused by the OTA core (`0x0101`, OTA window closed);
2. the BEGIN interlocks of the OTA core, unchanged: secure bonded link `0x0102`, V12 not running (< 13.0 V) `0x0104`, core asleep,
   no bus activity and the bus quiet for 30 s `0x0103`, V12 >= 12.2 V with a car `0x0105`;
3. free internal heap >= 100 KB, else `0x0160`.
Already open: RESP 0 and the SAME credentials again. A window already closing (5 s grace): `0x0106`.
Success: RESP `err` 0 `state` 1 (the other RESP fields are 0), then **WIFI** `0x86`:

| Offset | Size | Field |
|---:|---:|---|
| 0 | 1 | `0x86` |
| 1 | 2 | `ttl_s` u16: seconds left of the window (at most 600) |
| 3 | 16 | `token`: the 128-bit per-window web token (hex-encode it: 32 characters; the page asks for it) |
| 19 | 10 | WPA2 passphrase, ASCII from `ABCDEFGHJKLMNPQRSTUVWXYZ23456789` (random per window) |

The window (AP + page) ends after at most **10 minutes**, at once on bus activity, a waking car, V12 >= 13.0 V or V12 < 12.0 V, when
its gate closes, when 3 wrong tokens were presented (AP down at once), when the page's "Close WiFi" is used, and 5 s after a
firmware-update session that this page opened ended (success or failure). Token and passphrase die with the window; the next
WIFI_ON makes new ones. The phone should show the passphrase and token to the owner (or join the network itself) and open
`http://192.168.4.1/`. Nothing else about the OTA protocol changes.

## 6. States

| Value | State | Meaning |
|---:|---|---|
| 0 | `DISABLED` | window closed; every command except STATUS fails with `0x0101` |
| 1 | `IDLE` | window open, no session |
| 2 | `RECEIVING` | session active, link up |
| 3 | `PAUSED` | session kept after a disconnect; resumable until the idle timeout |
| 4 | `VERIFYING` | FINISH running |
| 5 | `READY` | image verified and activated; REBOOT (interlocked, v3) or the next reset / sleep entry starts it |

```
DISABLED --window opens--> IDLE --BEGIN ok--> RECEIVING --FINISH ok--> READY --REBOOT ok--> (restart, new image PENDING_VERIFY)
                             ^                  |   ^  \--disconnect--> PAUSED --BEGIN same header--/
                             |                  |   |                     |
                             +--ABORT / error / timeout / interlock (EVENT 0x85)-+
any state --window closes / reboot--> DISABLED (a READY image stays activated)
```

---

## 7. Interlocks (device side; the phone shows them, it cannot override them)

* **Window.** Opened only on the adapter: board without a button (owner board V300): **two power-on resets in a row**, the first
  boot shorter than 60 s of uptime (unplug, replug, wait < 60 s, unplug, replug); the second boot opens the window. The gap between
  the two plug-ins is NOT measured (v3.2-5): a counter left by one short plug-in survives an unplug of any length until the next
  plug-in, a deep sleep, or 60 s of uptime clears it. (Three opens the re-pair window, unchanged.) Board with a button: hold 3 s; this opens the OTA window whether or not a bond exists (v3 wording; the firmware
  always did so), but without a bond nothing can use it, because every OTA attribute needs the bonded secure link. The window
  closes after **15 min**, on any reboot, and at once when the bus becomes active or V12 says the car runs (below).
* **Link.** The secure bonded link (`link_secure`) for every OTA attribute.
* **Bus quiet.** BEGIN needs no foreign CAN frame for **30 s** and the safety core in `LISTEN_ONLY_ASLEEP` (not awake, not polling,
  gate closed). During a session **2 or more frames within 1 s**, or any car-awake state, abort the session (`EVENT 0x0103`) and close
  the window.
* **V12.** V12 >= **13.0 V** (DC/DC on: car running or charging): refused / aborted (`0x0104`), window closed. 6.0 .. 11.8 V: BEGIN
  refused (`0x0105`, battery too low for a 1 MB write; **v3.1: 6.0 .. 12.2 V** refuses BEGIN, FINISH and REBOOT, a session is
  aborted below 12.0 V, see the v3.1 notes). Below 6 V or no reading: no car attached (bench / USB power): allowed,
  **unless the adapter has seen the car since boot** (any CAN frame, or a valid V12 >= 6.0 V; v3): then a missing / invalid / < 6 V
  reading means the "car running" check is blind, so BEGIN, FINISH and REBOOT are refused `0x0105` and a session is aborted with
  EVENT `0x0105`. With a car, BEGIN therefore needs a valid 12.2 <= V12 < 13.0 V (v3.1; v3 said 11.8 V).
* **FINISH and REBOOT (v3, v3.2).** Both re-check the session rules above (window, V12 running / unusable / below 12.2 V, bus /
  car state) at the moment of the command, and since v3.2 also the BEGIN bus conditions (core asleep, 30 s without a foreign
  frame); a REBOOT is checked again when it is executed. See the table at the top of this file.
* **Timeouts.** Idle **60 s** without an accepted chunk or command (connected or not), total **10 min** from BEGIN: session aborted
  (`0x0140` / `0x0141`).
* **One session.** A second BEGIN with a different header: `0x0106`.

---

## 8. Data transfer (OTA Data, Write Without Response)

Chunk = `seq` u16 | `offset` u32 | `crc32` u32 | `payload` (1 .. `chunk_max` bytes). 10-byte prefix.
`crc32` = IEEE 802.3 CRC-32 (zlib `crc32`, reflected, poly 0xEDB88320, init/xorout 0xFFFFFFFF) over the payload only.

Device rules, in this order:
1. state not RECEIVING: NAK `0x0151`; length < 11 or payload > the session's `chunk_max` (v3: from the MTU at its BEGIN): NAK
   `0x0124` (dropped);
2. `offset + len > image_len`: **fatal** `0x0123` (EVENT, session ends);
3. `offset < next_offset`: duplicate, dropped silently;
4. `offset > next_offset`: gap, NAK `0x0120` with the expected offset/seq;
5. `seq != next_seq`: NAK `0x0122`; CRC mismatch: NAK `0x0121`;
6. accepted: written to flash, hashed, `next_offset += len`, `next_seq += 1` (mod 65536).

After a NAK the device sends no further NAK until a chunk is accepted or 500 ms passed. `seq` starts at 0 for a new session.

**ACK.** The device sends ACK when `next_offset` crosses a multiple of **4096** and when it reaches `image_len`.

**Phone rules.** Keep at most `window_bytes` (8192) beyond the last ACKed offset in flight. On NAK: continue from its `next_offset`
/ `next_seq`. No ACK for 3 s: send STATUS and continue from the reported `next_offset` / `next_seq`. After `next_offset ==
image_len`: FINISH, then REBOOT.

### 8.1 Resume

After a disconnect the session goes PAUSED and stays for the idle timeout (60 s since the last accepted chunk); v3.1: the
adapter does not deep-sleep while a session exists, so this holds during the whole window. The phone reconnects,
re-enables Control notifications, requests MTU 247 and sends BEGIN with the **same 193 bytes**. RESP gives `state` RECEIVING and the
resume `next_offset` / `next_seq` (everything below it is in flash and hashed). A resume needs the window still open and the
interlocks still true.

### 8.2 After REBOOT

The new image boots in `PENDING_VERIFY` (Info flag bit2). It confirms itself after its self-test (v3: at least **60 s** healthy,
BLE host synced and advertising for >= 30 s or a secure bonded connection, at most **180 s**); then bit2 clears and `min_version`
becomes its version. If the self-test fails, or the adapter resets before that (power loss, watchdog, brown-out, or an
undervoltage deep sleep, which the firmware turns into a reset while the image is on trial; a requested or quiet-time sleep is
deferred instead, v3.2-3), the bootloader rolls back to the previous image (Info `running_version` = old version). A hung adapter
task is ended by the task watchdog (it resets the chip, v3.2-4) and an independent timer rolls the image back at 190 s. The app reconnects (same bond) and reads Info; allow 3 minutes.

**Deep sleep (v3).** The bootloader is built with `CONFIG_BOOTLOADER_SKIP_VALIDATE_IN_DEEP_SLEEP` (fast timer wakes): on a wake from
deep sleep it boots the image that ran before the sleep and skips its otadata logic. So the firmware never deep-sleeps while an
image is on trial or activated but not yet started: it resets instead (TXD held recessive), which makes the bootloader start the
activated image (as PENDING_VERIFY) or roll back the image on trial. The adapter only sleeps when the car is asleep, so this
reset happens on a quiet bus. A READY image whose REBOOT was refused therefore starts at the latest when the car next lets the
adapter sleep (or at the next power cycle).

---

## 9. Error codes (u16, same numbering style as the Status `last_error` codes `CN_ERR_*`)

| Code | Name | Fatal for the session |
|---|---|---|
| `0x0000` | OK | - |
| `0x0101` | `CN_OTA_ERR_WINDOW_CLOSED` (also FINISH / REBOOT refusal, v3) | yes (a FINISH / REBOOT refusal itself keeps the state; the next tick ends a session) |
| `0x0102` | `CN_OTA_ERR_LINK_NOT_SECURE` | - |
| `0x0103` | `CN_OTA_ERR_BUS_ACTIVE` (bus traffic, car awake, gate open, polling; also FINISH / REBOOT refusal, v3) | yes (as `0x0101`) |
| `0x0104` | `CN_OTA_ERR_V12_RUNNING` (V12 >= 13.0 V; also FINISH / REBOOT refusal, v3) | yes (as `0x0101`) |
| `0x0105` | `CN_OTA_ERR_V12_LOW` (v3.1: 6.0 .. 12.2 V at BEGIN / FINISH / REBOOT, below 12.0 V during a session; v3: also "car seen since boot but V12 invalid / < 6 V") | BEGIN / FINISH / REBOOT: refusal; in a session (< 12.0 V or unusable): yes |
| `0x0106` | `CN_OTA_ERR_BUSY` (another session) | - |
| `0x0107` | `CN_OTA_ERR_NO_KEYS` (no public key in this firmware) | - |
| `0x0108` | `CN_OTA_ERR_BAD_LENGTH` (BEGIN length / MTU too small; v3: STATUS at MTU < 32) | - |
| `0x0110` | `CN_OTA_ERR_HDR_MAGIC` | - |
| `0x0111` | `CN_OTA_ERR_HDR_FORMAT` (format_version, header_len, sig_alg) | - |
| `0x0112` | `CN_OTA_ERR_HDR_BOARD` | - |
| `0x0113` | `CN_OTA_ERR_HDR_SIZE` | - |
| `0x0114` | `CN_OTA_ERR_HDR_FIELDS` (reserved bits/bytes, version string) | - |
| `0x0115` | `CN_OTA_ERR_TX_ENABLED` (never over the air) | - |
| `0x0116` | `CN_OTA_ERR_MOCK_MISMATCH` (v3.2: header MOCK flag != this build: mock image on a real adapter or the reverse) | - |
| `0x0117` | `CN_OTA_ERR_DOWNGRADE` | - |
| `0x0118` | `CN_OTA_ERR_KEY_UNKNOWN` | - |
| `0x0119` | `CN_OTA_ERR_SIGNATURE` | - |
| `0x0120` | `CN_OTA_ERR_CHUNK_GAP` | no (NAK) |
| `0x0121` | `CN_OTA_ERR_CHUNK_CRC` | no (NAK) |
| `0x0122` | `CN_OTA_ERR_CHUNK_SEQ` | no (NAK) |
| `0x0123` | `CN_OTA_ERR_CHUNK_OVERSIZE` | yes |
| `0x0124` | `CN_OTA_ERR_CHUNK_LEN` (v3: also payload > the session's MTU-derived `chunk_max`) | no (NAK) |
| `0x0130` | `CN_OTA_ERR_INCOMPLETE` (FINISH too early) | no |
| `0x0131` | `CN_OTA_ERR_HASH` | yes |
| `0x0132` | `CN_OTA_ERR_FWINFO` (missing / duplicate / mismatch / TX_BUILT) | yes |
| `0x0133` | `CN_OTA_ERR_FLASH` (open, write, image validation, boot switch) | yes |
| `0x0140` | `CN_OTA_ERR_TIMEOUT_IDLE` | yes |
| `0x0141` | `CN_OTA_ERR_TIMEOUT_TOTAL` | yes |
| `0x0142` | `CN_OTA_ERR_ABORTED` (by the phone) | yes |
| `0x0150` | `CN_OTA_ERR_BAD_OPCODE` | - |
| `0x0151` | `CN_OTA_ERR_BAD_STATE` | - |
| `0x0160` | `CN_WEB_ERR_NO_MEM` (v4, WIFI_ON only: free heap < 100 KB) | - |
| `0x0161` | `CN_WEB_ERR_PERMANENT` (2026-12-03, WIFI_ON only: the firmware runs the permanent web UI, `CARNAV_WEB_PERMANENT`: no window, no token, no credentials notification; join `CarNav-XXXX` directly) | - |

---

## 10. Test vector (public TEST key 1, key id `0xF1`; file `test/ota/vectors/tiny_v1.hex`)

Test key 1 (PUBLIC, never in a production key table): seed = SHA-256(`carnav-ota PUBLIC TEST KEY 1 - never use in production`),
public key `c07e24e1a2eb45b2e38790ddbb57b60bfbb1e621c969b2c3ef5900d15891957c`. Test key 2 (id `0xF2`): public key
`992aff5f3688672c38e701849879ac93731ae3c613f52643b6988c44e44672b9`.

Package (256 bytes = header 128 + image 64 + signature 64), hex, 32 bytes per line:

```
434e4f54414844520100800001000000020000004000000000000000f1010000   header 0..31
eb00b73b5a617ac1ba8673e71b1bcbd050c6d38eb610010e78d0d8c583fa690b   header 32..63  image_sha256
302e322e302d7465737400000000000000000000000000000000000000000000   header 64..95  version_str
0000000000000000000000000000000000000000000000000000000000000000   header 96..127 reserved
434e4657494e464fa55ac33c96690ff001000000020000000000000000000000   image 0..31  (fw-info record)
302e322e302d7465737400000000000000000000000000000000000000000000   image 32..63
95b814690d6f794dcaf1e063d8a276ca31a12be12e31d01264f8fa5eaf458f84   signature R
aae1f6108698c4a2734396930b54504e481aa21d96fc010ee66857dbb06bae00   signature S
```

Expected parse (a device or core running version 1, board 1, with test key 1 in a slot): magic `CNOTAHDR`, format_version 1, header_len 128, board_id 1, fw_version 2, image_len 64, flags 0, key_id 0xF1,
sig_alg 1, reserved0 0, image_sha256 `eb00b73b...fa690b`, version_str `0.2.0-test`, signature valid for test key 1 (also verified
with OpenSSL 3). Fw-info at image offset 0: board 1, version 2, flags 0, `0.2.0-test`.
BEGIN payload = `01` + the first 4 lines + the last 2 lines (193 bytes). Data: one chunk `seq=0000 offset=00000000
crc32=<crc32 of the 64 image bytes, LE>` + the 64 image bytes; the device answers ACK `82 02 40000000 0100` (next_offset 64 =
image_len, next_seq 1), FINISH gives RESP `81 04 0000 05 ...`.

More vectors (same directory): `big_k2_v7.hex` (5064-byte image, key 2, MOCK flag, version 7), `tx_v9.hex` (TX_ENABLED set:
must be refused `0x0115`), `testkeys.hex`.

---

## 11. Web transport (CONTRACT v4, `CARNAV_WEB_UI`; OTA_WEB_DESIGN.md)

The adapter page uploads a package with `PUT /api/ota/upload`, `Content-Type: application/octet-stream`, `Content-Length` required,
**body = header (128) | signature (64) | image (image_len)** (the `.cnota` file has the signature last; the page moves it to the
front because BEGIN needs both together). The web layer turns the body into exactly the messages of sections 5 and 8 (BEGIN with
MTU 247 semantics: `chunk_max` 234, CRC-32 per chunk, at most `window_bytes` unacknowledged, FINISH) and posts them to the OTA task,
which runs the **same** `cn_ota` core with the same flash writer. Everything section 5 and 7 say holds unchanged: unsigned,
foreign-key, wrong-board, TX-enabled, mock-mismatched or downgrading images are refused at BEGIN before anything is erased, with the
same `0x01xx` codes; FINISH re-checks the interlocks; the image is only written to the inactive slot; activation only in FINISH; the
new image boots PENDING_VERIFY and rolls back as before. The only difference: the BLE-link input of the interlocks (`link_secure`) is
replaced by the web layer's checks (window ON, token, `Host`/`Origin`, one station), applied before a message is posted.
* Limits: `Content-Length` > 1 MB + 192: HTTP 413 before reading; not exactly 192 + `image_len`: 400; no `Content-Length` (chunked): 411;
  idle 60 s, total 10 min (as BLE); one upload at a time; a BLE session and a web upload exclude each other (a web BEGIN while a
  session exists: `0x0106`; a web BEGIN that would resume a BLE session is dropped, never taken over).
* Authentication: header `X-CN-Token` (the WIFI token, constant-time compare, 3 wrong tries close the window), `Host` must be
  `192.168.4.1`, a present `Origin`/`Referer` must be `http://192.168.4.1`; no cookie, no CORS preflight answer.
* Result: HTTP 200 `{"ok":true,...}` after FINISH, else the refusal's status (422 image / signature, 409 state or interlock, 408
  timeout, 413, 400, 503) with `{"ok":false,"code":"0x0119","name":"..."}` - the code is the section 9 number.
* After a successful upload the image is activated but not started: `POST /api/ota/reboot` is REBOOT (section 5.5) with all its rules.
* No HTTPS (the signature carries the trust; WPA2 encrypts the link), no STA mode, no config editing, no erase / re-pair endpoint.

## Addendum 2026-12-03: bond release (Control opcode 0x23, capability bit 0x20)

The paired, encrypted device may release its own bond. Control write `[0x23, 0xA5]` (exactly 2 bytes; the second byte is a mandatory
confirmation, anything else is refused `0x81`). Device Info capability bit `0x20` (`CN_CAP_BOND_RELEASE`) says the firmware offers it; without the
bit the opcode is unknown (`0x80`). Only the secure bonded link can write the Control characteristic at all, so no other central can send it.
The write is answered at once; 300 ms later the adapter deletes the bond, ends the link, clears the accept list and opens the pairing window for
`CONFIG_CARNAV_BLE_PAIRING_WINDOW_S` (600 s), so another device (the car box, a new phone) can pair without the three-plug gesture. No CAN path.
The re-pair gesture stays as the fallback when the paired device is lost. The same release is offered by the protected web page
(`POST /api/bond/release`, body `release`, refused `409` while the access point is open): OTA_WEB_DESIGN.md section 8.
