/* SPDX-License-Identifier: Apache-2.0
 * Passive car-awake detection (spec 4.2). Never transmits. Only "foreign" frames count:
 * a frame whose id is neither a response id nor a request id of our table (INV-5). */
#ifndef CN_CAR_AWAKE_H
#define CN_CAR_AWAKE_H

#include "cn_config.h"
#include "cn_tables.h"

#define CN_AW_NBUCKETS 10u    /* 10 x 100 ms = 1 s sliding window */
#define CN_AW_HIST 100u       /* 100 samples x 100 ms = 10 s for the rolling median */

typedef struct {
    const cn_tables_t *tbl;

    /* 100 ms buckets of foreign frames: 10 closed buckets + the open one */
    uint16_t closed[CN_AW_NBUCKETS];
    uint8_t closed_idx;
    uint16_t cur;
    uint32_t bucket_start;

    /* sliding 1 s rate sampled every 100 ms, for SLEEP_DROP */
    uint16_t hist[CN_AW_HIST];
    uint8_t hist_idx, hist_n;

    uint32_t last_foreign_ms;
    uint32_t total_frames;          /* all received frames since reset (bitrate confirmation) */
    bool rx_error_sticky;           /* any RX error since reset: bitrate stays unconfirmed (safer reading) */

    uint32_t sec_start;
    uint16_t sec_min_rate;          /* minimum sliding rate seen during the current second */
    uint32_t qualify_s;

    bool dcdc_on;                   /* debounced */
    bool on_cand;  uint32_t on_since;
    bool off_cand; uint32_t off_since;
    bool v12_off;                   /* V12 < V_DCDC_OFF continuously for >= 2 s */
    bool low_cand; uint32_t low_since;

    bool drop_cand; uint32_t drop_since;
    bool sleep_drop;

    /* SILENT-BUS MODE (default false, WP2): for a car whose diagnostic bus carries NO foreign traffic until it is asked (gateway). While the
     * DC/DC is on (V12 >= V_DCDC_ON for the 2 s debounce) the car counts as awake: wake_detected is true, the bus is never "quiet", and the
     * one-second qualification needs only the DC/DC test (no 50 frames/s, no 100 confirmed frames). Everything else is unchanged: any RX
     * error since reset still blocks the qualification, V12 < V_DCDC_OFF for 2 s (v12_off) still stops polling, and with the mode off
     * nothing differs from the original behaviour. */
    bool silent_bus;
    /* 2026-12-04: the user's explicit permit to poll (app screen / EV trip / web Start). In silent-bus mode it IS the awake signal: the 12 V
     * level is NOT used any more (the ID.3's Li-ion 12 V battery makes it unreliable: 13.2 V with the car locked). Set by the FSM every tick. */
    bool permit;
} cn_car_awake_t;

void cn_car_awake_init(cn_car_awake_t *a, const cn_tables_t *t, uint32_t now);
void cn_car_awake_on_frame(cn_car_awake_t *a, const cn_can_frame_t *f, uint32_t now);
void cn_car_awake_on_rx_error(cn_car_awake_t *a, uint32_t now);
void cn_car_awake_tick(cn_car_awake_t *a, uint32_t now, uint16_t v12_mv);   /* call every 100 ms (any spacing works) */

uint32_t cn_car_awake_qualify_s(const cn_car_awake_t *a);
bool cn_car_awake_qualified(const cn_car_awake_t *a);          /* qualify >= T_QUALIFY */
bool cn_car_awake_wake_detected(const cn_car_awake_t *a);      /* >= R_WAKE foreign frames in the last 500 ms */
uint32_t cn_car_awake_quiet_ms(const cn_car_awake_t *a, uint32_t now);
uint16_t cn_car_awake_rate_1s(const cn_car_awake_t *a);
bool cn_car_awake_bitrate_confirmed(const cn_car_awake_t *a);
bool cn_car_awake_dcdc_on(const cn_car_awake_t *a);
bool cn_car_awake_v12_off(const cn_car_awake_t *a);
bool cn_car_awake_sleep_drop(const cn_car_awake_t *a);
void cn_car_awake_reset_qualify(cn_car_awake_t *a, uint32_t now);
void cn_car_awake_set_permit(cn_car_awake_t *a, bool on);
void cn_car_awake_set_silent_bus(cn_car_awake_t *a, bool on);   /* see the field: survives only until the next cn_car_awake_init */

#endif
