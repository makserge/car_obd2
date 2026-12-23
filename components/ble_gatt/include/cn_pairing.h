/* SPDX-License-Identifier: Apache-2.0
 * Pure pairing-policy logic (no NimBLE, no ESP-IDF): host-tested in test/test_pairing.c. The adapter has no button
 * and no display, so "physical presence" is plugging it into the OBD port:
 *
 *   - After a POWER-ON reset (never after a deep-sleep wake, watchdog, brownout or software reset) and while NO bond
 *     exists, a pairing window opens for window_ms (default 10 min).
 *   - First bond wins: the first central that completes pairing becomes the single bond and the window closes at once.
 *   - With a bond present the window never opens by itself.
 *   - Re-pair without a button: three power-on resets in a row, each shorter than 60 s of uptime and with no deep sleep between (a counter in NVS that
 *     is cleared after 60 s of uptime), delete the bond and open the window.
 *   - While the window is open the policy only answers questions; it never touches the radio.
 *   - 2026-12-09d, automatic REPLACEMENT of the bond (R2): with a bond present a REPLACE window opens after a power-on reset (window_ms) and
 *     after a car wake (replace wake window, Kconfig CARNAV_BLE_REPLACE_WAKE_S, default 180 s). Inside it a new central that completes
 *     pairing replaces the bond; the old bond is deleted only AFTER the new pairing succeeded (the glue, ble_gatt.c). The window closes at its
 *     end, when the current owner connects securely, after a replacement and after CN_PAIR_MAX_FAILS failures. The functions here only decide.
 * Time is a free-running 32-bit millisecond counter (differences only). */
#ifndef CN_PAIRING_H
#define CN_PAIRING_H

#include <stdbool.h>
#include <stdint.h>

#define CN_REPAIR_CYCLES        3u
#define CN_REPAIR_UPTIME_CLEAR_S 60u
#define CN_PAIR_MAX_FAILS       3u        /* failed pairing attempts per power-on inside one window */
#define CN_PAIR_UNENC_HOLD_MS   60000u    /* round-3 LOW-7: longest time a not-yet-secure central may stay connected in the window */

typedef struct {
    bool open;
    bool bonded;
    uint32_t end_ms;
    uint8_t fails;
    bool replace;             /* replace window (only with a bond): a new central may take the bond over */
    uint32_t replace_end_ms;
} cn_pair_t;

/* ---- three power-cycle counter (persistent byte "pc" in NVS) ---- */
typedef struct {
    bool repair;              /* the re-pair gesture was completed: delete the bond, open the window */
    uint8_t new_count;        /* value to store now */
} cn_repair_boot_t;

/* Called once per boot with the stored counter. Only power-on resets count; any other reset leaves it alone. */
static inline cn_repair_boot_t cn_repair_on_boot(uint8_t stored, bool power_on_reset)
{
    cn_repair_boot_t r = { false, stored };
    if (!power_on_reset) {
        return r;
    }
    uint8_t n = (uint8_t)(stored >= 250u ? 250u : stored + 1u);
    if (n >= CN_REPAIR_CYCLES) {
        r.repair = true;
        r.new_count = 0;                  /* consumed */
    } else {
        r.new_count = n;
    }
    return r;
}

/* After CN_REPAIR_UPTIME_CLEAR_S of uptime the counter returns to 0: true = clear it now. */
static inline bool cn_repair_should_clear(uint32_t uptime_ms, uint8_t stored)
{
    return stored != 0u && uptime_ms >= CN_REPAIR_UPTIME_CLEAR_S * 1000u;
}

/* LOW-5 time bound. A power-on reset wipes the RTC clock, so a stored counter has no timestamp. The bound is therefore
 * "no deep sleep in between": the counter is cleared before ANY deep-sleep entry (entering_sleep), whatever the uptime,
 * and after 60 s of uptime otherwise. Three unrelated re-plugs days apart can never add up, because the adapter sleeps
 * (or stays up for more than 60 s) after each of them. (With a battery below 12 V the adapter sleeps 250 ms after the
 * plug-in, so the gesture is not available then: documented in the README.) */
static inline bool cn_repair_should_clear_ex(uint32_t uptime_ms, uint8_t stored, bool entering_sleep)
{
    return stored != 0u && (entering_sleep || uptime_ms >= CN_REPAIR_UPTIME_CLEAR_S * 1000u);
}

/* ---- store maintenance decided at BLE sync (MED-B) ----
 * on_sync counts the stored bonds, wipes the whole store when more than one exists or the re-pair gesture was made,
 * counts again and asks this function what the policy may assume. FAIL CLOSED: if the wipe failed or bonds are left,
 * the bond(s) stay, no window opens and no gesture is honoured (a second gesture can retry). */
typedef struct {
    bool clear_failed;
    bool has_bond;            /* bond state to give cn_pair_init */
    bool gesture;             /* repair gesture to give cn_pair_init */
} cn_sync_result_t;

static inline bool cn_pair_sync_needs_clear(int bonds, bool repair_gesture)
{
    return bonds > 1 || repair_gesture;
}

static inline cn_sync_result_t cn_pair_sync_result(bool attempted, bool clear_rc_ok, int bonds_now, bool repair_gesture)
{
    cn_sync_result_t r;
    r.has_bond = bonds_now > 0;
    r.gesture = repair_gesture;
    r.clear_failed = attempted && (!clear_rc_ok || bonds_now > 0);
    if (r.clear_failed) {
        r.has_bond = true;
        r.gesture = false;
    }
    return r;
}

/* ---- window state ---- */
static inline void cn_pair_init(cn_pair_t *p, bool power_on_reset, bool has_bond, bool repair_gesture, uint32_t now_ms,
                                uint32_t window_ms)
{
    p->bonded = has_bond && !repair_gesture;
    p->fails = 0;
    p->replace = false;
    p->replace_end_ms = now_ms;
    p->open = false;
    p->end_ms = now_ms;
    if (window_ms != 0u && ((power_on_reset && !p->bonded) || repair_gesture)) {
        p->open = true;
        p->end_ms = now_ms + window_ms;
    }
}

static inline void cn_pair_tick(cn_pair_t *p, uint32_t now_ms)
{
    if (p->open && (int32_t)(now_ms - p->end_ms) >= 0) {
        p->open = false;
    }
}

static inline bool cn_pair_window_open(cn_pair_t *p, uint32_t now_ms)
{
    cn_pair_tick(p, now_ms);
    return p->open && !p->bonded;
}

/* pairing may start: window open, no bond, not too many failures */
static inline bool cn_pair_may_pair(cn_pair_t *p, uint32_t now_ms)
{
    return cn_pair_window_open(p, now_ms) && p->fails < CN_PAIR_MAX_FAILS;
}

/* A central finished LE Secure Connections pairing with the required properties: it is THE bond. */
static inline void cn_pair_on_bonded(cn_pair_t *p)
{
    p->bonded = true;
    p->open = false;
    p->replace = false;
}

static inline void cn_pair_on_failure(cn_pair_t *p)
{
    if (p->fails < 255u) {
        p->fails++;
    }
}

/* Round-3 LOW-7: inside the pairing window a central that is not (yet) the secure bond may stay connected only this long
 * (LESC pairing needs seconds; the SMP timeout is 30 s, so 60 s also covers a passkey typed by hand). After that it is
 * dropped, so an unauthenticated central cannot hold the single connection slot for the whole 10 min window. */
static inline bool cn_pair_unenc_hold_ok(uint32_t connected_ms, uint32_t now_ms)
{
    return (uint32_t)(now_ms - connected_ms) < CN_PAIR_UNENC_HOLD_MS;
}

static inline void cn_pair_on_bond_deleted(cn_pair_t *p)
{
    p->bonded = false;                    /* the window is NOT reopened by this; a power-on reset does that */
    p->replace = false;                   /* no bond, nothing to replace */
}

/* (Re)open the window for duration_ms at now_ms (the optional gesture / the owner's release). Only without a bond and with a non-zero
 * length. A fresh window also gets a fresh failure counter (2026-12-09: after 3 failures the adapter advertised "open" but dropped every
 * pairing until the next reboot, also after a release). */
static inline bool cn_pair_open_window(cn_pair_t *p, uint32_t now_ms, uint32_t duration_ms)
{
    if (p->bonded || duration_ms == 0u) {
        return false;
    }
    p->open = true;
    p->end_ms = now_ms + duration_ms;
    p->fails = 0;
    return true;
}

/* ---- replace window (2026-12-09d) ---- */
/* Open (or extend, never shorten) the replace window. Only with a bond and a non-zero length. A fresh window gets a fresh failure counter. */
static inline bool cn_pair_open_replace(cn_pair_t *p, uint32_t now_ms, uint32_t duration_ms)
{
    if (!p->bonded || duration_ms == 0u) {
        return false;
    }
    uint32_t end = now_ms + duration_ms;
    if (p->replace && (int32_t)(p->replace_end_ms - now_ms) > 0 && (int32_t)(p->replace_end_ms - end) > 0) {
        end = p->replace_end_ms;                         /* a longer window that is still running stays */
    }
    p->replace = true;
    p->replace_end_ms = end;
    p->fails = 0;
    return true;
}

/* the replace window exists (bond, in time), also when it is blocked by the failure counter (the advertisement then says "blocked") */
static inline bool cn_pair_replace_active(cn_pair_t *p, uint32_t now_ms)
{
    if (p->replace && (int32_t)(now_ms - p->replace_end_ms) >= 0) {
        p->replace = false;
    }
    return p->bonded && p->replace;
}

/* a new central may pair now and take the bond: bond, in time, fewer than CN_PAIR_MAX_FAILS failures */
static inline bool cn_pair_replace_open(cn_pair_t *p, uint32_t now_ms)
{
    return cn_pair_replace_active(p, now_ms) && p->fails < CN_PAIR_MAX_FAILS;
}

static inline uint32_t cn_pair_replace_left_ms(cn_pair_t *p, uint32_t now_ms)
{
    return cn_pair_replace_active(p, now_ms) ? (uint32_t)(p->replace_end_ms - now_ms) : 0u;
}

/* the new pairing succeeded and the old bond is gone: the new central is THE bond, the window is over */
static inline void cn_pair_on_replaced(cn_pair_t *p)
{
    p->bonded = true;
    p->open = false;
    p->replace = false;
    p->fails = 0;
}

/* the current owner is securely connected: nobody has to be replaced */
static inline void cn_pair_on_owner_secure(cn_pair_t *p)
{
    p->replace = false;
}

/* the bonded identity itself pairs again inside the replace window (it lost its keys): its records are deleted by the caller, the rest of
 * the replace window becomes an ordinary pairing window (no bond, fresh failure counter). False when there is no replace window. */
static inline bool cn_pair_replace_to_window(cn_pair_t *p, uint32_t now_ms)
{
    if (!cn_pair_replace_active(p, now_ms)) {
        return false;
    }
    p->bonded = false;
    p->replace = false;
    p->open = true;
    p->end_ms = p->replace_end_ms;
    p->fails = 0;
    return true;
}

/* Which bonds survive a store that holds more than one (the replacement is in flight, or a failed attempt left a record): with a known owner
 * every other bond goes, owner stays; without a known owner everything is wiped (as before). owner_known && owner_stored. */
static inline bool cn_pair_multi_keep_owner(bool owner_known, bool owner_stored)
{
    return owner_known && owner_stored;
}

/* car wake edge for the replace window: the car state (wire values 0 unknown, 1 asleep, 2..5 awake / ready / charging, 6 going to sleep is not a wake) rises from unknown / asleep to awake */
static inline bool cn_replace_wake_edge(uint8_t prev_car_state, uint8_t car_state)
{
    return prev_car_state <= 1u && car_state >= 2u && car_state <= 5u;
}

/* ---- store maintenance at sync, orphan records (2026-12-09) ----
 * No bond is counted (our-key records = 0) but a peer-key record is left (NimBLE's overflow check counts both kinds, so it refuses every
 * pairing with SMP "unspecified reason"). There is no owner bond to protect then: wipe. The caller asks only when the bond count was read without an error
 * (an unreadable store is never wiped: the bond might exist). A peer record count of -1 means "could not be read". */
static inline bool cn_pair_sync_orphan(int bonds, int peer_records)
{
    return bonds == 0 && peer_records != 0;      /* > 0, or unreadable (-1) while the bond count itself was read fine */
}

/* ---- advertisement (scan response manufacturer data), format 2 (2026-12-09d; no compatibility with format 1) ----
 * FF FF <flags> <gen>   (company id 0xFFFF = none assigned, then 2 bytes; the AD structure is 05 FF FF FF <flags> <gen>, length 5)
 *   flags  bit0 bonded (the adapter has a bond), bit1 pairing window open (no bond: any central may pair), bit2 blocked (a window is open but
 *          CN_PAIR_MAX_FAILS failures were reached: every pairing is dropped; unplug / release to reset), bit3 REPLACE (with a bond: the replace
 *          window is open, a new central that pairs takes the bond over; with bit2 also set it is blocked), bits 4..7 format version = 2
 *   gen    bond generation, u8, +1 on every new bond (first, or a replacement) and on every wipe of the store (kept in NVS) */
#define CN_ADV_FORMAT      2u
#define CN_ADV_F_BONDED    0x01u
#define CN_ADV_F_WINDOW    0x02u
#define CN_ADV_F_BLOCKED   0x04u
#define CN_ADV_F_REPLACE   0x08u
#define CN_ADV_MFG_LEN     4u

static inline uint8_t cn_adv_flags(bool bonded, bool window_open, bool replace_open, uint8_t fails)
{
    uint8_t f = (uint8_t)(CN_ADV_FORMAT << 4);
    if (bonded) {
        f |= CN_ADV_F_BONDED;
        if (replace_open) {
            f |= CN_ADV_F_REPLACE;
            if (fails >= CN_PAIR_MAX_FAILS) {
                f |= CN_ADV_F_BLOCKED;
            }
        }
    } else if (window_open) {
        f |= CN_ADV_F_WINDOW;
        if (fails >= CN_PAIR_MAX_FAILS) {
            f |= CN_ADV_F_BLOCKED;
        }
    }
    return f;
}

static inline void cn_adv_mfg(uint8_t out[CN_ADV_MFG_LEN], bool bonded, bool window_open, bool replace_open, uint8_t fails, uint8_t gen)
{
    out[0] = 0xFFu;
    out[1] = 0xFFu;
    out[2] = cn_adv_flags(bonded, window_open, replace_open, fails);
    out[3] = gen;
}

/* Passkey mode: 6 digits from 32 random bits. Bias (about 0.02 %) is irrelevant for a per-board label secret. */
static inline uint32_t cn_passkey_from_random(uint32_t r)
{
    return r % 1000000u;
}

#endif
