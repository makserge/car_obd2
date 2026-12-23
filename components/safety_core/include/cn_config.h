/* SPDX-License-Identifier: Apache-2.0
 * CarNav safety core: compile-time constants. Values follow the design document
 * (reviews/2026-11-12-carnav-ble-protocol.md) sections 4.2-4.7. All "proposed, tune in M7". */
#ifndef CN_CONFIG_H
#define CN_CONFIG_H

/* 4.2 passive car-awake detection */
#define CN_T_QUALIFY_S          30u      /* continuous awake seconds before the TX gate may open */
#if CN_T_QUALIFY_S < 10u
#error "T_QUALIFY has a compile-time floor of 10 s (spec 4.2)"
#endif
#define CN_R_WAKE               10u      /* foreign frames in 500 ms to leave state 1 */
#define CN_WAKE_WINDOW_MS       500u
#define CN_R_AWAKE              50u      /* foreign frames per 1 s window */
#define CN_V_DCDC_ON_MV         14000u   /* 2026-12-04: was 13200. The ID.3's Li-ion 12 V battery rests at 13.2 V with the car LOCKED (measured 13.19..13.24 V),
                                          * 14.7..15.0 V awake: 13.2 V looked like "DC/DC on" and the gate opened on a locked car (alarm) */
#define CN_V_DCDC_OFF_MV        13700u   /* 2026-12-04: was 12900. Below this the car is not awake: every CAN request stops at once (no debounce) */
#define CN_DCDC_DEBOUNCE_MS     2000u
#define CN_T_QUIET_MS           2000u
#define CN_UDS_AWAKE_MS         60000u   /* 2026-12-10m: a positive UDS answer from an ECU within this time is evidence that the car is awake (reported car state, web car_awake). Evidence only: it never opens the gate, never starts a poll, and the poll guards (permit, qualification, 12 V stop) do not look at it */
#define CN_SLEEP_DROP_HOLD_MS   1000u
#define CN_SLEEP_DROP_MIN_HIST  50u      /* samples (100 ms each) needed before a median exists */
#define CN_BITRATE_CONFIRM_FRAMES 100u
#define CN_T_PARK_CAP_MS        600000u  /* 10 min */
#define CN_APP_LEASE_MS         5000u    /* 10p: a BLE-requested batch ends when no Control write was accepted for this long (the app's dead-man) */
#define CN_BATCH_MAX_MS         15000u   /* 2026-12-04: a requested batch of reads ends by itself after this long at the latest */
#define CN_PARK_HOLD_MS         1800000u /* 30 min passive after the cap */

/* H-1 (round 4 review): an UNKNOWN drive state (NA marker, NRC, timeout, DID dropped, value not in the table's state map,
 * or older than 3 x interval) must not keep a full poll running. While the poller is bound to the state DIDs:
 *  - after CN_T_UNKNOWN_REDUCE_MS of unknown drive state (and not known to be charging) the poller reads ONLY the drive and
 *    charge state DIDs, at most one request per CN_UNKNOWN_STATE_GAP_MS;
 *  - after CN_T_UNKNOWN_CAP_MS the FSM stops polling (stop reason STATE_UNKNOWN) and holds the gate shut for
 *    CN_UNKNOWN_HOLD_MS (until the hold ends or the bus went quiet, which clears it). */
#ifndef CN_T_UNKNOWN_REDUCE_MS
#define CN_T_UNKNOWN_REDUCE_MS  30000u
#endif
#ifndef CN_T_UNKNOWN_CAP_MS
#define CN_T_UNKNOWN_CAP_MS     120000u
#endif
#ifndef CN_UNKNOWN_STATE_GAP_MS
#define CN_UNKNOWN_STATE_GAP_MS 5000u
#endif
#define CN_UNKNOWN_HOLD_MS      CN_PARK_HOLD_MS
#if CN_T_UNKNOWN_REDUCE_MS >= CN_T_UNKNOWN_CAP_MS
#error "T_UNKNOWN_REDUCE must be shorter than T_UNKNOWN_CAP"
#endif

/* M-2: unsolicited frames on an ECU response id (another tester?) while no request of ours is outstanding */
#define CN_UNSOL_MAX            3u           /* frames ... */
#define CN_UNSOL_WINDOW_MS      10000u       /* ... within this window ... */
#define CN_UNSOL_HOLD_MS        60000u       /* ... halt the poller for this long */
#define CN_UNSOL_GRACE_MS       300u         /* frames this soon after our own transaction ended are late answers, not counted */

/* 4.5 stop conditions */
#define CN_STOP_QUIET_MS        500u
#define CN_V_CRANK_MV           11500u
#define CN_DRAIN_MAX_MS         1000u    /* finish current ISO-TP transaction after app loss */

/* 4.6 deep sleep and 12 V guard */
#define CN_V_UV_SLEEP_MV        12000u
#define CN_V_UV_CLEAR_MV        12600u
#define CN_UV_HOLD_MS           60000u
#define CN_QUIET_SLEEP_NO_BLE_MS 600000u   /* T5: 10 min, no BLE link */
#define CN_QUIET_SLEEP_BLE_MS   1800000u   /* T5: 30 min with BLE link */
#define CN_FAULT_SLEEP_QUIET_MS 600000u    /* T13 */
#define CN_BOOT_QUIET_CHECK_MS  250u       /* BOOT: no frame for this long (>= 2 ticks) counts as quiet */

/* MED-C: a confirmed voltage wake (timer wake, fast path confirmed V12 high) on a SILENT bus with no phone is a "quiet
 * wake" (surface charge, 12 V maintainer, nobody in the car). It listens for this long, advertises BLE only if the pairing
 * window is open or a bond exists, and goes back to sleep. Any foreign frame or a bonded phone link makes it an ordinary
 * wake (T5 quiet timers 10 / 30 min). The poll period then backs off (cn_wake_backoff.h). */
#define CN_QUIET_WAKE_LISTEN_MS 60000u
#define CN_WBO_QUIET_WAKES      3u         /* consecutive quiet full wakes before the poll period doubles (default) */
#define CN_WBO_STEP_MV          400u       /* V12 step (fast-path sample to sample) that resets the back-off */

/* 4.4 TX gate rate limits */
#define CN_MIN_REQ_GAP_MS       50u
#define CN_MAX_REQ_PER_S        10u
#define CN_MAX_REQ_PER_CYCLE    2000u
#define CN_TP_MIN_GAP_MS        2000u
#define CN_MAX_DIDS_PER_REQ     4u
#define CN_GATE_MAX_REQ_LEN     16u

/* 4.7 error handling */
#define CN_P2_MS                1000u
#define CN_P2STAR_MS            5000u
#define CN_ECU_TO_LIMIT         3u
#define CN_ECU_SKIP_MS          300000u
#define CN_GLOBAL_TO_LIMIT      5u
#define CN_BACKOFF_FIRST_MS     60000u
#define CN_BACKOFF_MAX_MS       900000u
#define CN_NRC_SKIP_MAX_MS      300000u
#define CN_OK_STREAK_RESET      5u         /* OK answers in a row before backoff doubling restarts */
#define CN_WDT_RESETS_FAULT     3u
#define CN_FAULTS_24H_LATCH     3u

/* ISO-TP (ISO 15765-2), classic CAN, 8-byte frames */
#define CN_ISOTP_MAX_PAYLOAD    128u
#define CN_ISOTP_N_BS_MS        1000u
#define CN_ISOTP_N_CR_MS        1000u
#define CN_ISOTP_MAX_WAIT_FC    10u
#define CN_ISOTP_PAD            0xAAu

/* B1: vehicle-state ageing (values become unknown after 3 x the DID polling interval) */
#define CN_DRIVE_STATE_INTERVAL_MS  1000u    /* spec 4.x table: DRIVE_STATE 1 s */
#define CN_CHARGE_STATE_INTERVAL_MS 5000u    /* CHARGE_STATE 5 s */
#define CN_STATE_AGE_FACTOR         3u

/* H2: failed deep-sleep entry */
#define CN_SLEEP_RETRY_MS       1000u        /* first retry delay, doubles each time */
#define CN_SLEEP_RETRY_MAX      3u           /* retries before cn_hal reset_request */
#define CN_SLEEP_RESET_REPEAT_MS 60000u      /* if even reset_request returns (host) */

/* M1: flow-control frames we may send */
#define CN_FC_BUDGET_PER_REQ    1u           /* credits per authorised request */
#define CN_FC_BUDGET_PENDING78  1u           /* one more after a 0x78 responsePending */
#define CN_MAX_FC_PER_S         10u

/* M2: 12 V ADC plausibility */
#define CN_ADC_MIN_MV           6000u
#define CN_ADC_MAX_MV           18000u
#define CN_ADC_MAX_JUMP_MV      2000u        /* sample to sample (100 ms) */
#define CN_ADC_STUCK_MS         20000u       /* identical reading while the bus is active */
#define CN_ADC_FAULT_SCORE      3u           /* 2026-12-04: bad 100 ms samples (net of good ones) before the ADC counts as failed: a one-sample jump (a DC/DC step, a Wi-Fi burst) leaves no error */

/* 2026-12-14 (10r): the car_locked_or_sleeping gate (cn_lockgate.h). The lock is not visible on the OBD bus; the adapter's 12 V level is the one passive
 * signal that moves with it (awake / charging 14.6..15.0 V, about 13.2 V within 5..10 s after a lock, 12.2..12.7 V after minutes). BLOCK only, never a permit.
 * All levels are ADAPTER millivolts (the adapter reads about 0.3 V below the car's own value). */
#define CN_LOCK_V_BLOCK_MV      13700u   /* below this: every request is refused, a running batch stops at once */
#define CN_LOCK_V_CLEAR_MV      14000u   /* the latch clears only at or above this ... */
#define CN_LOCK_CLEAR_HOLD_MS   2000u    /* ... held this long (also the boot latch: the gate needs this once after every boot) */
#define CN_LOCK_FALL_MV         1000u    /* a fall of MORE than this ... */
#define CN_LOCK_FALL_WINDOW_MS  30000u   /* ... within this time from the last reading at or above CN_LOCK_V_CLEAR_MV latches the block (also above the block level) */
#define CN_LOCK_CHG_MIN_W       1000u    /* charging exception: derived CHARGE_POWER at least this (1 kW) ... */
#define CN_LOCK_CHG_FRESH_MS    10000u   /* ... and received within this time: the 12 V block is bypassed (the charger idle phase and a lock of a charging car look the same on 12 V) */
#define CN_LOCK_CHG_SKEW_MS     1000u    /* a receive stamp this far ahead of the evaluation clock is still "now" */

/* 2026-12-14 (10r) stop rules on the answers: 2 consecutive timeouts on an ECU that has answered earlier since boot stop the batch (CN_STOP_ECU_SILENT);
 * the OBC (request id below) is exempt because it is legitimately silent when no charge session runs. Any NRC (other than 0x78) on the first
 * request of a batch stops it (CN_STOP_FIRST_NRC). */
#define CN_ECU_SILENT_TO_STOP   2u
#define CN_OBC_REQ_ID           0x744u

/* FSM tick budget */
#define CN_RX_BUDGET_PER_TICK   512u

#endif
