# cn_poller: UDS poller and client framework

Pure C11, no ESP-IDF include, no heap. Reads DIDs with UDS service 0x22 through the safety core, decodes the answers
into the `cn_codec` value store and tells the FSM about every result. Spec: `reviews/2026-11-12-carnav-ble-protocol.md`
(1.5-1.7, 2, 4.4-4.7, 8). Host tests: `sh test/poller/run.sh` (also `make test-poller`, sanitizer: `sh test/poller/run.sh "" sanitize`).

## Real versus placeholder

| Part | Status |
|---|---|
| Scheduler, request queue, ISO-TP client, 0x78 / NRC / timeout handling, backoff, decoder, plausibility, cell block job | REAL, tested against the mock ECU and a scripted ECU |
| Table format (`cn_dtab.h`), validation, CSV loader (host tooling) | REAL |
| `mock/cn_poller_mock_table.c` (ECU 0x5A1/0x5A9, DIDs 0xE001.., 0xE100..) | MOCK values only (`CN_PROV_MOCK`), made up, compiled only for host tests / mock firmware |
| `main/real_dtab.c` | all ids are `TBM` (provenance 0): the table is refused, nothing is polled. No real VW id exists in this repository |

Provenance rule: `CN_PROV_TBM` (also the value of a forgotten field) is never pollable; `CN_PROV_MOCK` only with `cfg.allow_mock`
(default false); only `CN_PROV_VERIFIED` rows may talk to a real car. `cn_poller_init` refuses anything else (`CN_POLLER_ERR_TABLE`,
reason in `p->init_err`).

## Structure

* `cn_dtab.[ch]`: `cn_dtab_t` = ECUs, DID rows (DID, ECU, exact answer length, flags, intervals per profile DASH/DRIVE/CHG),
  signal rows (catalogue id, DID, decode rule, optional plausibility range). Decode rule: `len` bytes (1..4) at `offset`, little or big
  endian, signed or unsigned, NA marker, then `codec_raw = round_half_away(raw * mul / div) + add`. `cn_dtab_validate` checks ids, duplicates,
  limits, intervals >= 100 ms, request rate <= the gate's budget, DRIVE_STATE / CHARGE_STATE present and polled in every profile, cell pages cover
  all cells, and that the derived core table is valid. `cn_dtab_make_core` builds the `cn_tables_t` that MUST be given to `cn_fsm_boot`.
* `cn_poller.[ch]`: the poller. `cn_poller_init` after every `cn_fsm_boot`; `cn_poller_step` from the owner task right after `cn_fsm_tick`.

## Safety design

* One request outstanding at all times (`stats.max_outstanding` stays 1, tested). A new request needs `cn_fsm_request_permit` AND `cn_gate_request`.
* Frames leave only through the gate: ISO-TP is given a send function that calls `cn_can_tx_gate_submit`. No code here references the HAL transmit
  member; `scripts/check_poller_tx.sh` proves it and `scripts/selftest_poller_tx.sh` proves that the check fails on injected violations.
* ECU frames reach ISO-TP only while a request is outstanding and the gate is open; otherwise they are counted (`rx_dropped_idle`) and dropped.
* A stop (gate closed, FSM left the polling states) drops the transaction at once and silently: nothing is sent and the ECU is not blamed.
  Every other failed read is reported with `cn_fsm_report_uds` (OK, NRC, timeout, ISO-TP error). A hard gate reject halts the poller for the session
  (the FSM latches FAULT); there is no retry.
* Drive and charge state DIDs are bound with `cn_fsm_bind_state_dids` / `cn_fsm_set_state_intervals`, are served before everything else and are never
  batched. A value that is not VALID is reported to the FSM as "unknown" (0xFF). Test: both are refreshed within 3 x their interval.
* No retry storms: failed DIDs back off 2x per failure (min 1 s, max 5 min); a hard NRC drops the DID until the next deep sleep (`unsupported_after`);
  malformed answers drop it after `malformed_after`; 0x78 is bounded by `max_pending78`, `p2star_ms` and ISO-TP N_Cr; the FSM's own ECU skip and global
  backoff stay in charge above this.
* Age: each value is stamped with the time the request was SENT (never later than the real receive time). A value is never re-stamped.
* Plausibility: the catalogue range and the optional per-signal range; a violation stores the raw value as INVALID (never shown as a number), NA marker
  gives NA. Derived signals (power, cell delta) need both inputs VALID and within 1 s of each other, else INVALID; min > max marks both INVALID.
* Cell block: `cn_poller_cells_start` reads every cell page DID once (200 ms spacing, whole job <= 30 s), then fills the `cn_cellpager`; aborts at once on a stop.
* Round 4 review fixes (2026-11-14 review, all tested in `test/poller/test_poller.c` and `test/test_review.c`):
  * H-1 unknown vehicle state: the drive state counts as UNKNOWN when it is 0xFF (NA marker, NRC, timeout, ISO-TP error, value outside the state map,
    or older than 3 x interval). While the state DIDs are bound the FSM accumulates that time (`cn_fsm_state_unknown_ms`, not while the car is known to
    be charging). After `CN_T_UNKNOWN_REDUCE_MS` (30 s, `cfg.unknown_reduce_ms`) the poller reads ONLY the drive / charge state DIDs, at most one request per
    `CN_UNKNOWN_STATE_GAP_MS` (5 s) and runs no cell job. After `CN_T_UNKNOWN_CAP_MS` (120 s) the FSM stops polling (stop reason STATE_UNKNOWN = 10) and holds
    the gate shut for 30 min (cleared earlier by T8, bus quiet). A known drive value (any value of the state map, also "not ready") ends the unknown time at once
    and normal polling resumes. A state DID is never dropped for good after an NRC (FSM and poller), so the key coming back is seen. Reviewer experiment E1
    (key-off, bus awake, drive state NA): 1977 requests in 600 s before, 147 now (30 s of normal polling, 18 reduced requests, none after 150 s).
  * M-1: after the first ISO-TP error of a request the sink feeds no more frames (`stats.rx_after_error`), so a repeated first frame cannot cause a second
    flow-control attempt (hard reject, FAULT).
  * M-2: an ECU-id frame while no request is outstanding, the gate is open and more than `CN_UNSOL_GRACE_MS` (300 ms, late answers) after our last transaction
    is counted (`stats.unsol_frames`). 3 within 10 s: polling is suspended for 60 s (`cn_poller_foreign_hold`), `CN_EV_ERROR` with `CN_ERR_FOREIGN_TESTER` (0x0070)
    and `fsm->foreign_tester_events`. Frames that arrive WHILE our request waits cannot be told apart from the answer (the echo check protects the data).
  * M-4: `cn_dtab_sig_t.state_map` (bit v = decoded value v is a defined state). Other values are INVALID / unknown. Validation requires DRIVE_STATE to define 0 and 2
    and CHARGE_STATE 2, 3 and one not-charging value (`CN_DTAB_ERR_STATE_DID`). CSV: optional 14th `sig` field, values 0..31 joined by `+`.
  * L-1: table validation rejects DID 0x0000 / 0xFFFF and ECU ids of 0. L-3: the FSM state-age window follows the ACTIVE profile interval (updated on every profile change).
  * L-2: `cfg.gate_22_only` (default true; Kconfig `CARNAV_GATE_22_ONLY`, default y with `CARNAV_REAL_POLLING`): `cn_gate_set_read_only` removes 0x10 0x01 and 0x3E 0x80 from the
    whitelist, one-way until the next boot (`cn_gate_init`).
  * Not fixed / documented: L-4 (int32 `next_due` differences wrap after 24.8 days of continuous awake time; the adapter deep-sleeps, i.e. resets, long before) and L-5
    (same DID on two ECUs is refused; a batch success is reported under the first DID only; batching is off by default).
  * Known limits of the new rules: an ECU that sends cyclic frames on its own diagnostic response id would trigger the M-2 halt (conservative by design); the unknown-state
    reduced mode needs the state DIDs to be answered at least once per 5 s slot to see the key return.
* Single owner: no function here is thread safe; BLE inputs reach it only through the existing mailbox / queue in `main`.

## Firmware wiring

`CONFIG_CARNAV_REAL_POLLING` (default n; depends on `!CARNAV_MOCK_CAN` and `CARNAV_PINS_VERIFIED`). Off: the build is unchanged and does not even
build this component. On: `main.c` validates `cn_real_dtab`, derives the core table, boots the FSM with it, inits the poller and calls `cn_poller_step` in
the owner task. With the TBM table the init is refused, a warning is logged and the adapter stays passive (profiles other than OFF are refused).

## What the real car must supply (M7, bench measurements)

1. Real ECU physical request / response ids (and whether 11 or 29 bit) of the BMS and of the instrument / gateway ECUs; mark `ecu_prov` VERIFIED.
2. Real DIDs for every signal of the catalogue that is UDS-readable, with exact positive-answer lengths (`rsp_len`), the offset / length / endianness /
   signedness of each field, the NA marker values, the scale / offset (`mul`, `div`, `add`) and sensible plausibility ranges.
3. DRIVE_STATE and CHARGE_STATE DIDs and their value mapping, written as `state_map` (the FSM treats drive 0 as off and 2 as driving, charge 2 as AC and 3 as DC); values outside the map read as unknown.
4. Whether any DID needs an extended session (0x10 0x03) or security access: not supported yet (`CN_DIDF_EXT_SESSION` is a validation error); needs a gate
   and FSM extension first. Also whether the ECUs answer 0x22 on the OBD port at all with the gateway in the way.
5. The cell voltage DIDs: how the 96 cells are split into DIDs (page layout, `cell_first`, cell count) and the cell encoding.
6. Real timing: P2 / P2*, STmin / block size of the multi-frame answers, whether a DID can be read with several DIDs in one request (`max_batch`).
7. The real poll intervals per profile if they differ from the spec table, checked against the 10 requests per second gate budget.
