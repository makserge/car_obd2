# CarNav adapter, firmware 2026-12-10w: wire layouts for the app (protocol minor 1)

Source of truth: `C:\dev\my\car_obd2-fw-2026-12-03` (components/cn_codec, components/ble_gatt). All multi-byte integers are little-endian.
Design: `C:\dev\my\ble-web-control-spec-2026-12-09.md` (R1 = web switch over BLE, R2 = automatic bond replacement) with the owner decisions
of 2026-12-09, and `C:\dev\my\web-ev-parity-spec-2026-12-10.md` (web page EV parity, the multi-frame fix, owner decision on R2 of 2026-12-10).
**There is NO compatibility with the earlier firmware or the earlier app.** The pair is always updated together. A mismatch
must refuse cleanly (section 1).



## 0r. Changes of 10w against 10v (Wi-Fi: a page close is a radio restart while the car is awake; reopen diagnostics; NO new opcode, NO layout change, NO wire change, protocol minor stays 1)
Version `0.3.0-10w` (bench `0.3.0-10w-BENCH`). The lock gate `car_locked_or_sleeping` (0v), the stop rules, the polling rules, the OTA gate, the request spacing, the 0x04 state rule, "radio OFF when the car is asleep or the 12 V is low", the 10v deep-sleep hold (`cn_webwin_sleep_hold`): unchanged. The adapter sends nothing more to the car. Bootloader, partition table and ota_data are identical to 10v: only the app image changes.

### 0r.1 Defect (car tests 10v and 10v + app 17c, B1, four rounds)
After `POST /api/close` (page button "WiFi off until the next wake") with the car awake (12 V 14.5 .. 15.0 V, lock gate open) the AP came back by the level rule only after 10 min 17 / 22 s (10v) and 10 min 10 / 6 s (17c): `level_opens` +1 each time, no restart (`reset_raw` 1, uptime growing), `start_fails` 0.

### 0r.2 Cause
- The 10 min was the design of 10u/10v: `perm_tick` (`cn_web_core.c`) let the level rule open the AP after a USER (page) or LOCKOUT close only when the radio-awake level had held `CN_WEB_USER_OFF_MAX_MS` = 10 min minus the 5 s grace. So the close was "off for 10 min while the car stays awake", not a restart.
- The overshoot of 6 .. 22 s is NOT in the firmware's clock: the host model shows the AP open decision at close + 5.0 s grace + 595.0 s (+ one 100 ms tick) and the AP start follows in the same web task tick (`ap_start`, typically well below 2 s). The measuring client (a laptop polling `/api/status`) adds its own delay at both ends: it reported "AP gone" 8 s after the close although the AP goes down 5.0 s after it (3 s client delay on a simple timeout), and "AP back" needs the client to see the beacon again, re-join the SSID (scan, associate, DHCP) and finish its next poll, which varies (6 .. 22 s in four rounds; a fixed firmware delay could not vary by 16 s). One firmware path could add to it: the 10 min level clock restarts on any single tick without the radio-awake evidence (e.g. a lock-gate latch after a 12 V outlier, which then needs the gate's clear hold); that would push the reopen by the time since that tick. 10w removes that exposure (below: only 3 s of level are needed, the rate limit is an absolute time) and reports the firmware's own part (`web.reopen_ms`, `web.ap_start_ms`) so the next test can separate it from the client delay.

### 0r.3 Fix (smallest, no safety rule touched)
- Permanent mode, close from the page (USER) while the car is radio-awake, 12 V not low, owner switch on: AP OFF after the 5 s grace, back by the normal level rule (`CN_WEB_LEVEL_REOPEN_MS` = 3 s of continuous radio-awake). Firmware time from the close request to the AP open decision: 8.0 .. 8.1 s, then `ap_start`; expected at the client: about 10 .. 15 s.
- Rate limit (`CN_WEB_USER_REOPEN_GAP_MS` = 30 s): after a USER close, neither the level nor a wake edge opens the AP earlier than 30 s after its previous open (`open_ms`, stamped at every open including the boot). A close 0 .. 22 s after a reopen therefore brings the AP back 30 s after that open; a close / reopen loop (anonymous client pressing the button at every reopen) runs at most every 30 s. A wake edge blocked by the gap is not lost: the level opens the AP at the end of the gap. Only the owner switch-on (BLE 0x24 mode 1 / 2) bypasses the gap (explicit owner action). The elapsed time is a uint32 difference: wrong only for 30 s once every 49.7 days of uptime, then the AP waits at most 30 s longer.
- Why near-immediate is right and not 60 s: the button is unauthenticated on the (by default open) AP, so a long hold is a lock-out any passer-by can trigger, and it protects nothing: the owner who really wants the Wi-Fi off uses the stored owner switch (BLE 0x24 mode 0), which no wake and no level overrides. The rate limit is what keeps a close loop from becoming a radio on/off flood.
- Kept: LOCKOUT (3 wrong tokens, windowed mode) keeps its own `CN_WEB_LOCKOUT_HOLD_MS` = 10 min of radio-awake level, counted from the lockout (AP down at once, no grace); 10v had cut this to 9 min 55 s by the shared constant, 10w restores 10 min (not shortened). Car asleep (also inside the park hold): the AP stays off until the next wake edge, exactly as before ("off until the next wake"). 12 V low (3 s): off. Owner switch off: off. The 10v deep-sleep hold still covers the short off window (grace + level / gap), so the adapter does not sleep while the car is awake; asleep / 12 V low / owner off sleep as before.
- `CN_WEB_USER_OFF_MAX_MS` is removed. The page (button text, cap 32,000 bytes) is unchanged: while the car is asleep the button still means "off until the next wake"; while it is awake it restarts the radio.

### 0r.4 Diagnostics (`GET /api/status`, `web.*`, RAM since boot)
- `reopen_ms`: ms from the last AP close request (page / lockout / any counted close) to the next AP open decision; 0 = no reopen since boot. Expected after a page close with the car awake: 8000 .. 8100 (30000 minus the time since the previous open when the gap applies).
- `ap_start_ms`: duration of the last successful AP start in the glue (Wi-Fi init + start + HTTP server).
- Unchanged: `ap_closes`, `last_close`, `level_opens`, `start_fails`.

### 0r.5 Tests
Host: `web_perm_page_close_is_a_radio_restart_while_awake` (variants: awake 8.0 .. 8.2 s; close at every reopen = loop every 30.0 .. 30.1 s; second close 40 s after a reopen = 8 s, at once after a reopen = 30 s after that open; asleep inside the park hold = off 1 h, then the wake opens at once; 12 V low = off 1 h, may sleep; owner off = off 1 h, may sleep; a wake edge inside the gap = opens at the end of the gap; a close 1 s after the boot = back 30 s after the boot; the deep-sleep hold never gaps while awake; `reopen_ms` / `ap_start_ms` in `/api/status`), `web_perm_level_reopen_while_awake` (a: page close back after the 3 s level; g: LOCKOUT exactly 10 min), `web_perm_page_close_hold_keeps_the_adapter_awake_until_the_ap_is_back` (variant 0 now: back 8 s after the close, no sleep), `check_web.sh` WEB-11 (the glue stores `ap_start_ms`). `scripts/mutation_10w.sh` (14 mutations). `mutation_10u.sh` (2) / (3) and `mutation_10v.sh` (5) now target the lockout hold (the page-close hold they guarded no longer exists by design).

## 0s. Changes of 10v against 10u (Wi-Fi: the page close no longer ends in a deep sleep; 0x84 root cause documented; diagnostics; NO new opcode, NO layout change, NO wire change, protocol minor stays 1)
Version `0.3.0-10v` (bench `0.3.0-10v-BENCH`). The lock gate `car_locked_or_sleeping` (0v), the stop rules, the OTA gate, the request spacing, the 0x04 state rule, "radio OFF when the car is asleep or the 12 V is low": unchanged. The adapter sends nothing more to the car.

### 0s.1 DEFECT 1: AP back only after 10 min 28 .. 35 s with reset_raw 8 / wake_cause 2 (car test 10u, two rounds), root cause
The restart was a DEEP SLEEP and its timer wake, not a crash and not the user-off timer:
- `sleep_why` of the first return = 950735877 = 0x38AB1405: transition T5 (quiet), bit 0x400 quiet-sleep grace set, bit 0x1000 timer wake armed, 12 V 14507 mV, no hold, no UV guard.
- Page close (`POST /api/close`) -> AP CLOSING (5 s grace, `CN_WEB_GRACE_MS`) -> OFF. The glue hold (`ota_glue_set_web_hold(want)`, `main/ota_web.c`) was exactly "AP wanted", so it ended with the AP. `main/main.c` (owner loop, "s_ap_hold_prev && !wh") then calls `cn_fsm_defer_quiet_sleep`: the QUIET deep sleep (T5, `cn_adapter_fsm.c step_asleep`) is allowed `CN_QUIET_SLEEP_NO_BLE_MS` = 600 s after the hold ended. The CAN bus of the parked ID.3 is silent (`bus_fps` 0, `bus_quiet_ms` grows from boot), so the quiet condition is true.
- The 10u level rule (`perm_tick`, `CN_WEB_USER_OFF_MAX_MS` = 10 min of continuous radio-awake after a page close) started at the same instant (end of the grace). Both timers end at close + 5 s + 600 s. The core won the race: it slept (`hal_deep_sleep`, car image: `CONFIG_CARNAV_WAKE_TIMER_VOLTAGE_POLL`, `CARNAV_WAKE_POLL_PERIOD_S` = 10), woke 10 s later by the timer (reset_raw 8, wake_cause 2, uptime 12..18 s, counters in RAM reset: `level_opens` 0) and the boot opened the AP. Timeline check: close 15:58:39 -> sleep about 16:08:49 -> boot about 16:08:56 -> seen 16:09:14; round 2: close 16:37:06 -> boot about 16:47:22 -> seen 16:47:34. Nothing else produces a restart there: no panic / watchdog (reset_raw would be 4..7, sleep_why 0).
- A run with the AP never closed stays up because the hold "AP wanted" lasts as long as the car is radio-awake: the sleep was never due. So 10u was correct for the AP and wrong for the sleep.

### 0s.2 Fix (smallest, no safety rule touched)
- New `cn_webwin_sleep_hold()` (`cn_web_core.c`): the deep-sleep hold is "AP wanted (ON or CLOSING)" OR "AP OFF because of the page close / lockout while the radio-awake level clock runs" (`lvl_cand`, not while the 12 V is low, not with the owner switch off). `ota_web.c` passes that to `ota_glue_set_web_hold(hold)` under the web lock. Effect: after a page close with the car awake and 12 V >= 12 V the adapter does NOT go to deep sleep during the hold; the level rule reopens the AP; the hold continues as the normal "AP wanted" hold. No restart.
- When the car is asleep (level clock off), the 12 V is low (3 s), or the owner switch is off: no hold, the adapter sleeps exactly as before (host test, variants 1 .. 3).
- `CN_WEB_USER_OFF_MAX_MS` = 10 min minus the 5 s closing grace: the AP is back 10 min after the page close at the latest (was 10 min 5 s).
- `GET /api/status`: `adapter.wake_reason_text` ("power-on", "software restart", "panic (crash)", "interrupt / task / other watchdog", "brownout", "deep sleep, woke by the timer", "deep sleep, woke by CAN / voltage") and `adapter.sleep_reason` (decoded `sleep_why`, kept in RTC memory over the sleep; "none ..." after a power-on / crash), next to the numeric `reset_raw`, `wake_cause`, `sleep_why` (unchanged).

### 0s.3 DEFECT 2: 0x04 answered ATT 0x84 although the app saw a running batch (app 16e, car test 10u): root cause and what the app must do
Exactly which firmware condition gives 0x84 for a 0x04 (`cn_codec_ctl.c`, `CN_CTL_OP_REQUEST_DTC`): the adapter state is NOT 2, 3 or 4 and no read of the app is outstanding (state 1 = rest, 0 boot, 5 sleep, 6 fault), or the lock gate is closed (Status byte 14 != 0). In the 10u log it is state 1 with the gate open. Nothing else (no lease renewal, no `[0x01]` while running, no second ECU) can produce it: a `[0x01, p]` while a batch runs only renews the lease and never restarts the state machine (the state stays 3); a 0x04 for another unit while a read of the app is outstanding supersedes it (accepted).
Why state 1 arrives about 4 s after the start write: a batch reads only the rows that are due (interval-honouring rule, 0u.1). With the app tapping every 5 .. 9 s nearly everything was read by the previous batch, so the new batch ends after about 1.7 s (`CN_STOP_BATCH_DONE`), state 2 follows for the 2 s of silent-bus quiet (`CN_T_QUIET_MS`), then state 1. Host test `batch_dtc_0x04_window_after_a_start_that_reads_nothing_new_closes_in_seconds` replays start -> state 3 (after 0.2 s) -> 0x04 every 100 ms: accepted from the start until 3.7 s, refused with 0x84 (state 1) from 3.8 s on. The five 10u refusals were written 3.9, 4.5, 6.9, 7.1 s after the start write of that unit (app log: "batch runs, unit N asked" came ~1 s after the start, but the write itself left the app 3 .. 5 s later, behind its own GATT queue: [0x01] write, Status reads, 500 .. 1000 ms connection interval while the adapter is idle). The firmware cannot prove WHERE the 3 .. 5 s went; the window arithmetic alone proves that a write landing later than about 3.7 s after the start meets state 1.
Not relaxed (the 10r rule: a 0x04 in the rest state must never start CAN traffic on a car that may be locked / asleep). What the app must do:
1. Send the 0x04 within about 3 s of the START WRITE (not of the Status): do not queue it behind Status reads, keep-alives or notification set-up; give the 0x04 priority in its GATT queue, and send the batch start and the 0x04 back to back (the adapter takes a 0x04 in state 3 and 2 and starts its own batch when none runs).
2. A 0x84 with byte 14 = 0 means "rest state": answer with `[0x01, p]`, wait for the NEXT Status with state 3 and write the 0x04 at once (what 16e does), never a plain retry.
3. `[0x01, p]` while a batch runs is fine (lease only). `0x83` on `[0x01]` is the 1 s spacing: never send two batch starts less than 1 s apart.
4. New diagnostics: `GET /api/status` `ble.ctl`: `n84` / `n83` (Control writes refused by the parser since boot) and `last84` = "op 0x04 st 1 stop 11 age 3900 ms job 0 lock 0" (op, adapter state, last stop reason number `cn_stop_reason_t`, ms since that stop, read outstanding, lock gate). The next test shows directly whether `age` is above 3.7 s (the write was late).

### 0s.4 Tests
Host: `web_perm_page_close_hold_keeps_the_adapter_awake_until_the_ap_is_back` (awake: no sleep, AP back within 10 min of the close, `level_opens` 1; asleep / 12 V low / owner off: sleeps as before), `web_status_json_restart_and_refusal_diagnostics`, `batch_dtc_0x04_window_...` (above), glue `ble_control_refusals_are_counted_and_the_last_0x84_is_recorded`, `check_web.sh` (glue hold = want OR `cn_webwin_sleep_hold`), `scripts/mutation_10v.sh` (11 mutations).

## 0t. Changes of 10u against 10t (Wi-Fi AP reopens by LEVEL while the car is awake; diagnostics in /api/status; NO new opcode, NO layout change, NO wire change, protocol minor stays 1)
Version `0.3.0-10u` (bench `0.3.0-10u-BENCH`). The lock gate `car_locked_or_sleeping` (0v), the stop rules, the OTA gate, the request spacing: unchanged. The adapter sends nothing more to the car (radio / web logic only).

### 0t.1 Defect (10t car round 2026-12-16, B7)
The adapter AP `CarNav-9E42` was gone while the car was awake (12 V 14.5 V, lock gate open); it came back only after the adapter lost power (uptime 31 s, `reset_raw` 1). The same symptom was seen in the lock-detection round 2026-12-14.

### 0t.2 Root cause (code, `components/cn_web/src/cn_web_core.c`, `perm_tick`)
The permanent-mode AP was opened **only on the rising edge** of the radio-awake signal (`rise = awake && !awake_prev`, or an owner switch-on). Every close that consumes the edge while the car then stays awake leaves the AP OFF for as long as the car stays awake (hours): nothing in the tick looks at the *level*. A power-on boot opens the AP (`held_at_boot`), which is why a power cycle "fixed" it. Paths found by reading the code:
1. **Close from the page** (`POST /api/close`, button "WiFi off until the next wake", unauthenticated on the open AP, `cn_web_http.c`): reason USER, the edge is deliberately kept consumed. With the car awake for the rest of the day there is no next edge. **This is the confirmed mechanism of the defect** (the 10t page offers exactly this button; whether it was pressed in the round is not in the logs: the logs available contain no `AP close` line).
2. 3 wrong tokens (LOCKOUT): same rule (windowed mode only in practice).
3. A missed / swallowed edge of any other kind (e.g. a close by the park hold or a low 12 V whose `awake_prev` handling fell on a tick where the awake input was already true): same, no recovery.
4. Failed AP start (`ap_start` in `main/ota_web.c`): was retried every 30 s forever (no give-up), so not a permanent loss, but slow and invisible. Now back-off 2, 4, 8, 16, 30 s and a counter.
5. NOT a cause: the 12 V-low close (3 s debounce, edge kept, 10r F1/F2), the park hold (300 min of NOT awake), the owner switch OFF (stored setting, by design never reopened by a wake).
Candidate that cannot be excluded from code and logs alone: the Wi-Fi driver stopping by itself with `s_ap_up` still true (no WIFI_EVENT handler exists). The new diagnostics below tell the cases apart on the next occurrence.

### 0t.3 Fix (level-based check, smallest change)
In `perm_tick`, state OFF, after the existing rules (low 12 V and the owner switch OFF return first, unchanged):
- `level` = the radio-awake input has been true **continuously** since `lvl_since` while the AP was OFF and the 12 V is not in the low candidate state. It opens the AP like a wake edge.
- Hold time: `CN_WEB_LEVEL_REOPEN_MS` = 3 s for every reason except USER / LOCKOUT; for a close from the page (USER) or LOCKOUT `CN_WEB_USER_OFF_MAX_MS` = **10 min** (documented maximum of "WiFi off until the next wake" while the car stays awake). A real wake edge (asleep, then awake) still opens it at once, earlier than the maximum.
- Radio stays OFF when the car is asleep or the 12 V is low (the level needs awake, and `low` returns first): no change in battery behaviour. The owner switch OFF (BLE 0x24 mode 0, stored) is never overridden.
- `main/ota_web.c`: a failed AP start is retried with back-off 2, 4, 8, 16, 30 s (was a fixed 30 s), reset after a successful start.
- The page (cap 32,000 bytes) is unchanged.

### 0t.4 Diagnostics (`GET /api/status`, `web.*`, RAM since boot)
`ap_closes` (AP closes), `last_close` (sticky name of the last close reason; "open" = none yet), `level_opens` (reopens by the level rule, i.e. without a wake edge), `start_fails` (failed `ap_start`). A defect with `level_opens` 0 / `start_fails` 0 / state `off` while awake after 10 min would point to the driver candidate above.

### 0t.5 Tests
`web_perm_level_reopen_while_awake` (test/web/test_web.c): page close holds < 10 min then reopens; real wake edge reopens earlier; missed edge opens after 3 s; asleep 1 h and 12 V low 1 h stay OFF; owner OFF stays OFF for 1 h awake; LOCKOUT hold; counters. Mutations: `scripts/mutation_10u.sh` (10, all killed).

## 0u. Changes of 10t against 10s (DRIVING read order; 0x84 of the rest state explained; NO new opcode, NO layout change, protocol minor stays 1)
Version `0.3.0-10t` (bench `0.3.0-10t-BENCH`). The lock gate `car_locked_or_sleeping` (0v), the stop rules, the OTA gate, the 500 ms request spacing and the 10r state rule of the 0x04 are unchanged.

### 0u.1 Order of the reads in a DRIVING batch (`cn_poller.c`, `drive_rank`)
- Profile 2 (DRIVING, the EV-trip set the app asks while navigating) reads its DIDs in this order: **SOC 028C, speed F40D, (HV voltage 1E3B, HV current 1E3D: not in the DRIVING set, ranked for the case they are added), range 2AB6, energy content 2AB8, odometer 295A, outside temperature 2609, battery temperature max 1E0E, min 1E0F.** Before, the order was the table order starting after the last DID read (the odometer first in the car log). The set is unchanged: the same 8 DIDs, each once per batch, the same intervals; only the order of the 8 requests changes (at 500 ms each: SOC about 0.5 s, speed about 1 s after the batch starts).
- SOC stays first on purpose: the first request of a batch is the one whose negative answer stops the batch (10r, `CN_STOP_FIRST_NRC`); the SOC is on the same ECU (BMS) and always answered.
- DASHBOARD (1) and CHARGING (3) keep the old order (host test pins the first two reads of the dashboard batch).
- **The app does not depend on the batch order**: the Vehicle Data records are keyed by signal id (`cn_vdata_next` walks the ids), the app maps by id; no byte of any notification moves.
- HV voltage / current are NOT read in DRIVING (interval 0 in that column of the table; `HV_POWER` is derived from them). Adding them would add two 0.5 s requests per batch and a new DID in that set: not done (request to the owner).
- Batch scheduling, no avoidable adapter idle time: a `[0x01, p]` write is picked up by the owner task within one 100 ms round, the core goes rest (1) -> awake (2) -> polling (3) in two ticks and the first CAN request leaves 4 ms after the state change (10s car log 11:17 to 11:18: state 1 -> 2 at t=461.257 s, 2 -> 3 at 461.357, first request at 461.361). Between two batches the adapter waits for nothing: the stop `CN_STOP_BATCH_DONE` leaves polling within one tick after the last answer, and nothing holds a new request (`gap_until` of the last request is long over). The 4 to 6 s of rest between the batches seen in the car log (455.9 to 461.3 s, 472.6 to 477.2 s) were the APP not asking yet (the 1 s spacing between two `[0x01, p]` counts from the previous request, accepted while a batch runs). Not changed: the 500 ms spacing between two requests (id3esp32obd2: odd answers when faster, 1E3D / 1E32 got no reply at 100 ms).

### 0u.2 0x04 answered with 0x84 although the gate is open (10s car test 2026-12-16, root cause)
Observed: Gateway -> Cluster -> Battery taps 5 s apart; the Battery request was refused with ATT 0x84 three times (retries 3.7 s and 9.5 s after the tap), 12 V 14.7 V, charging 9.8 kW, byte 14 of Status = 0; a Battery request 1 s after the Gateway worked.
Cause (not a bug; the 10r rule of section 0v.3, reproduced by the host test `codec_control_dtc_0x84_in_the_rest_state_between_batches_with_an_open_gate`): every request is ONE batch. A fault-code read that was answered ends its batch; the core then rests in **adapter state 1** (the car image has a silent bus, state 1 is also the rest between batches). Since 10r a `0x04` in state 1 is accepted only while a read is still outstanding (supersede); the UDS-awake evidence is not a permit and a fault-code write never asks for a batch itself (the alarm incident: a write must not poke a car that may be locked / asleep, and the 12 V gate cannot see a locked CHARGING car). The 10s car log (b-log.txt, dlog) shows the batches ending with `stop 0xb` and `state 0x302 / 0x201` at 455.757 s, 472.457 s, 488.257 s and the rest state until the next batch (5.4 s, 4.7 s, ...), and the 0x84 at phone time 11:17:47.9 (about t = 457.8 s), 11:18:19.5, 24.5 and 29.4 fall inside such rest phases (clocks aligned on the Cluster read: phone 11:17:44.2 = adapter t 454.1 s). With the app not opening a batch, every retry meets state 1 again; the 3 retries could never succeed. The write 1 s after the Gateway worked because the Gateway's batch still ran (state 3). The lock gate is not involved (a closed gate gives 0x84 too, but then byte 14 is not 0 and `[0x01, p]` is refused as well).
Decision: NOT relaxed (it would let a fault-code write start CAN traffic on a car the adapter cannot prove to be awake: part of the 10r safety rules).
What the app must do: a 0x04 is only sent while a batch runs or a read is outstanding. For a unit tap in the rest phase send `[0x01, p]` first (p = 1 DASHBOARD; accepted with the gate open, 1 s spacing from the previous `[0x01, 1..3]`), wait until Status shows the batch (adapter state 3, `poll_profile` not 0; about 0.2 to 0.4 s) and then send the `[0x04, ecu]`; a 0x84 on a 0x04 with Status byte 14 = 0 means "no batch running": answer with the `[0x01, p]` step, never with a plain retry (each refusal counts to the ten-rejects rule). While the 0x04 read runs keep sending an accepted write at least every 5 s (the lease, 0y item 3).

## 0w. Changes of 10s against 10r (web page, explicit refusals, one BLE spacing; NO new opcode, NO layout change, protocol minor stays 1)
Version `0.3.0-10s` (bench `0.3.0-10s-BENCH`). The lock gate `car_locked_or_sleeping` of 10r (section 0v) is unchanged and still blocks every request path; nothing of the safety rules is relaxed.

### 0w.1 BLE: the 0x02 keep-alive has its own 1 s spacing (was 2 s)
- `[0x02]` (REQUEST_SNAPSHOT: cache only, no CAN frame) is refused with **0x83** only when the previous ACCEPTED 0x02 is less than **1000 ms** old (was 2000 ms). A refused write never moves the timer. The timer is the 0x02's own: it is not shared with the 0x03 (2 s), 0x04 (5 s) or `0x01 profile` (1 s) timers, so a cell chunk / fault-code request never makes a keep-alive late and a keep-alive never delays them (host test: 0x02 at +0, +1000, +2900, a 0x03 at +3000, 0x02 at +3900 and +4900: all accepted).
- Unchanged: the generic limit (at most 5 Control writes per second, any opcode), the ten-rejects-in-10-s link drop, the 5 s app lease (every ACCEPTED write renews it), `0x02` passes while the gate is closed (cache only), OFF / STOP_JOB always pass.
- Why: in the 10r test the cell check was cut once by `opcode 0x02 status 0x83` while the adapter's chunk job ran (announce log 11:48:44, `h6b`). The only 0x83 a 0x02 can get is this spacing (the generic limit needs 6 writes in 1 s), so an app timer of exactly 2.0 s with BLE jitter (a write 1.99 s after the previous) is the probable cause; the cause was NOT observed on the adapter. A keep-alive every 2.0 s or 2.5 s now always passes; the app's retry is still fine. The text of 0y item 3 ("0x02, 2 s spacing: send it every 2.5 s") now reads: 1 s spacing, every 2 s to 2.5 s is fine.

### 0w.2 Web page (`/app.js`; the page cap of 32,000 bytes is NOT raised: 31,884 bytes; texts of the Update / Log / Bluetooth sections were shortened to make room)
- **12 V tiles.** The values were always delivered (`/api/values`: V12_CAR, V12_SOC_EST, V12_TEMP, V12_CURRENT stay stored and are shown stale with their age between batches); what the page could not show was a 12 V reading while the car had never been read since boot (all four are then a dash). The page now fills the **12 V battery** tile (Car tab and Battery card) with the adapter's own 12 V (`V12_ADAPTER`, always fresh, same value as `adapter.v12_mv` of `/api/status`) while V12_CAR has no value: dimmed, note `at the adapter`. A V12_CAR value (fresh, or stale with its age) always wins. 12 V charge, temperature and current have no adapter equivalent: they stay a dash with `not read yet` until a batch has read them (`2AF7` of the 710 ECU, dashboard batch). The Car tab's signal list (`TL`) is unchanged (app / web Car tab check stays green). A missing signal in the document no longer raises a script error on the Battery tab.
  - The real cause of the empty tiles seen in 10q could not be reproduced on the bench: the 10q page was replaced by the fixed-height tiles of 10q/10r after that test. If the 12 V charge / temperature tiles are still empty on the car with a batch that has run, send `GET /api/values` (states and ages of the four 12 V signals) from that moment.
- **Cell check text.** The line under Check follows the ADAPTER's state: it is refreshed every 2 s while the Battery tab is open and no check of this page runs; it is rewritten only when the adapter's state or count changes. A new state (idle, a job started by the app) replaces `Stopped: N / 108 read (partial)` within 2 s. After the Stop button the line says `Stopped` and, about 0.7 s later, `Stopped: N / 108 read (partial)` with N the adapter's count (it was computed on the page from a grid that still held the cells of an earlier partial: 74 instead of 54). A restarted check (the adapter's count falls) no longer merges the cells of the old partial into the grid.
- **Fault-code line.** Leaving the tab while a read runs leaves `Choose a control unit` and no selected unit (was a leftover `Stopped`).
- **Refusals with a reason.** The page text for every `why` the routes answer: `car_asleep` = `Car not ready (asleep)`, `car_locked_or_sleeping` = `Car locked or asleep (12 V low)` (new), `busy` = `Another read runs`, `rate` = `Too fast, wait`, `no_poller` = `Not available`, `ota` = `Update running`. They show under the fault-code buttons (`Battery: Car locked or asleep (12 V low)`), under Check, and in the message line for Start.

### 0w.3 Web routes: nothing accepted and dropped (no firmware logic change; tests added)
- With nothing polling and the core asleep, `POST /api/dtc?ecu=0|1|2` and `POST /api/cells/check` answer **409** `{"ok":false,"why":"car_asleep"}` at once and queue nothing (host test, all three units and cells); with the lock gate closed the answer is `car_locked_or_sleeping` (the gate wins over `car_asleep`); a running job answers `busy`; the rate limit answers 429 `rate` (page: retries up to 6 s, then `Too fast, wait`). The 10p behaviour "both requests answer ok:true but nothing is sent" came from the 60 s UDS-awake evidence and 12 V >= 13 V in the guard; both were removed in 10r (section 0v.3) and are not counted.
- Unchanged: a job accepted with the car awake that finds no polling session within 3 s (`CN_WJ_SESSION_WAIT_MS`) ends as `failed` with no NRC; the page shows `read failed (no answer)` (fault codes) or `Check failed` (cells). This is the only way left to see no answer, and it is not a refusal at request time.

## 0v. Changes of 10r against 10q (the car_locked_or_sleeping gate, stop rules on the answers, web awake rules, Wi-Fi wake edge; ONE new wire byte: Status byte 14; NO new opcode; protocol minor stays 1)
Version `0.3.0-10r` (bench `0.3.0-10r-BENCH`). Incident: the car alarm sounded when the car was locked while the app polled (H3), and with a locked car `POST /api/poll` and `/api/cells/check` were accepted and the car answered for about 25 s (C5).
Analysis: `C:\dev\my\car-locked-detection-2026-12-14.md`, `C:\dev\my\ignition-lock-dids-2026-12-14.md`, `C:\dev\my\wifi-wake-review-2026-12-14.md`. The lock is NOT visible on the OBD CAN bus (no foreign frame ever); the only passive signal is the adapter's own 12 V.

### 0v.1 The gate `car_locked_or_sleeping` (adapter millivolts; all levels are constants in `cn_config.h`)
- **Blocked** (every request refused, a running batch stopped at once) while ANY of: no valid 12 V reading (no sample yet, ADC fault: fail closed); the reading is below **13,700 mV**; the reading fell by MORE than **1,000 mV** within **30 s** from the last reading at or above 14,000 mV; the latch set by one of these is not cleared yet.
- **Latch**: cleared only after **2 s** of readings at or above **14,000 mV**. Readings between 13,700 and 14,000 mV keep the last decision. A returning reading after "no reading" also needs the 2 s.
- The gate is a BLOCK only, never a permit: a request still needs the owner's permit (app request / web Start) and passes every other rule. It does not catch the first 5 to 10 s after a lock (the 12 V lags) and it cannot see a locked car that charges (14.9 V).
- **Charging exception**: the 12 V block is bypassed while fresh evidence of AC charging exists: the derived CHARGE_POWER read by the poller is at least **1 kW** and was received within the last **10 s**. A later read below 1 kW withdraws it at once. The bypass never covers a missing 12 V reading. (Measured: charging at 6.5 to 9.8 kW 14.7 to 14.98 V at the adapter; the charger's idle phases, 0.3 kW, about 13.2 V look like the locked plateau.)
- **What the app sees**
  - Status byte **14** (was reserved 0, an app that ignores it is unaffected): `0` gate open, `1` 12 V low, `2` 12 V fell / not recovered yet, `3` no 12 V reading. Nonzero = every request is refused. Byte 15 stays reserved 0. `v12_mv` (bytes 4..5) is unchanged.
  - A running batch ends at once with stop reason `CN_STOP_V12_OFF` (no 1 s drain, no frame after the tick that sees it): `poll_profile` goes to 0, `GATE_OPEN` to 0.
  - Control: **0x84 (ATT error STATE)** for `0x01` with a profile 1..3, `0x03` and `0x04` (also a `0x04` that would supersede a running read). No timer moves, but a refusal counts to the ten-rejects rule: do not retry in a loop, wait for byte 14 to become 0 (and a touch). Always accepted: `0x01 0x00` (OFF), `0x05` (STOP_JOB), `0x02` (snapshot, cache only), `0x23`, `0x24`, `0x20`..`0x22`.
  - A request that is already queued when the gate closes is withdrawn (profile OFF) and never opens late when the 12 V returns.
- **Web**: `POST /api/poll` (plain Start included, `p=dash` and `p=chg`), `POST /api/cells/check` and `POST /api/dtc` answer **409** `{"ok":false,"why":"car_locked_or_sleeping"}`; a bad value is still 400 first. `POST /api/poll/stop` and `POST /api/job/cancel` always pass. `GET /api/status`: `adapter.car` reads `locked/asleep (12 V low)` (or `no 12 V reading`) while the gate is closed, and `adapter.lock_gate` is `true` / `false`; `adapter.v12_mv` as before. The page text for an unknown `why` is the generic "Refused (409)".
- The bench image reports 12.6 V (USB power): the gate is closed there, nothing can be polled on the bench.

### 0v.2 Stop rules on the answers
- **2 consecutive timeouts** (an ISO-TP error counts as a timeout) on an ECU that answered earlier since boot (a positive or a negative answer) stop the batch (`CN_STOP_ECU_SILENT` = 12, no drain). The OBC (request id 0x744) is exempt: it is silent without a charge session.
- **Any NRC other than 0x78 on the FIRST request of a batch** stops it (`CN_STOP_FIRST_NRC` = 13). Later NRCs only skip the DID as before. The existing skip rules (3 timeouts: ECU skipped 5 min, 5 in total: backoff) are unchanged.
- No sentinel DID, no new ECU, no new DID.

### 0v.3 "Car awake" for the web
- `cn_web_car_awake` (the request guard, 409 `car_asleep` for `p=chg`, cells and fault codes) = the core's awake state, OR a poll runs, OR the gate is open, OR >= 2 foreign frames/s. It NO LONGER counts 12 V >= 13.0 V (the locked car rests at 13.2 V) and NO LONGER counts the 60 s UDS-answer evidence. That evidence (`adapter.car` "awake, parked" after any positive answer) is status text only: it opens no guard and no permit, also not the BLE `0x04` in the rest state 1 (that now needs a read already outstanding, else 0x84).
- Consequence: `p=chg`, cells and fault codes from the web need a running batch (or the core in an awake state); between two batches of a plain Start they can answer `car_asleep`.
- **Radio only** (`cn_web_car_awake_radio`): the Wi-Fi window (AP wanted, park hold) and `web.car_awake` also count "DC/DC on" = valid 12 V reading, a car seen since boot and the lock gate OPEN (14.0 V for 2 s). It is not a permit for any request.

### 0v.4 Wi-Fi window: wake edge and 12 V debounce
- The AP closes on low 12 V (below 12.0 V) only after **3 s** of continuous low (was: one sample; outliers of 0.7 to 1.7 V were seen 3 times in 24 min).
- A close by low 12 V or by the park hold no longer swallows the wake edge: if the car is awake again during the 5 s grace or while the 12 V is still low, the AP comes back at the first tick after the grace. A close from the page and the owner switch keep their rule (below).
- The AP close writes one warning line: reason and the 12 V at that moment (`AP close: reason ..., 12 V ... mV`). `GET /api/status` already carries `reset_raw`, `wake_cause`, `sleep_why` and `web.*` (close_reason).
- **Stored OFF (0x24 mode 0) NEVER comes back by a car wake or a power-on.** Only `0x24` mode 1 or 2 or the replug gesture (2 replugs = on once, 3 = web on and bond wiped) turn it on again. "Back at the next wake" applies ONLY to a close by the page's Close, by the park hold and by low 12 V.
- NOT in this build (open): raising the deep-sleep wake level `CONFIG_CARNAV_WAKE_V_MV` from 13,000 to 14,000 mV (F4 of the wake review): needs a cold / low-SOC car check first.

## 0z. Changes of 10q against 10p (web page only: fixed-height tiles; NO firmware logic change, NO wire / protocol change)
Version `0.3.0-10q` (bench `0.3.0-10q-BENCH`). Card-height review `C:\dev\my\card-height-review-2026-12-14.md`. The app needs nothing from this firmware for it.
- **Web page tiles.** Every tile of a grid has the SAME height at all times: three always-present single-line rows (label, value + unit, reserved note line), no wrapping, ellipsis at the end; the value size depends on the grid, not on the data, and steps down 100 / 85 / 70 % (measured in the browser) before an ellipsis. No tile is ever left out (a missing signal is a tile with a dash and "not read yet" / "press Start"). The note line shows the age first when a value is stale ("2 min ago · 12.6 A").
- Heights in CSS px (the same breakpoint as the app's wide layout, 600 px): phone 96 (pad 10, label 22, value 36, note 18); Car wide 86 (7 / 22 / 32 / 18, 3 columns); Charge and Battery heroes wide 112 (8 / 22 / 56 / 18, hero value 48); small tiles (More values, Battery pack and 12 V) 82 (8 / 20 / 28 / 18; the review table says 76, which does not add up: 2 x 8 + 20 + 28 + 18 = 82).
- Charge tab wording: "press Start" (was "press Start to read"). `'no data'` is no longer drawn as the number: the number is a dash.
- Contract text: `C:\dev\my\tab-contract-2026-12-10.md` 0b.

## 0y. Changes of 10p against 10o (CAN silence when the app is gone or silent; NO new opcode, NO layout change, protocol minor stays 1)
Trigger: the car alarm fired when the app stayed on the vehicle (EV) dashboard and the car was closed. The adapter now stops requesting CAN as soon as the app side is gone or silent. Version `0.3.0-10p` (bench `0.3.0-10p-BENCH`). **The app must send NOTHING new** for this firmware to work.

1. **OFF `[0x01, 0x00]` is always accepted.** No 1 s spacing (never 0x83 for it), no state refusal, and it does not move the spacing timer of a batch request (a request `[0x01, 1..3]` is still limited to one per second, measured from the previous REQUEST). It still counts to the generic limit (at most 5 Control writes per second, any opcode: the 6th is 0x83, also an OFF) and, when refused there, to the ten-rejects-in-10-s link drop. A bad argument (> 3) is still 0x81. The app needs no retry for the spacing any more.
   - The OFF is applied at the next 100 ms tick. If the running batch was requested over BLE it ends **at once**: no 1 s drain, no flow-control frame, no frame at all after that tick. (A web batch keeps the old rule: OFF still ends it, with the drain.) A full firmware request queue never drops an OFF.
2. **Link loss ends a BLE batch at once.** A clean disconnect or a supervision timeout (6 s with the box power cut: unchanged, the connection parameters are NOT changed) ends the BLE-requested batch at the next tick without drain, and cancels the BLE-started jobs (cell check, fault-code read, also a running one) and the batch a fault-code read asked for itself. Fixed defect: a 0x04 that found no polling session asked for a batch as a web poll, which survived a disconnect for 12 to 15 s; it is now a BLE batch (ends with the link and with the lease). A web page batch and a web-started job are not touched by a BLE disconnect.
3. **App lease (the dead-man).** A BLE-requested batch (started by `[0x01, 1..3]` or by a 0x04 that asked for its own batch) ends when **no Control write was ACCEPTED for 5 s** (`CN_APP_LEASE_MS`). The lease starts at the request, and every accepted write of ANY opcode (0x01 .. 0x05, 0x10, 0x20 .. 0x24) renews it; a refused write (0x80 .. 0x84) does not. The adapter ends the batch without drain and cancels the BLE jobs; an app that is still listening gets the usual notifications (cell chunk: partial block, `complete = 0`; fault-code read: `[ecu, 0x01, 0x00]`). A request that still waits for its polling session (qualify) when the lease is over is withdrawn (nothing opens late). The lease applies to BLE batches ONLY: a web batch (`POST /api/poll`) lives by the page's own posts and has no lease; a web Start while a BLE batch runs takes the batch over (no lease from then on). The 15 s batch bound (`CN_BATCH_MAX_MS`) is unchanged and still applies.
   - **What the app already sends is enough:** the profile ticker re-sends `[0x01, p]` every 2 s while it wants data (accepted while a batch runs: it renews the lease, does not extend the batch). The 1 s spacing between two requests must stay respected (2 s is fine).
   - **Only gap:** while a fault-code read (0x04, up to 12 s) or a cell chunk (0x03, up to 15 s) runs and the app does NOT re-send its profile, it must write something accepted at least every 5 s, e.g. `[0x02]` (REQUEST_SNAPSHOT, no CAN frame, existing opcode, 2 s spacing: send it every 2.5 s) until the answer arrives. If it sends nothing, the job is cut about 5 s after the last write. No keep-alive opcode was invented.
4. **Web page.** The page stops re-posting `POST /api/poll` while it is hidden: on `visibilitychange` (document hidden) it sends one `/api/poll/stop` and turns Start off (visible again: nothing restarts by itself, press Start); the poll loop also checks `document.hidden` before every post; `pagehide` (close, unload; best effort) stops it as before. The server side is unchanged: the adapter-side 5 s lease does NOT apply to web batches.
5. **Nothing is ever transmitted without a request.** None of the new paths sends a frame: they only stop. Host tests assert `tx_calls == 0` / an unchanged mock frame count after every new stop path.


## 0y. Changes of 10o against 10n (fast switching of the fault-code unit; NO new opcode, protocol minor stays 1)
Car test 10n: Gateway -> Cluster -> Battery quickly, Gateway, 1 s, Battery and Battery -> Gateway still failed (0x83 / 0x84 on the last 0x04). Root causes and the rules now:

| Rule for Control write 0x04 `[0x04, ecu]` | 10n | 10o |
|---|---|---|
| a read is outstanding (queued, waiting for its session, or running, not yet answered / cancelled) and a new 0x04 arrives | 5 s spacing, state rule | **always accepted, no spacing**: the adapter cancels the outstanding read itself (its late answer is ignored, the app gets `[old_ecu, 0x01, 0x00]` once if it still waited for it) and starts the new one. The last write wins. |
| STOP_JOB (0x05) while a read is outstanding | the read is cancelled, the 5 s spacing kept running | the read is cancelled and **its 5 s spacing is forgotten**: a 0x04 right after the STOP is accepted. A STOP with nothing outstanding does not touch the spacing. |
| previous read ENDED (answered, failed, timed out) and the next 0x04 comes within 5 s of the previous ACCEPTED 0x04 | 0x83 | 0x83 (unchanged; the timer is measured when the write ARRIVES at the adapter, a refused write never moves it) |
| adapter_state 2, 3, 4 | accepted | accepted |
| adapter_state 1 (listen-only / rest / car asleep) | 0x84 | **accepted only** (a) while a read is outstanding (supersede) or (b) with FRESH UDS-awake evidence: a positive UDS answer within CN_UDS_AWAKE_MS = 60 s (the source of Status car 'awake'; evidence only, nothing is sent to find out). Otherwise 0x84: a car without evidence is treated as asleep, a 0x04 never asks for a batch on a sleeping car. |
| adapter_state 0 boot, 5 adapter sleep, 6 fault | 0x84 | 0x84 (always) |
| generic limit 5 Control writes per second, ten rejects in 10 s | unchanged | unchanged (also bounds a flood of superseding 0x04) |

Why 10n failed (reconstructed from the car logs and the code):
- 0x83: the adapter measures the 5 s from the moment a 0x04 ARRIVES. While no polling runs the link is slow (connection interval 500..1000 ms, `ble_gatt_set_fast_connection`), so the first write can arrive up to about 1 s after the app sent it; the app's second 0x04, queued 5.3 s after the send of the first (after a STOP that had already cancelled the first read), arrived 4.4..5.0 s after it. A cancelled or superseded read kept its spacing.
- 0x84: the 10n app sent STOP_JOB and queued the new 0x04 for 5.3 s. The STOP of a read that had asked for its own batch cancels that batch; the car image has a silent bus, the quiet time runs at once, and the state falls to 1 (rest) within a tick. The late 0x04 found state 1 and got 0x84. (10o keeps that 0x84 unless a read is outstanding or the car answered a UDS request within the last 60 s; the app no longer sends the STOP, so the supersede case does not meet state 1.)
Version string `0.3.0-10o` (bench `0.3.0-10o-BENCH`).

App rule (2026-12-10o): the app sends the new 0x04 at once when its own earlier read is still unanswered (no STOP before it, no waiting); after a read that ended it keeps 6 s between two 0x04 (1 s margin for the slow link); a 0x83 or 0x84 of the LATEST selection is retried (twice, after the refusal hold) with that same selection, then the screen says "adapter busy or car asleep, try again" (never "no answer"); a `[ecu, 0x01, 0x00]` marker for the latest ecu that arrives 2.5 s or more after its write means "no polling session in 3 s" and is retried the same way; a running cell check is cancelled in the app (partial cells kept) and is never restarted by itself.

## 0x. Changes of 10n against 10m (NEW Control opcode 0x05 STOP_JOB; 0x04 state rule relaxed; protocol minor stays 1)

### 0x.1 Control opcode 0x05 STOP_JOB (NEW; 0x05 was unused)
`Control characteristic, 1 byte: [0x05]`, exact length 1 (any other length: ATT 0x80).

Rules:
- Accepted whenever the link is connected and secure (the same rule as every Control write). NO capability bit, NO adapter / car state condition, NO per-opcode spacing (the 2 s of 0x03 and the 5 s of 0x04 do not apply to it, and a STOP never moves their timers). It still counts to the generic limit (at most 5 Control writes per second, any opcode: the 6th is 0x83) and a rejected write still counts to the ten-rejects-in-10-s link drop.
- A firmware older than 10n answers 0x80 (unknown opcode): the app must treat 0x80 to a STOP as "not supported" and carry on.
- NEVER sends a CAN frame. It switches the poller job off (a request already on the bus cannot be unsent: its late answer is ignored). A batch that only this job asked for is cancelled as well.
- Idempotent: with nothing running or queued the write is accepted (ATT 0x00) and nothing else happens: no notification, no error, Status unchanged.
- A queued but not yet started 0x03 / 0x04 is dropped.

What stops and what the app is told (ATT result is always 0x00):

| Was running | Adapter state afterwards | Notification to the app |
|---|---|---|
| cell check (0x03 chunk) | cell state `stopped` (web code 4, `/api/cells` "stopped"); the cells already read are KEPT (`attempted`, `mv`), `complete=false`; the next 0x03 continues at the cursor | Cell characteristic: ONE normal block (same pages as a chunk end, page length 42, trailer) holding the cells read so far (unread = 0xFFFF), trailer `attempted` = cells tried, `complete` = 0. Sent only if the BLE app asked for the chunk. |
| fault-code read (0x04), running or still waiting for its polling session | slot cleared (`idle`, no codes), a late answer is ignored | DTC characteristic `[ecu, 0x01, 0x00]` (status 1 = failed, nrc 0 = no answer: the same frame as the 10m supersede) exactly once, only if the app was still waiting for that read. Never a second one for the same read. |
| both / nothing | as above / nothing | as above / none |

Example: app taps Back during a cell check: write `05` -> ATT 0x00; within about 0.1 s one Cell notification with `attempted = 37, complete = 0` (cells 0..36 filled where read); `/api/cells` shows `stopped`, 37 attempted. Later `03` resumes at cell 37.

### 0x.2 Cell job when the app leaves WITHOUT a STOP (10m result E1)
When the polling session ends under a running cell chunk (app Back with no cancel, BLE link lost, profile set to 0, batch cancelled) the cell state is now `stopped` with the cells read so far KEPT (`attempted`, `mv`, `complete=false`), NOT `failed` with `attempted 0` and all values null (cause in 10m: the session end called the failure path, which resets the pass). No notification is possible (the link is gone or polling is off); the next 0x03 continues at the cursor (a pass idle for more than 180 s still restarts at cell 0). Real failures (three failed cell reads in a row, a hard time bound, a car that went state-unknown) are still `failed`.

### 0x.3 When does 0x04 return 0x84 (root cause of 10m E2) and what happens now
Control write 0x04 `[0x04, ecu]` (needs the DTC_READ capability, else 0x80):

| Condition | Result |
|---|---|
| adapter_state 2 (car awake, passive), 3 (active polling) or 4 (charging polling) | accepted (10n; before: only 3 and 4) |
| adapter_state 0 boot, 1 listen-only / car asleep, 5 adapter sleep, 6 fault | ATT **0x84** (10n; 10o: state 1 only with a read outstanding or fresh UDS-awake evidence, see 0y) |
| less than 5 s after the previous accepted 0x04 | 0x83 (unchanged) |
| ecu not 0..2 | the poller refuses it, DTC notification failed (unchanged) |
| a fault-code read or cell check running or waiting | NOT refused: the old job is cancelled (nothing sent, late answer ignored; old DTC read gets `[old_ecu, 0x01, 0x00]`, an old cell check gets its partial block, see 0x.1) and the new read starts in the next owner step |

Root cause: the 0x84 was decided at WRITE time from the live adapter_state (must be 3 or 4). In the car image every request is one batch: when the previous fault-code read finished, its batch ended and the adapter fell back to state 2 (awake, between batches) within about a second. A 0x04 that arrived then (the app's second tap in a fast Gateway -> Cluster -> Battery sequence) was refused with 0x84 although nothing was wrong. In 10n the write is accepted in state 2 too; if no polling session runs the adapter asks for a batch itself (as the web page does: dashboard batch, only the user's permit rules) and waits at most 3 s for the session; if it does not come up, the app gets `[ecu, 0x01, 0x00]` (failed). 0x03 is unchanged (still 3 / 4 only, 0x84 otherwise). The 0x83 spacing still applied in 10n between any two 0x04 (a STOP did not change that); 10o: not when the previous read is cancelled by a STOP or superseded, see 0y.

Version string `0.3.0-10n` (bench `0.3.0-10n-BENCH`).

## 0y. Changes of 10m against 10l (NO BLE layout change, NO opcode change; protocol minor stays 1)

- **CHG_LIMIT_A (BMS DID 1E1B)**: decoder unchanged and confirmed (u16 x 0.2 A, 0.1 A units; the 12-08 captures give 0x0244 = 116.0 A idle, 0x004D = 15.4 A while AC charging; the car tests gave 0x0048 = 14.4 A, 0x003F = 12.6 A and 0x037E = 178.8 A). It is the BMS's present DC charge-current limit of the pack, which depends on the BMS state; it is NOT the wall-box (AC) limit and not constant. Plausible range is now 0..300 A (was 0..600 A); a reading outside is counted (`signals_invalid`) and never stored.
- **Cell check resume**: a cell pass now ages by its IDLE time (last cell read / chunk end / stop), 180 s, not by the time since its start. 10l restarted a resumed pass at cell 0 mid-run (attempted 83 -> 19) because the pass was older than 180 s since its start. A resumed check continues at the cursor; only a pass idle for more than 180 s (or a complete / failed one) starts again at cell 0.
- **`adapter.car` / `web.car_awake` follow real evidence**: the core remembers the time of the last POSITIVE UDS answer (any ECU). While the FSM is in "listen only, asleep" (the rest state of the silent-bus car between two batches, bus_fps 0) and such an answer is younger than 60 s (`CN_UDS_AWAKE_MS`), `adapter.car` is "awake, parked" (or charging / ready as the state DIDs say) instead of "asleep", `adapter_state` stays 'listen only, asleep', and `web.car_awake` is true; the values `note` says "no traffic on the CAN bus, but the car answered the adapter a moment ago (awake)". This is status only: the evidence never opens the gate, never creates a poll, never counts for the qualification or the permit, and the 12 V stop, the permit rule and the 409 `car_asleep` rules are unchanged; nothing is ever sent to find out. After 60 s without an answer (and with no bus traffic) the car reads "asleep" again: an awake car that nobody asks cannot be told from a sleeping one on this bus. Timeouts, NRCs and 0x78 are no evidence.
- **BLE fault-code request while a read runs** (there is no BLE cancel opcode): the running read is cancelled without a frame (a late answer is ignored), the app gets a DTC notification `[old_ecu, 0x01, 0x00]` (failed, no answer) for the OLD read, and the new request starts. Before 10m the second request overwrote the ECU, answered "could not start" and the old result was never notified; a web-started read in the slot is cancelled the same way.
- Version string `0.3.0-10m` (bench `0.3.0-10m-BENCH`).

## 0z. Changes of 10l against 10k (NO BLE layout change, NO opcode change; protocol minor stays 1; web JSON / page only; details and rules: `C:\dev\my	ab-contract-2026-12-10.md` sections 0, 0b, 0c)

- **"invalid" is never shown** (owner rule). `GET /api/values` never emits `"state":"invalid"`: JSON states are `fresh`, `stale`, `no_data`, `unavailable`; a stored INVALID entry is sent as `"state":"stale","text":null,"v":null,"age_ms":null`.
  The adapter no longer stores impossible readings (out of range, state outside the map, counter backwards): the previous value stays and ages to stale, or the signal stays no data. BLE: state byte 2 (INVALID) stays defined but is no longer produced.
- Root cause of "invalid kW" on HV power / Charging power: `derive_power` marked both INVALID whenever a fresh V (1E3B) or I (1E3D) arrived while the other was missing or read more than 1 s earlier (the two reads are 0.5..1.5 s apart, a batch can stop between them).
  Now power = newest valid V x newest valid I when read within 5 s of each other, otherwise the previous power is kept (stale). Cell delta / min-max cross checks no longer mark anything INVALID.
- **Web page display** (decimals, floor for odometer and energy totals, en dash ranges, labels, no wrapping of numbers, explained dashes): see contract 0b. `/api/values` text / v keep the full catalogue resolution.
- **NEW `POST /api/job/cancel`** (no body, no query, always allowed, sends nothing): stops the web cell check / fault-code read. `GET /api/cells` state gains `"stopped"` (pass kept, show as partial). `GET /api/dtc` after a cancel: `idle`, no codes. Contract 0c.
  INV-11 unchanged: no new CAN frame type; a cancel never sends anything (poller `cn_poller_cells_cancel` / `cn_poller_dtc_cancel` only switch the job off; a late answer is ignored).
- Version string `0.3.0-10l` (bench `0.3.0-10l-BENCH`).

## 0. Changes of 10j/10k against 10i (NO BLE layout change, NO opcode change; protocol minor stays 1; the web JSON gains fields; /api/values drops 4 signals, see 10k)

Car test of 10i passed; comparison with Car Scanner's own gateway scan: Car Scanner requests `19 02 AE` and gets 111 bytes = 27 records, our `19 02 0C` got 103 bytes = 25 records
(decoding identical byte for byte); the 2 missing were history-only codes (status 0x20: 26 30 BA and 22 40 73).
- The fault-code read (web job and BLE job, same poller code) now sends `19 02 AE` (single constant `CN_UDS_DTC_STATUS_MASK` in cn_uds_gate.h; the INV-11 whitelist accepts exactly
  `19 02 AE`, the old `19 02 0C` is refused; nothing else changed in the gate). Truncation at 31 records, `count` / `total` / `more` are unchanged.
- BLE: byte-identical layout. The DTC notification carries the raw ECU answer `59 02 <mask> {DTC[3] status}*` and the status byte is ALREADY in every record, so the app can decode
  it itself; nothing was changed. The notification is simply up to 27 records (111 bytes) instead of 25 for this gateway.
- `GET /api/dtc`: every code now reads `{"code","raw","status":<raw byte>,"active","pending","confirmed","warning","since_clear"}`: active = bit0 testFailed, pending = bit2,
  confirmed = bit3, since_clear = bit5 testFailedSinceLastClear, warning = bit7 warningIndicatorRequested (ISO 14229-1 DTC status byte). Active codes come first, in ECU order
  inside both groups. The answer ends `...,"count":N,"total":T,"more":false,"active_count":A}` (`active_count` = active codes among the `count` listed).
- Web page, Fault codes: two groups "Active now" (bit0) and "Stored", the raw status as hex (0x2F) next to each code and short texts (failing now, pending, confirmed, warning lamp,
  failed since clear); "first N of M shown" is kept.
- 10k (tab audit, web page / JSON only, see `C:\dev\my\tab-contract-2026-12-10.md`): `GET /api/values` lists **34** signals (was 38) in a new order: the Car tab first
  (01 02 05 14 06 07 0D 0E 11 12 10 15), then 08 09 0A 03 04 0F 16 17 19 1A..26. NOT listed any more: 0x0B CELL_T_MIN, 0x0C CELL_T_MAX, 0x13 CHARGE_STATE, 0x18 DRIVE_STATE (no DID on the
  real car; the ids stay reserved in the catalogue and on the BLE wire, `"enum"` no longer appears). The web page: Car tab without the Charging and cell-voltage tiles, Charging power next to
  HV power, "More values" = HV voltage, HV current, 12 V at the adapter only; Charge tab: Charging shows kW (0.0) with the note "Not charging", Charger shows 0.0 kW under 0.5 A, "press Start"
  for never-read values; labels as the app (Battery temp., Charge (real), Capacity (est.)); Cells "Not checked yet. Press Check." / "Checked <age>, N cells"; Fault codes "Choose a control unit".
- Version string `0.3.0-10k` (bench `0.3.0-10k-BENCH`).

## 0a. Changes of 10i against 10h (NO BLE layout change, NO opcode change; protocol minor stays 1; the web JSON gains fields; /api/values drops 4 signals, see 10k)

Cause analysis of the 10h car test (details in the release notes): the BLE side (Device Info, Status, Vehicle Data, Cell Block, DTC, Control, advertisement, error codes) is byte-identical to 10h.
The BLE DTC notification still carries the raw ECU answer `59 02 <mask> {DTC[3] status}*`. **Byte 2 is the ECU's DTCStatusAvailabilityMask** (ISO 14229-1), not an echo of the
requested mask 0x0C: the car's cluster and gateway answer 0xFF. Do not compare it with 0x0C. A list longer than 31 records (125 bytes, the ISO-TP buffer) is cut to its first 31
whole records on BLE (no flag there); the web answer says `more` and `total`.
- Cell check: the pass is no longer reset when the FSM passes through "listen only, asleep" between two chunks (10h: back to 0 after every chunk, "Check stopped").
- Fault codes: the availability mask is accepted whatever its value (empty answer `03 59 02 FF` = ok, 0 codes); `7F 19 78` response pending is waited for (every pending frame
  restarts P2* = 5 s, at most 8 pending frames, overall cap of the read 12 s, never a second request); a reply longer than the buffer is cut (first 31 records) and flagged.
- `GET /api/dtc` now ends `...,"codes":[...],"count":N,"total":T,"more":false}` (`total` = records the ECU announced, `more` = the list was cut).
- `GET /api/status` adapter: `reset_raw` (esp_reset_reason(): 1 power-on, 3 software, 4 panic, 5 interrupt WDT, 6 task WDT, 7 other WDT, 8 deep sleep, 9 brownout) and `sleep_why`
  (why the deep sleep BEFORE this boot was entered, 0 = none; bits 0-7 transition id 3 boot check / 5 listen-only / 13 fault, 0x100 sleep requested, 0x200 held awake,
  0x400 quiet-sleep grace active, 0x800 undervoltage guard, 0x1000 timer wake armed, bits 16-31 the 12 V reading in mV). `wake_cause` 2 (timer) with `reset_raw` 8 = the adapter
  slept and woke by its timer: it was NOT a crash. A panic / watchdog restart shows `reset_raw` 4..7 and `sleep_why` 0.
- `GET /api/status` ble gains `link`: `connects, failed, disconnects, short` (links under 1 s), `last_reason` (NimBLE disconnect reason, 0x200 + n = host error), `last_fail_status`,
  `last_ms` (length of the last link), `itvl` (1.25 ms units), `latency`, `timeout` (10 ms units), `adv_age_s`. Diagnostics only; each connect / disconnect is also an info log line.
- Deep sleep rule (changed): the quiet deep sleep (10 min without foreign bus frames, counted from boot on the silent bus of the car) is not taken for one more quiet period after the web
  hold ended (Wi-Fi switched off, park hold over) and not while a web / BLE cell check or fault-code read is running or queued. A sleep REQUEST (Control 0x22) and the undervoltage
  sleep are unchanged. 10h: switching Wi-Fi off after 10 min of uptime put the adapter to sleep within a second (timer wake 15 s later, looked like a restart).
- Version string `0.3.0-10i` (bench `0.3.0-10i-BENCH`).

### web.car_awake and the 409 car_asleep guard (documentation only, behaviour unchanged in 10i)
(10r: SUPERSEDED, see section 0v.3: the 12 V term and the 60 s UDS evidence are gone from the request guard; `web.car_awake` now also counts the lock gate being open, for the radio only.) `web.car_awake` = `cn_web_car_awake(env)` = the core says awake, OR a poll runs, OR the gate is open, OR >= 2 foreign frames in the last second, OR **12 V >= 13.0 V**
(`CN_OTA_V12_RUNNING_MV`: DC/DC on, "car running or charging"). `adapter.car` ("asleep") is the core's own judgement (bus-based; since 10m also a UDS answer within 60 s, see section 0y), which on the ID.3's silent diagnostic bus stays "asleep" between answers
also while the car charges (bus_fps 0). So with the car plugged in and charging (14.9 V) `web.car_awake` is true and the new POST endpoints do NOT answer 409 `car_asleep`; the guard only
refuses on a car that is really off (12 V below 13.0 V, no frames). It therefore protects the 12 V battery of a parked car, not "a car in sleep mode while charging".
Options (NOT implemented, owner decision): (a) keep as is (charging = awake: reading is harmless, the DC/DC runs); (b) additionally refuse when the charge state DID says "not charging, not
driving" for N s; (c) a "car locked" input from the app; (d) a 12 V window (e.g. refuse above 13.0 V only after N minutes without any drive/charge DID answer).

## 0h. Changes of 10h against 09g (kept for reference)

The BLE side (Device Info, Status, Vehicle Data, Cell Block, DTC, Control opcodes, advertisement, error codes) is byte-identical to 09g; the app's
`ble/AdapterWire.kt` needs no change. What changed is behaviour and the Wi-Fi page:
- **Multi-frame answers (BMS, 29-bit): the ISO-TP flow control now leaves within about 1-2 ms of the first frame** (was about 100 ms, one owner-task round; the BMS
  stops waiting at about 75 ms, so 1E3D HV current, and through it HV power / charging power, and 1E32 energy totals never completed in 09g). The receive interrupt wakes
  the owner task (task notification, armed only while a request is outstanding); the owner task then runs only `cn_fsm_tick` + `cn_poller_step`. No frame is sent from the
  interrupt, every frame still goes through the gate. The "CAN tx" debug-log line now carries the real send time (`at <ms> ms`) and a failed transmit is counted and logged.
  Not verifiable on the host: the BMS's real flow-control limit and the real latency (car test, debug log on, one DASHBOARD batch).
- **Web page (not BLE):** sections Car, Charge, Battery (spread / low / high, pack and 12 V cards, Cells with Check, Fault codes). New routes: `POST /api/poll?p=dash|chg`
  (BLE 0x01 profile 1 / 3), `POST /api/cells/check` (BLE 0x03, one chunk), `POST /api/dtc?ecu=0|1|2` (BLE 0x04), `GET /api/cells`, `GET /api/dtc`; `GET /api/values` adds
  `profile_name` and `batch`. Enum-only inputs; the three new POSTs need the car awake (owner decision 2026-12-10); rate limits 2 s / 2 s / 5 s; one job at a time for web and BLE.
  A cell check or a fault-code read started over BLE is shown on the page too (`source` ble). No web input creates a CAN frame (INV-11).
- CELL_COUNT (signal 0x19) is stored when a cell pass completes.
- Version string `0.3.0-10h` (bench `0.3.0-10h-BENCH`). `CONFIG_CARNAV_BLE_REPLACE_WAKE_S=0` unchanged (car-wake replace window OFF).

## 0c. Changes of 09g against 09f (kept for reference; NO layout change, NO opcode change, NO wire change at all)

- **The car-wake replace window is OFF in 09g.** `CONFIG_CARNAV_BLE_REPLACE_WAKE_S` is 0 in the car image and in the bench variant (owner decision, until the
  ID.3's reaction to a web Start is measured, review 09f B1''). With 0 neither a timer wake nor a run-time rise of V12 opens ANY window: the rise code does no
  work (no V12 sampling for it, no RTC latch, no log line, no advertising restart). What still opens a replace window: ONLY the power-on reset (one replug,
  **600 s**), and the release paths (web "release bond", Control 0x23, the 3-power-cycle gesture) which open the pairing window as before. The rise rules of 09f
  (below, section 0b) stay in the source and are host-tested; they come back by setting the value to 180 again.
- What a bystander can do (honest): while ANY replace window is open (the 600 s after a replug; the 180 s after a car wake once that trigger is switched on
  again) every Bluetooth LE central in range can pair and take the bond over, with no PIN (Just Works). The owner's phone loses the adapter then. The only
  protection is that the window is short and rare and closes when the owner connects securely. The earlier sentence "no Wi-Fi client can move V12" is only
  an expectation, not a measurement: an anonymous Wi-Fi client can make the adapter transmit (web Start) and whether a polled, sleeping ID.3 then raises its 12 V
  (DC/DC or top-up) is NOT known. That is the reason the wake window is off in 09g. The open Wi-Fi AP also lets a client release the bond (unchanged, documented).
- Small fixes (no wire effect): (S-a) after a repeat pairing whose two deletes both failed, the owner's own phone can pair again at once (open pairing window, peer
  that is not a bond); (S-b) the low reading of the rise rule is debounced (fast path: first AND last sample below 13.5 V; run time: 3 consecutive low samples)
  (only relevant when the trigger is switched on); (S-d) the build script checks that only the owner task opens the replace window.
- Version string `0.3.0-09g` (bench `0.3.0-09g-BENCH`).

## 0b. Changes of 09f against 09e (kept for reference; the rise rule below is switched OFF in 09g, section 0) (NO layout change, NO opcode change; only WHEN the replace window opens, and the generation counter)

What physically opens the 180 s replace window now (review 09e B1'). The earlier rule "timer wake with V12 >= 13.0 V" was not a car wake: the ID.3 12 V battery
RESTS at 13.19 .. 13.24 V with the car locked, and an anonymous Wi-Fi client could cause timer wakes (`POST /api/close` -> AP off -> deep sleep -> timer wakes).
The rule is now a physical RISE of the adapter's own 12 V measurement, which no Wi-Fi or BLE client is KNOWN to be able to produce (not measured, see section 0):

- Levels (cn_vrise.h): LOW = V12 below **13.5 V**, HIGH = V12 at or above **14.0 V** (the core's DC/DC level `CN_V_DCDC_ON_MV`, compile-time checked), hold **5 s**.
- A "low latch" (RTC memory, survives deep sleep) is set by any V12 reading below 13.5 V and cleared only when a window opens because of a rise. A window can only follow a rise: LOW seen since the last window, then HIGH.
- **Timer wake from deep sleep** (the wake path of the car image): the fast path (ADC only, first 200 ms) opens the window only if the latch was set AND the first and the confirming sample are both >= 14.0 V. A rest voltage of 13.2 V boots the adapter (the 13.0 V wake threshold is unchanged) but opens nothing, however often it wakes. The same V12 level also makes an unlatched, stuck-at-15-V charger open nothing after the first rise.
- **Run time** (adapter awake, e.g. held by the Wi-Fi AP or the 300 min park hold; all real builds, including the silent-bus car image): V12 rising from LOW to >= 14.0 V and staying there for 5 s (sampled once per second) opens the same 180 s window, unless the owner is connected securely (the window is for a NEW central). The mock image has no such edge (its V12 is simulated). The compiled-out `car_state` edge of 09e stays compiled out of the silent-bus image.
- CAN wake: unchanged (not present in the car image, no EXT1 source). Power-on reset (a replug): 600 s, unchanged. Software reset, panic, watchdog, brownout, OTA reboot: nothing, unchanged.
- What this means on the car (honest): the window opens when the car's DC/DC puts V12 to about 15 V, i.e. when the car is switched on (ready), driven or charging (a charger or a 12 V top-up that raises V12), after the adapter has seen V12 below 13.5 V (a locked, resting car shows 13.2 V, so that is always the case). A MERE UNLOCK OR OPENING A DOOR MAY NOT RAISE 12 V and then opens no window: switch the car on (or start charging) and wait about 5 s (awake adapter) or up to the next adapter wake (timer wakes every 10 s .. 600 s with back-off; after deep sleep the window opens at the first wake that finds 14+ V and lasts 180 s from that boot). If it does not open: replug the adapter (600 s) or release from the web page / the owner's phone.
- The bench image has V12 fixed at 12.6 V: no rise, no wake window there; a replug (600 s) is the only window on the table. Not measured on a car: the exact V12 levels and timing on the ID.3 in each state (charging, 12 V top-up, ready) must be checked with the log lines `replace window open ... (wake, bond present)` / `(car wake)` and `V12 rose from low to ... mV and stayed`.
- `gen` (section 4): a wipe of an EMPTY store (an anonymous `POST /api/bond/release` with no bond, an orphan-free 3-cycle gesture on an empty store) no longer bumps `gen` and writes nothing to NVS. `gen` is +1 exactly per new bond and per wipe that really removed something (unchanged for the app's rule).
- Store robustness (no app-visible field): a partly failed delete of the old bond in a replacement or repeat pairing no longer leaves "bonded, no bond, no window until reboot" (the state follows the store); a partial wipe forgets an owner that is no longer stored.
- Version string `0.3.0-09f` (bench `0.3.0-09f-BENCH`).

## 0a. Changes of 09e against 09d (kept for reference)

- `gen` (section 4): every pairing is now EXACTLY +1 from the value advertised just before it (09d gave +2 when the owner identity paired again inside a replace window). The app may store `(advertised gen before pairing + 1) & 0xFF`; reading it from the first scan after bonding stays the safer rule.
- (SUPERSEDED by section 0 for the timer wake) Replace window triggers (section 4): a CAN wake or a voltage-confirmed timer wake only, plus the power-on reset. A software reset, panic, watchdog, brownout or OTA reboot opens NO replace window. In the car image there is no run-time trigger any more (a web Start used to open it): the window opens at the boot only.
- 0x24 modes 1 and 2 (section 3.1): the 300 min park hold now also runs while the switch is off (from the boot, and from the last awake tick), so mode 1 or 2 inside the hold brings the AP up; outside the hold and with the car asleep nothing opens. Mode 2 stays armed for the next car wake (it is not forgotten, it is cleared when the AP next closes by its own rules or at a restart).
- Replacement is only completed when the new bond is really stored; otherwise the pairing fails (counted) and the old bond stays. A failing delete in a repeat pairing refuses the pairing. A failed wipe no longer forgets the owner.
- Version string `0.3.0-09e` (bench `0.3.0-09e-BENCH`).

## 1. Protocol version (changed)

| Item | Value | Where |
|---|---|---|
| Protocol major | 1 (unchanged) | Device Info byte 0 |
| Protocol minor | **1** (was 0) | Device Info byte 1 |
| min_app_proto_minor | **1** (was 0) | Device Info byte 2 |

Rules for the app (implement both):
- The app implements minor 1: `APP_PROTO_MINOR = 1`. The existing rule stays: Device Info `min_app_proto_minor > APP_PROTO_MINOR` means
  "update the app" (this is what an app of minor 0 does with this adapter, so the old app already refuses it cleanly).
- NEW rule: Device Info `protoMinor < 1` (an adapter of 2026-12-09c or older) means **"update the adapter"**. Do not use the link, do not show
  the web switch or any R2 behaviour for such an adapter. (Device Info can only be read after pairing; before that the advertisement format
  nibble, section 4, tells the same: an adapter of the old firmware advertises format 1 with a 5-byte layout, this one format 2 with 4 bytes.
  An advertisement with a format nibble other than 2 means "unknown adapter version": show a neutral "update app or adapter" text, do not offer pairing.)
- The GATT layout is unchanged (`GATT_DB_VERSION` 2, same services, same characteristics, same UUIDs). Nothing was added or removed.

## 2. Device Info (20 bytes) and capabilities

Layout unchanged: `[0] major, [1] minor, [2] min_app_proto_minor, [3] fw_major, [4] fw_minor, [5] fw_patch, [6..7] fw_build, [8..13] hw_id,
[14] hw_rev, [15] mock, [16..19] capabilities`.

Capability bits (byte 16 = bits 0..7; the upper 24 bits are always 0):

| Bit | Name | Meaning |
|---|---|---|
| 0x01 | CELL_BLOCK | unchanged |
| 0x02 | PASSIVE | unchanged |
| 0x04 | UDS_POLL | unchanged |
| 0x08 | V12 | unchanged |
| 0x10 | DTC_READ | unchanged |
| 0x20 | BOND_RELEASE | Control 0x23 exists (unchanged) |
| 0x40 | CELL_CHUNKS | unchanged |
| **0x80** | **WEB_SWITCH** | Control 0x24 exists. Set only in builds with the permanent web UI (the car build). |

Without bit 0x80 a write of opcode 0x24 is answered with ATT error 0x80 (unknown opcode). No fallback path is needed: hide the switch row
when the bit is not set.

## 3. Control opcode 0x24 (SET_WEB) and Status flags

### 3.1 Write
`Control characteristic, 2 bytes: [0x24, mode]`, exact length 2.

| mode | Meaning |
|---|---|
| 0 | OFF. Stored (survives reboot, deep sleep, power cycle, firmware update). The adapter Wi-Fi AP and the web page go away (the AP stays up for a 5 s grace so a page can show why, then goes down) and are not started again by car wake / power-on. **Stored OFF NEVER comes back by a car wake or a power-on** (10r states it plainly): only mode 1 / 2 or the replug gesture. |
| 1 | ON. Stored. The normal permanent rules again: AP up while the car is awake and for the 300 min park hold after it sleeps, back at the next wake. If the rules want the AP now (car awake, or inside the park hold) it starts within about 0.2 s. |
| 2 | ON ONCE. NOT stored (RAM only): the AP comes up under the same rules and goes down when it closes by its own rules (parked past the hold, low 12 V) or when the adapter restarts. The stored setting (off) stays. Use it for "do a Wi-Fi update with the web normally off". |

ATT error codes of the write (the Control write is a GATT write with response; a non-zero ATT error code is returned in the response):

| ATT error | Cause |
|---|---|
| 0x00 | accepted (queued; it takes effect within about 0.2 s, the Status flags then follow within 0.5 s) |
| 0x80 | no WEB_SWITCH capability, wrong length (not exactly 2), or any unknown opcode |
| 0x81 | mode > 2 |
| 0x83 | more than one 0x24 write per 2 s (and the general limit: at most 5 Control writes per second, any opcode). A rejected write does not move the 2 s timer. |
| 0x84 | mode 0 while an update upload (Wi-Fi) or a BLE OTA session runs. Modes 1 and 2 are accepted then. Show "Not now: an update is running." |

Ten rejected Control writes within 10 s make the adapter drop the link (existing rule, unchanged). The app must not retry a refused 0x24 in a loop.
Never send 0x24 faster than every 2 s (even different modes).

Not changed by 0x24: opcodes 0x01 .. 0x04, 0x10, 0x20 .. 0x23 and their errors, lengths and rate limits (10n adds 0x05 STOP_JOB, section 0x, and lets 0x04 pass in adapter state 2).

### 3.2 Status flags (Status byte 3), changed

Status (16 bytes) layout unchanged: `[0] adapter_state, [1] can_link, [2] car_state, [3] flags, [4..5] v12_mv, [6..9] uptime_s,
[10..11] last_error, [12] poll_profile, [13] qualify_s, [14..15] reserved 0`.

| Flag | Name | Meaning |
|---|---|---|
| 0x01 | GATE_OPEN | unchanged |
| 0x02 | UV_GUARD | unchanged |
| 0x04 | RATE_LIMIT | unchanged |
| 0x08 | FAULT | unchanged |
| 0x10 | MOCK | unchanged |
| 0x20 | QUALIFIED | unchanged |
| **0x40** | **WEB_OFF** | the STORED web switch is off (also while "on once" runs) |
| **0x80** | **WEB_AP_UP** | the Wi-Fi AP is up right now |

Bits 0x40 / 0x80 exist only in builds with the WEB_SWITCH capability; otherwise they are 0. All 8 bits are defined now. Show the switch state
from these flags, not from the last command sent.

| Flags & 0xC0 | State | Text (spec keys) |
|---|---|---|
| 0x80 | on, AP up | `vehicle_web_on_up` (SSID = "CarNav-" + last 4 hex digits of hw_id[4..5], i.e. the advertised BLE name `CarNav-XXXX`) |
| 0x00 | on, AP down (parked past the hold, or 12 V low) | `vehicle_web_on_down` |
| 0x40 | off | `vehicle_web_off` |
| 0xC0 | off + "on once" is running | off, "On until parked" active |

Notes: with the web off the adapter is no longer kept awake for 300 min after parking, so the BLE link disappears as soon as the core sleeps.
Switching the web off also cancels a batch started from the web page. There is no web endpoint to switch the AP off (by design).

Recovery without the app (document in the dialog text, as in the spec): unplug and replug the adapter 2 times within a minute = AP up for
this boot ("on once"); 3 times = web ON for good (the stored switch is erased) AND the bond is wiped, pairing open.

## 4. Advertisement (changed: format 2, 4 bytes, NO legacy state byte)

Scan response, manufacturer specific data. Company id 0xFFFF (no assigned id). On Android: `ScanRecord.getManufacturerSpecificData(0xFFFF)`
returns exactly **2 bytes**: `[flags, gen]`. On the air the AD structure is `05 FF FF FF <flags> <gen>`.
(Format 1, the 5-byte layout `FF FF <state> <flags> <gen>` of 2026-12-09a..c, is gone.)

| Byte | Meaning |
|---|---|
| 0 `flags` | bit0 0x01 BONDED: the adapter has a bond. bit1 0x02 WINDOW: pairing window open (no bond: any central may pair). bit2 0x04 BLOCKED: a window (pairing or replace) exists but 3 failed pairings were reached: every pairing is dropped; the user must unplug and replug the adapter (or release). bit3 0x08 REPLACE: bonded AND the replace window is open: a new central that pairs takes the bond over. bits 4..7: format = **2**. |
| 1 `gen` | bond generation, u8 (wraps). Exactly +1 per pairing: +1 on every new bond (the first one, and every replacement) and on every wipe of the store that really removed something (release, 3 power cycles, failed-store wipe; a wipe of an empty store is +0). Kept in the adapter's NVS. |

Flag combinations (high nibble 2 included):

| Byte | State | App row |
|---|---|---|
| 0x20 | no bond, window closed (silent: normally not advertised at all) | not selectable |
| 0x22 | no bond, pairing window open | "Ready to pair", selectable |
| 0x26 | no bond, window open but blocked | "Unplug and replug the adapter" |
| 0x21 | bonded, no window | "Paired with another device" (not selectable) unless this phone already has the OS bond (then it is the normal reconnect) |
| 0x29 | bonded, replace window open | "Ready to pair", selectable; ask first (`vehicle_pair_replace_*`): the other device loses the adapter |
| 0x2D | bonded, replace window open but blocked | "Unplug and replug the adapter" |

Replace window triggers (adapter side, owner decisions):
- power-on reset with a bond (one unplug / replug): **600 s**;
- car wake with a bond: **OFF in 09g** (the 09f rule, when the trigger is switched on again: **180 s** after a PHYSICAL rise of V12 from below 13.5 V to >= 14.0 V, see section 0: at a timer-wake boot after deep sleep, or at run time while the adapter is awake and no owner is connected; a CAN wake would also count but the car image has no CAN wake source; NOT a rest voltage of 13.2 V, NOT a software reset, panic, watchdog, brownout or OTA reboot). Build option
  `CONFIG_CARNAV_BLE_REPLACE_WAKE_S`, Kconfig default 180, **0 in the 09g car and bench images = this trigger is OFF**;
- it closes as soon as the CURRENT owner connects securely (so with the owner device present and working the window is open only for seconds),
  when it ends, after a completed replacement, and after 3 failed pairing attempts (then flags 0x2D until the time ends). A later trigger
  gives a fresh counter. It is NOT opened while the owner is connected and secure.
- One central only (unchanged): while the owner is connected nobody else can connect.

Replacement semantics for the app:
- The new central pairs normally (`createBond`, Just Works). The adapter stores the new bond next to the old one (2 bond slots), and only
  AFTER the new pairing succeeded deletes the old bond. A failed attempt never destroys a working bond.
- On success `gen` has increased by 1 and the new central's link is secure (it can read Device Info / Status at once).
- The replaced device sees, on its next connect attempt, a link failure (HCI 0x3E, GATT 133, timeout) or a key loss (encryption fails). If
  the app then scans once and sees `bonded` with a `gen` different from the one stored after its own successful pairing, it should show
  `vehicle_problem_replaced` instead of "adapter does not answer". Store `gen` together with the adapter address after every successful
  pairing (the advertised `gen` right after pairing is the new value; read it from the next scan, or accept the first value seen
  after the bond).
- If Android still holds its old bond after the adapter replaced it, the existing STALE_BOND flow applies.
- Outside a window a stranger cannot connect (accept list) and is dropped / its keys deleted if it gets through.
- The 3-power-cycle gesture, Control 0x23 (release) and the web "release bond" button all still wipe the bond (gen +1) and open the 600 s
  pairing window (flags 0x22). They work as before.

## 5. Error codes (summary)

ATT error codes returned by a Control write (all opcodes): 0x80 unknown opcode / wrong length / opcode without its capability, 0x81 bad
argument, 0x82 not a mock build, 0x83 rate limit, 0x84 wrong state (0x24 mode 0 while an update runs; 0x04 in adapter state 0, 5 or 6 (and 1 without a read outstanding or fresh UDS-awake evidence); 0x03 outside state 3 or 4; 0x21 / 0x22 state rules). 0x05 STOP_JOB has no state error.
Status `last_error` and everything else: unchanged.

## 6. Informational: /api/status (web page JSON, not for the app)

`web.owner` = "on" / "once" / "off" (permanent mode). `ble` object gains `replace_open` (bool), `replace_left_s`, `replaced` (replacements since boot).

## 7. Bench variant (not the car image) and log lines

A separate BENCH image of the same tree exists (`C:\dev\my\firmware-bench-2026-12-09g`, `CONFIG_CARNAV_BENCH_USB_POWER`, 12 V reported as 12.6 V,
refused by ota_sign.py). Its wire layouts are IDENTICAL to this file. It has NO car-wake replace window at all (V12 is fixed at 12.6 V, there is never a rise; the rule is
host-tested only; on the table the replace window opens only after a power-on reset / replug). Nothing bench-specific is in the car image.

Pairing log lines (ESP_LOG tag `cn_ble`, INFO level, visible at the default level of both images; the web page log category is "BLE"):
`replace window open for N ms (power-on|wake, bond present)`, `replace window open for N ms (car wake)`, `pairing / replace window closed (time over)`,
`replace window closed (reason: owner connected securely)`, `bond replaced: ... replace window closed (reason: replaced)`,
`window blocked (reason: 3 failures)`, `replace: the new central paired, deleting the old bond now`, `replace: old bond delete result rc=N`,
`replace: new bond stored, N bond(s) in the store`, `pairing failure N of 3 counted`, `bond generation now N`, `advertising: N bond(s), pairing window ..., replace window open|blocked|closed`.
Boot log: `firmware release 2026-12-09g (0.3.0-09g[-BENCH]), protocol 1.1`; the same string is `fw` in /api/status (car: `0.3.0-09g`, bench: `0.3.0-09g-BENCH`).
