/* SPDX-License-Identifier: Apache-2.0
 * MED-A: behavioural tests of components/hal_esp32s3/src/hal_esp32s3.c, compiled on the host against test/fake_idf.
 * The production file is included here (not copied) so the tests can see its static state. */
#include "../../components/hal_esp32s3/src/hal_esp32s3.c"

#include <stdio.h>

#include "glue.h"

/* ------------------------------------------------------------------ accessors for the other glue tests */

void glue_hal_reset(void)
{
    /* RAM is cleared by a reset; s_rtc and s_dlog (RTC no-init) are kept */
    s_nvs_ok = false;
    s_adc = NULL;
    s_cali = NULL;
    s_cali_ok = false;
    s_adc_ok = false;
    s_adc_failed = false;
    s_node = NULL;
    s_node_listen_only = false;
    s_mode = CN_CAN_STOPPED;
    s_twai_log_any = false;
    s_twai_log_ms = 0;
    s_twai_log_state = (int)TWAI_ERROR_ACTIVE;
    s_twai_log_tec = 0;
    s_twai_log_rec = 0;
    s_drops_reported = 0;
    s_hwovr_reported = 0;
    memset(&s_txf, 0, sizeof s_txf);
    memset(s_txbuf, 0, sizeof s_txbuf);
    s_tx_refused = 0;
    s_tx_refused_logged = 0;
    s_tx_refused_log_ms = 0;
    s_tx_refused_log_any = false;
    s_dlog_open = false;
    s_rise_wake = false;                      /* 2026-12-09f: RAM, per boot */
    s_owner = NULL;
    s_owner_violations = 0;
    memset(&s_hal, 0, sizeof s_hal);
    s_log_mux.count = 0;
    s_crit_mux.count = 0;
}

void glue_hal_rtc_garbage(void)
{
    memset(&s_rtc, 0xA5, sizeof s_rtc);
    memset(&s_dlog, 0x5A, sizeof s_dlog);
}

void glue_hal_rx(uint32_t frames)
{
    twai_rx_done_event_data_t ev = { 0 };
    for (uint32_t i = 0; i < frames && fk.cbs.on_rx_done != NULL; i++) {
        fk.rx_pending++;
        (void)fk.cbs.on_rx_done(fk.node, &ev, fk.cb_user);
    }
}

bool glue_hal_node_alive(void)
{
    return s_node != NULL;
}

int glue_hal_mode(void)
{
    return (int)s_mode;
}

/* ------------------------------------------------------------------ helpers */

static const cn_hal_t *H;

static void fresh(void)
{
    fake_reset_world();
    glue_hal_reset();
    (void)hal_init();
    H = hal_get();
    fake_clear_calls();
}

static const char *TXMSG = "real CAN transmit is disabled in this build (commented out until the bench tests passed)";

/* ------------------------------------------------------------------ RX (BLK-2, MED-2) */

static void hal_rx_exactly_one_receive_per_callback(void)
{
    fresh();
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    CN_ASSERT(fk.cbs.on_rx_done != NULL);
    twai_rx_done_event_data_t ev = { 0 };
    fk.rx_pending = 5;                                     /* even with more latched, ONE callback = ONE receive */
    (void)fk.cbs.on_rx_done(fk.node, &ev, fk.cb_user);
    CN_ASSERT_EQ(fk.rx_calls, 1);
    cn_can_frame_t f;
    CN_ASSERT_EQ(H->can_rx(H->ctx, &f), 1);
    CN_ASSERT_EQ(f.len, 8);
    CN_ASSERT_EQ(f.data[0], 0xA0);
    CN_ASSERT_EQ(H->can_rx(H->ctx, &f), 0);
    (void)fk.cbs.on_rx_done(fk.node, &ev, fk.cb_user);
    (void)fk.cbs.on_rx_done(fk.node, &ev, fk.cb_user);
    CN_ASSERT_EQ(fk.rx_calls, 3);
    CN_ASSERT_EQ(H->can_rx(H->ctx, &f), 1);
    CN_ASSERT_EQ(H->can_rx(H->ctx, &f), 1);
    CN_ASSERT_EQ(H->can_rx(H->ctx, &f), 0);
    fk.rx_pending = 0;                                     /* a callback with nothing latched: one call, nothing queued */
    (void)fk.cbs.on_rx_done(fk.node, &ev, fk.cb_user);
    CN_ASSERT_EQ(fk.rx_calls, 4);
    CN_ASSERT_EQ(H->can_rx(H->ctx, &f), 0);
}

/* 2026-12-10h: the RX wake. While a request is outstanding the owner arms it (hal_rx_wake_arm) and every received frame notifies the owner task
 * from the interrupt; disarmed (passive listening) nothing is notified. A frame that arrived before the arming is reported by the arm call. */
static void hal_rx_wake_notifies_the_owner_task_only_while_armed(void)
{
    fresh();
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    hal_set_owner_task(xTaskGetCurrentTaskHandle());
    uint32_t g0 = fk.notify_gives;
    glue_hal_rx(3);                                        /* not armed: three frames, no notification */
    CN_ASSERT_EQ(fk.notify_gives, g0);
    CN_ASSERT(hal_rx_wake_arm(true));                      /* armed with frames already waiting: the caller must not block */
    glue_hal_rx(2);
    CN_ASSERT_EQ(fk.notify_gives, g0 + 2u);
    cn_can_frame_t f;
    int n = 0;
    while (H->can_rx(H->ctx, &f) == 1) {
        n++;
    }
    CN_ASSERT_EQ(n, 5);                                    /* the ring holds all five frames, armed or not */
    CN_ASSERT(!hal_rx_wake_arm(true));                     /* nothing waiting any more */
    (void)hal_rx_wake_arm(false);
    glue_hal_rx(1);
    CN_ASSERT_EQ(fk.notify_gives, g0 + 2u);                /* disarmed again */
    hal_set_owner_task(NULL);
    CN_ASSERT_EQ(hal_owner_violations(), 0u);
}

static void hal_rx_overflow_is_reported_as_rx_error(void)
{
    fresh();
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    glue_hal_rx(1100);                                     /* ring of 1024 (one slot empty): 77 dropped */
    cn_can_status_t st;
    H->can_status(H->ctx, &st);
    CN_ASSERT(st.rx_error);
    CN_ASSERT_EQ(fake_log_count("RX ring overflow"), 1);
    H->can_status(H->ctx, &st);
    CN_ASSERT(!st.rx_error);                               /* reported once, flags are "since last read" */
    CN_ASSERT_EQ(fk.log_in_crit, 0);
}

/* 2026-12-03: with CONFIG_TWAI_ERRATA_FIX_LISTEN_ONLY_DOM (on in every real build) IDF starts a listen-only node with
 * REC = 128, so the driver says ERROR_PASSIVE on a silent, healthy bus (VW ID.3 diagnostic bus). That artifact must not
 * reach the core (it kept the gate shut: "car awake (passive)"), while real RX errors, error frames and bus-off still
 * do. In NORMAL mode a driver ERROR_PASSIVE is real and still faults (INV-10). */
static void hal_listen_only_errata_passive_is_ignored(void)
{
    fresh();
    cn_can_status_t st;
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    fk.twai_state = TWAI_ERROR_PASSIVE;                    /* what twai_node_enable stores in listen-only */
    fk.twai_rec = 128;
    twai_state_change_event_data_t ev = { .old_sta = TWAI_ERROR_ACTIVE, .new_sta = TWAI_ERROR_PASSIVE };
    (void)fk.cbs.on_state_change(fk.node, &ev, fk.cb_user);
    H->can_status(H->ctx, &st);
    CN_ASSERT(!st.error_passive);
    CN_ASSERT(!st.bus_off && !st.rx_error && !st.error_frame);
    CN_ASSERT_EQ(st.rec, 0);                               /* the artificial 128 is shown as 0 */
    CN_ASSERT_EQ(fake_log_count("listen-only errata artifact"), 1);
    /* a REC above the artifact (real RX errors on top) is shown as it is */
    fk.twai_rec = 140;
    H->can_status(H->ctx, &st);
    CN_ASSERT(!st.error_passive);
    CN_ASSERT_EQ(st.rec, 140);
    /* real errors still go through unchanged */
    twai_error_event_data_t ee = { 0 };
    (void)fk.cbs.on_error(fk.node, &ee, fk.cb_user);
    H->can_status(H->ctx, &st);
    CN_ASSERT(st.rx_error && st.error_frame && !st.error_passive);
    fk.twai_state = TWAI_ERROR_BUS_OFF;
    H->can_status(H->ctx, &st);
    CN_ASSERT(st.bus_off);
    ev.new_sta = TWAI_ERROR_BUS_OFF;
    (void)fk.cbs.on_state_change(fk.node, &ev, fk.cb_user);
    fk.twai_state = TWAI_ERROR_ACTIVE;
    H->can_status(H->ctx, &st);
    CN_ASSERT(st.bus_off);                                 /* the bus-off event is reported even after recovery */
    /* NORMAL: the same driver state is a real error passive and still faults */
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_NORMAL), 0);
    fk.twai_state = TWAI_ERROR_PASSIVE;
    fk.twai_rec = 128;
    H->can_status(H->ctx, &st);
    CN_ASSERT(st.error_passive);
    CN_ASSERT_EQ(st.rec, 128);
    fk.twai_state = TWAI_ERROR_ACTIVE;
    ev.new_sta = TWAI_ERROR_PASSIVE;
    (void)fk.cbs.on_state_change(fk.node, &ev, fk.cb_user);
    H->can_status(H->ctx, &st);
    CN_ASSERT(st.error_passive);                           /* the event alone is enough in NORMAL */
    /* stopped: no node, no listen-only flag left behind */
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_STOPPED), 0);
    CN_ASSERT(!s_node_listen_only);
    CN_ASSERT_EQ(fk.tx_calls, 0);
    CN_ASSERT_EQ(fk.log_in_crit, 0);
}

/* the state log is rate-limited (one line per 2 s) but never loses the latest values, and a clean controller is silent */
static void hal_twai_state_log_is_rate_limited(void)
{
    fresh();
    cn_can_status_t st;
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    H->can_status(H->ctx, &st);
    CN_ASSERT_EQ(fake_log_count("TWAI state"), 0);
    fk.twai_state = TWAI_ERROR_WARNING;
    fk.twai_rec = 100;
    H->can_status(H->ctx, &st);
    CN_ASSERT_EQ(fake_log_count("TWAI state"), 1);
    fk.twai_rec = 101;
    H->can_status(H->ctx, &st);
    fk.twai_rec = 102;
    H->can_status(H->ctx, &st);
    CN_ASSERT_EQ(fake_log_count("TWAI state"), 1);         /* inside 2 s: held back */
    fake_advance_ms(2000);
    H->can_status(H->ctx, &st);
    CN_ASSERT_EQ(fake_log_count("TWAI state"), 2);
    CN_ASSERT_EQ(fake_log_count("rec 102"), 1);            /* the latest value, not a lost one */
    fake_advance_ms(5000);
    H->can_status(H->ctx, &st);
    CN_ASSERT_EQ(fake_log_count("TWAI state"), 2);         /* no change, no line */
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_STOPPED), 0);
}

/* ------------------------------------------------------------------ TX commented out (2026-11-18) */

static void hal_listen_only_node_never_routes_tx(void)
{
    fresh();
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    CN_ASSERT_EQ(fk.nodes_created, 1);
    CN_ASSERT_EQ(fk.last_cfg.io_cfg.tx, -1);
    CN_ASSERT_EQ(fk.last_cfg.io_cfg.rx, BOARD_CAN_RX_GPIO);
    CN_ASSERT_EQ(fk.last_cfg.flags.enable_listen_only, 1);
    CN_ASSERT_EQ(fk.last_cfg.tx_queue_depth, 1);     /* >= 1: depth 0 leaves no TX queue and the driver asserts */
    CN_ASSERT_EQ(fk.last_cfg.fail_retry_cnt, 0);
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_STOPPED), 0);
    CN_ASSERT_EQ(fk.nodes_alive, 0);
}

/* round-3 M2 / WP3 follow-up (2026-12-02): the run-time refusal follows the fw-info record the image carries (TX_BUILT
 * bit), the very bit the signing tool and the device's OTA core look at: record and behaviour cannot disagree. Before
 * WP3 that bit (and HAL_REAL_TX_BUILT) was always 0 and NORMAL mode was always refused; WP3 made both 1, the normal
 * shipped state (CORE_TX_PLAN.md section 8). The final _Static_assert(HAL_REAL_TX_BUILT == 1) of hal_esp32s3.c
 * (compiled into this test as well) now refuses a later redefinition back to 0 at compile time. */
static void hal_tx_disabled_agrees_with_the_fw_info_record(void)
{
    fresh();
    const uint8_t *fi = hal_fw_info();
    CN_ASSERT((fi[24] & 0x01u) != 0u);                     /* record: TX_BUILT 1 */
    CN_ASSERT(HAL_REAL_TX_BUILT == 1);
    CN_ASSERT(H->tx_disabled != NULL && !H->tx_disabled(H->ctx));
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_NORMAL), 0);
    CN_ASSERT_EQ(H->can_get_mode(H->ctx), CN_CAN_NORMAL);
    CN_ASSERT_EQ(fk.tx_calls, 0);                          /* a mode change alone transmits nothing */
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_STOPPED), 0);
}

/* 2026-12-02 (WP3 follow-up): before WP3 this test proved NORMAL mode stayed refused forever ("commented out"). WP3
 * made TX built in the normal, shipped state, so NORMAL mode is now accepted: this proves the mirror invariant, that
 * accepting it does not come with surprises (the refusal log path (TXMSG) never fires, no frame is transmitted by a
 * mode change alone, and asking again while already NORMAL is a no-op, not a fresh node). */
static void hal_normal_mode_is_accepted_now_that_tx_is_built_in(void)
{
    fresh();
    CN_ASSERT(H->tx_disabled != NULL && !H->tx_disabled(H->ctx));
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    int created = fk.nodes_created;
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_NORMAL), 0);
    CN_ASSERT_EQ(fk.nodes_created, created + 1);           /* leaving LISTEN_ONLY recreates the node, now with TX routed */
    CN_ASSERT(glue_hal_node_alive());
    CN_ASSERT_EQ(H->can_get_mode(H->ctx), CN_CAN_NORMAL);
    CN_ASSERT_EQ(fake_count("twai_new_node_onchip tx=-1"), 1);   /* only the earlier LISTEN_ONLY node had tx=-1 */
    for (int i = 0; i < 50; i++) {
        fake_advance_ms(100);
        CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_NORMAL), 0);   /* already NORMAL: a no-op, not a new node */
    }
    CN_ASSERT_EQ(fk.nodes_created, created + 1);
    CN_ASSERT_EQ(fake_log_count(TXMSG), 0);                /* the refusal path never runs once TX is built in */
    CN_ASSERT_EQ(fake_count("twai_node_transmit"), 0);     /* a mode change alone transmits nothing */
    CN_ASSERT_EQ(fk.log_in_crit, 0);
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_STOPPED), 0);
}

/* 2026-12-02 (WP3 follow-up): before WP3 this proved the transmit was refused even once every precondition (mode,
 * length, single-shot, free slot) was met, because the real driver call was commented out. WP3 uncommented it, so the
 * mirror is now true: once every precondition is met, the one live call actually reaches the driver, exactly once.
 * The OTHER refusal reasons (not single-shot, too long, slot busy) are unrelated to TX being built in and are checked
 * FIRST here, while the slot is still free, so they are not confused with the slot becoming busy after a real send. */
static void hal_can_tx_sends_once_every_precondition_is_met_else_refuses(void)
{
    fresh();
    CN_ASSERT_EQ(node_create(false), ESP_OK);
    s_mode = CN_CAN_NORMAL;
    cn_can_frame_t f = { 0x7E0u, false, 8u, { 0x03, 0x22, 0xF1, 0x90, 0xAA, 0xAA, 0xAA, 0xAA } };
    CN_ASSERT_EQ(H->can_tx(H->ctx, &f, false), -1);        /* not single shot */
    cn_can_frame_t too_long = f;
    too_long.len = 9;
    CN_ASSERT_EQ(H->can_tx(H->ctx, &too_long, true), -1);  /* too long */
    CN_ASSERT(cn_txslot_try_acquire(&s_txslot));
    CN_ASSERT_EQ(H->can_tx(H->ctx, &f, true), -1);         /* slot busy: refused, slot untouched */
    CN_ASSERT(cn_txslot_busy(&s_txslot));
    cn_txslot_release(&s_txslot);
    CN_ASSERT_EQ(s_tx_refused, 0);                         /* none of the above is the TX-disabled refusal: not logged, not counted */
    CN_ASSERT_EQ(fake_log_count(TXMSG), 0);
    CN_ASSERT_EQ(fk.tx_calls, 0);
    /* now every precondition holds: the single live call goes to the real driver, exactly once */
    portMUX_TYPE gate_mux = portMUX_INITIALIZER_UNLOCKED;
    fake_crit_enter(&gate_mux);                            /* the gate calls can_tx inside its critical section */
    int r = H->can_tx(H->ctx, &f, true);
    fake_crit_exit(&gate_mux);
    CN_ASSERT_EQ(r, 0);
    CN_ASSERT_EQ(fk.tx_calls, 1);
    CN_ASSERT_EQ(fake_count("twai_node_transmit"), 1);
    CN_ASSERT(cn_txslot_busy(&s_txslot));                  /* held until the tx_done callback, not released on success */
    CN_ASSERT(s_txf.buffer == s_txbuf);
    CN_ASSERT_EQ(s_txf.buffer_len, 8);
    CN_ASSERT_EQ(s_txf.header.id, 0x7E0);
    CN_ASSERT(memcmp(s_txbuf, f.data, 8) == 0);
    CN_ASSERT_EQ(fk.log_in_crit, 0);                       /* no logging inside the gate's critical section either way */
    CN_ASSERT_EQ(fake_log_count(TXMSG), 0);                /* a successful transmit is never the TX-disabled message */
    CN_ASSERT_EQ(s_tx_refused, 0);
    /* release the slot the way the real tx_done callback would, then tear down */
    twai_tx_done_event_data_t ev = { NULL, true };
    CN_ASSERT(fk.cbs.on_tx_done != NULL);
    if (fk.cbs.on_tx_done != NULL) {
        (void)fk.cbs.on_tx_done(fk.node, &ev, fk.cb_user);
    }
    CN_ASSERT(!cn_txslot_busy(&s_txslot));
    s_mode = CN_CAN_STOPPED;
    node_destroy();
}

static void hal_tx_slot_is_released_by_node_destroy_and_tx_done(void)
{
    fresh();
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    CN_ASSERT(cn_txslot_try_acquire(&s_txslot));
    node_destroy();
    CN_ASSERT(!cn_txslot_busy(&s_txslot));
    s_mode = CN_CAN_STOPPED;                               /* node_destroy alone does not change the recorded mode */
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    CN_ASSERT(cn_txslot_try_acquire(&s_txslot));
    twai_tx_done_event_data_t ev = { NULL, true };
    CN_ASSERT(fk.cbs.on_tx_done != NULL);
    if (fk.cbs.on_tx_done != NULL) {
        (void)fk.cbs.on_tx_done(fk.node, &ev, fk.cb_user);
    }
    CN_ASSERT(!cn_txslot_busy(&s_txslot));
    CN_ASSERT(cn_txslot_try_acquire(&s_txslot));
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_STOPPED), 0);     /* a mode change destroys the node: slot released */
    CN_ASSERT(!cn_txslot_busy(&s_txslot));
}

/* ------------------------------------------------------------------ pins, sleep, reset (real mode) */

#ifndef CONFIG_CARNAV_MOCK_CAN
static void do_reset(void) { H->reset_request(H->ctx); }
static void do_sleep_timer(void) { hal_deep_sleep(true); }
static void do_sleep_canwake(void) { hal_deep_sleep(false); }

static void hal_real_gpio_only_on_tx_and_standby(void)
{
    fresh();
    hal_early_silent();
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_STOPPED), 0);
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    (void)H->can_set_mode(H->ctx, CN_CAN_NORMAL);
    CN_ASSERT_EQ(H->can_hard_reset(H->ctx), 0);
    CN_ASSERT_EQ(glue_call(do_sleep_timer), 3);
    CN_ASSERT_EQ(glue_call(do_reset), 1);
    const char *bad = glue_gpio_offender(BOARD_CAN_TX_GPIO, BOARD_CAN_STBY_GPIO);
    CN_ASSERT(bad == NULL);
    if (bad != NULL) {
        printf("      offending call: %s\n", bad);
    }
    char low[40];
    snprintf(low, sizeof low, "gpio_set_level %d 0", BOARD_CAN_TX_GPIO);
    CN_ASSERT_EQ(fake_count(low), 0);                      /* TXD is never driven LOW (dominant) */
    CN_ASSERT(fake_count("gpio_") > 0);
}

static void hal_real_txd_high_before_hold_and_before_restart(void)
{
    fresh();
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    fake_clear_calls();
    CN_ASSERT_EQ(glue_call(do_reset), 1);
    char lv[40], dir[40], hold[40];
    snprintf(lv, sizeof lv, "gpio_set_level %d 1", BOARD_CAN_TX_GPIO);
    snprintf(dir, sizeof dir, "gpio_set_direction %d %d", BOARD_CAN_TX_GPIO, (int)GPIO_MODE_OUTPUT);
    snprintf(hold, sizeof hold, "gpio_hold_en %d", BOARD_CAN_TX_GPIO);
    int del = fake_find(0, "twai_node_delete");
    int l = fake_find(del, lv);
    int d = fake_find(l, dir);
    int h = fake_find(d, hold);
    int r = fake_find(0, "esp_restart");
    CN_ASSERT(del >= 0 && l > del && d > l && h > d && r > h);
    CN_ASSERT_EQ(fake_find(h, "gpio_hold_dis"), -1);       /* nothing releases the hold before the restart */
#if BOARD_CAN_STBY_GPIO >= 0
    char sl[40], sh[40];
    snprintf(sl, sizeof sl, "gpio_set_level %d %d", BOARD_CAN_STBY_GPIO, BOARD_CAN_STBY_LEVEL);
    snprintf(sh, sizeof sh, "gpio_hold_en %d", BOARD_CAN_STBY_GPIO);
    int s1 = fake_find(0, sl);
    int s2 = fake_find(s1, sh);
    CN_ASSERT(s1 >= 0 && s2 > s1 && r > s2);               /* standby asserted and held before the restart */
#endif
}

static void hal_real_deep_sleep_entry_sequence(void)
{
    fresh();
    CN_ASSERT_EQ(H->can_set_mode(H->ctx, CN_CAN_LISTEN_ONLY), 0);
    fake_clear_calls();
    CN_ASSERT_EQ(glue_call(do_sleep_timer), 3);
    char lv[40], hold[40];
    snprintf(lv, sizeof lv, "gpio_set_level %d 1", BOARD_CAN_TX_GPIO);
    snprintf(hold, sizeof hold, "gpio_hold_en %d", BOARD_CAN_TX_GPIO);
    int del = fake_find(0, "twai_node_delete");
    int l = fake_find(del, lv);
    int h = fake_find(l, hold);
    int dsh = fake_find(h, "gpio_deep_sleep_hold_en");
    int dis = fake_find(dsh, "esp_sleep_disable_wakeup_source");
    int tw = fake_find(dis, "esp_sleep_enable_timer_wakeup 10000000");
    int st = fake_find(tw, "esp_deep_sleep_start");
    CN_ASSERT(del >= 0 && l > del && h > l && dsh > h && dis > dsh && tw > dis && st > tw);
    CN_ASSERT_EQ(st, fake_ncalls - 1);                     /* nothing after the sleep call */
    /* CAN-wake-only sleep (undervoltage, ADC fault): the guard period, never the 10 s poll */
    fresh();
    CN_ASSERT_EQ(glue_call(do_sleep_canwake), 3);
    CN_ASSERT(fake_find(0, "esp_sleep_enable_timer_wakeup 3600000000") >= 0);
    CN_ASSERT_EQ(fk.tx_calls, 0);
}

static bool g_fp_ret, g_fp_hv;
static void do_fast_path(void)
{
    g_fp_ret = hal_wake_fast_path(&g_fp_hv);
}

static void fast_path_world(int v12_mv)
{
    fake_reset_world();
    glue_hal_reset();
    fk.wake_cause = ESP_SLEEP_WAKEUP_TIMER;
    fk.reset_reason = ESP_RST_DEEPSLEEP;
    fk.adc_pin_mv = v12_mv * 1000 / 7250;
}

static void hal_real_fast_path_low_voltage_sleeps_at_once(void)
{
    fast_path_world(12000);
    int64_t t0 = fk.now_us;
    g_fp_ret = false;
    CN_ASSERT_EQ(glue_call(do_fast_path), 3);              /* back to deep sleep, never returned */
    CN_ASSERT(fk.now_us - t0 < 100000);                    /* one sample: well under 100 ms */
    CN_ASSERT_EQ(fake_count("nvs_flash_init"), 0);         /* no NVS, no BLE, no CAN on this path */
    CN_ASSERT_EQ(fake_count("nimble_port_init"), 0);
    CN_ASSERT_EQ(fk.nodes_created, 0);
    char hold[40];
    snprintf(hold, sizeof hold, "gpio_hold_en %d", BOARD_CAN_TX_GPIO);
    CN_ASSERT(fake_find(0, hold) >= 0 && fake_find(0, hold) < fake_find(0, "esp_deep_sleep_start"));
    CN_ASSERT(fake_find(0, "esp_sleep_enable_timer_wakeup 10000000") >= 0);
    CN_ASSERT_EQ(fk.log_in_crit, 0);
    CN_ASSERT(glue_gpio_offender(BOARD_CAN_TX_GPIO, BOARD_CAN_STBY_GPIO) == NULL);
}

static void hal_real_fast_path_confirmed_voltage_continues(void)
{
    fast_path_world(13600);
    int64_t t0 = fk.now_us;
    g_fp_ret = false;
    g_fp_hv = false;
    CN_ASSERT_EQ(glue_call(do_fast_path), 0);
    CN_ASSERT(g_fp_ret);
    CN_ASSERT(g_fp_hv);
    CN_ASSERT(fk.now_us - t0 >= 200000);                   /* confirmed over the confirm time */
    CN_ASSERT_EQ(fk.deep_sleeps, 0);
    CN_ASSERT_EQ(fake_count("nvs_flash_init"), 0);
}

static void hal_real_fast_path_failed_adc_stays_asleep(void)
{
    fast_path_world(13600);
    fk.adc_fail = true;
    CN_ASSERT_EQ(glue_call(do_fast_path), 3);
    CN_ASSERT_EQ(fake_count("nvs_flash_init"), 0);
}

static void hal_real_power_on_skips_the_fast_path(void)
{
    fake_reset_world();
    glue_hal_reset();
    fk.wake_cause = ESP_SLEEP_WAKEUP_UNDEFINED;
    g_fp_ret = false;
    g_fp_hv = true;
    CN_ASSERT_EQ(glue_call(do_fast_path), 0);
    CN_ASSERT(g_fp_ret);
    CN_ASSERT(!g_fp_hv);
    CN_ASSERT_EQ(fake_count("adc_oneshot_read"), 0);
}

/* 2026-12-09f (review 09e B1'): a timer wake is a PHYSICAL wake only as a rise: V12 below 13.5 V seen since the last window (RTC latch), and now
 * >= 14.0 V. The locked ID.3 rests at 13.2 V: that confirms the voltage (the fast path boots) but is no wake. */
static void hal_real_fast_path_rise_needs_a_low_reading_first_and_the_dcdc_level(void)
{
    fresh();                                               /* RTC valid */
    hal_vlow_latch_set(false);                             /* (earlier tests may have left the latch set) */
    CN_ASSERT(!hal_vlow_latch_get());
    /* the rest voltage, again and again: confirmed (full boot), never a rise; the latch is set by the first sample */
    for (int i = 0; i < 3; i++) {
        fast_path_world(13200);
        g_fp_ret = false;
        g_fp_hv = false;
        CN_ASSERT_EQ(glue_call(do_fast_path), 0);
        CN_ASSERT(g_fp_hv && !hal_wake_rise_confirmed());
        CN_ASSERT(hal_vlow_latch_get());
    }
    /* 13.9 V is between the levels: confirmed, no rise, the latch stays */
    fast_path_world(13900);
    CN_ASSERT_EQ(glue_call(do_fast_path), 0);
    CN_ASSERT(g_fp_hv && !hal_wake_rise_confirmed() && hal_vlow_latch_get());
    /* the car is on: >= 14.0 V after a low reading = a rise; the latch is consumed */
    fast_path_world(14800);
    CN_ASSERT_EQ(glue_call(do_fast_path), 0);
    CN_ASSERT(g_fp_hv && hal_wake_rise_confirmed());
    CN_ASSERT(!hal_vlow_latch_get());
    /* and no second rise without a new low reading (a charger that stays at 15 V opens nothing again) */
    fast_path_world(14800);
    CN_ASSERT_EQ(glue_call(do_fast_path), 0);
    CN_ASSERT(g_fp_hv && !hal_wake_rise_confirmed() && !hal_vlow_latch_get());
    /* an unconfirmed low wake (12 V: back to sleep at once) still sets the latch, the next high one is a rise */
    fast_path_world(12000);
    CN_ASSERT_EQ(glue_call(do_fast_path), 3);
    CN_ASSERT(hal_vlow_latch_get());
    fast_path_world(15000);
    CN_ASSERT_EQ(glue_call(do_fast_path), 0);
    CN_ASSERT(hal_wake_rise_confirmed() && !hal_vlow_latch_get());
    /* a power-on style boot (no fast path) never reports a rise, whatever the latch says */
    hal_vlow_latch_set(true);
    fake_reset_world();
    glue_hal_reset();
    fk.wake_cause = ESP_SLEEP_WAKEUP_UNDEFINED;
    fk.adc_pin_mv = 15000 * 1000 / 7250;
    CN_ASSERT_EQ(glue_call(do_fast_path), 0);
    CN_ASSERT(!hal_wake_rise_confirmed());
    glue_hal_rtc_garbage();                                /* leave the RTC memory as a power-on would */
}

/* 2026-12-09g (owner decision, review 09f B1''): with CARNAV_BLE_REPLACE_WAKE_S = 0 (the car image) the fast path does NO rise work: a low reading
 * arms no latch, a 14+ / 15 V wake reports no rise, the RTC latch is never touched (the sleep decision and the back-off are unchanged). */
static void hal_real_fast_path_with_the_wake_window_off_arms_no_latch_and_reports_no_rise(void)
{
    fresh();
    hal_vlow_latch_set(false);
    for (int i = 0; i < 3; i++) {
        fast_path_world(13200);
        CN_ASSERT_EQ(glue_call(do_fast_path), 0);
        CN_ASSERT(g_fp_hv && !hal_wake_rise_confirmed() && !hal_vlow_latch_get());
    }
    fast_path_world(12000);
    CN_ASSERT_EQ(glue_call(do_fast_path), 3);                  /* still back to sleep at once */
    CN_ASSERT(!hal_vlow_latch_get());
    fast_path_world(14800);
    CN_ASSERT_EQ(glue_call(do_fast_path), 0);
    CN_ASSERT(g_fp_hv && !hal_wake_rise_confirmed() && !hal_vlow_latch_get());
    fast_path_world(15000);
    CN_ASSERT_EQ(glue_call(do_fast_path), 0);
    CN_ASSERT(g_fp_hv && !hal_wake_rise_confirmed());
    glue_hal_rtc_garbage();
}
#else
static void hal_mock_drives_no_pin_in_early_silent_sleep_hold_or_fast_path(void)
{
    fresh();
    hal_early_silent();
    bool hv = true;
    CN_ASSERT(hal_wake_fast_path(&hv));
    CN_ASSERT(!hv);
    hold_quiet_pins();
    standby_set(true);
    standby_set(false);
    CN_ASSERT_EQ(fake_count("gpio_"), 0);
}
#endif

/* ------------------------------------------------------------------ debug log (cn_dlog.h) */

static void hal_debug_log_survives_a_reset_and_is_printed(void)
{
    fake_reset_world();
    glue_hal_reset();
    glue_hal_rtc_garbage();                                /* power-on: random RTC memory */
    (void)hal_init();
    CN_ASSERT_EQ(hal_log_count(), 1);                      /* corrupt ring discarded; only this boot's entry */
    hal_event(CN_EV_STATE, 0x0102u);
    hal_event(CN_EV_STOP, 5u);
    CN_ASSERT_EQ(hal_log_count(), 3);
    hal_log_entry_t e;
    CN_ASSERT(hal_log_get(1, &e));
    CN_ASSERT_EQ(e.ev, CN_EV_STATE);
    CN_ASSERT_EQ(e.arg, 0x0102);
    /* a software reset before anything was printed: the entries survive and are printed after it */
    glue_hal_reset();
    (void)hal_init();
    CN_ASSERT_EQ(hal_log_count(), 4);
    hal_dlog_print(8);
    CN_ASSERT_EQ(fake_log_count("dlog boot 1 "), 3);
    CN_ASSERT_EQ(fake_log_count("state arg 0x102"), 1);
    CN_ASSERT_EQ(fake_log_count("dlog boot 2 "), 1);
    hal_dlog_print(8);
    CN_ASSERT_EQ(fake_log_count("dlog boot"), 4);          /* printed once only */
    /* bounded: more events than the ring holds are counted as lost, never overrun */
    for (uint32_t i = 0; i < 100u; i++) {
        hal_event(CN_EV_BLE, i);
    }
    CN_ASSERT_EQ(hal_log_count(), CN_DLOG_N);
    for (int i = 0; i < 20; i++) {
        hal_dlog_print(8);
    }
    CN_ASSERT_EQ(fake_log_count("entries were overwritten before they were printed"), 1);
    CN_ASSERT_EQ(fake_log_count("dlog boot"), 4 + (int)CN_DLOG_N);
    CN_ASSERT_EQ(fk.log_in_crit, 0);
}

static void hal_owner_violation_is_recorded_in_the_debug_log(void)
{
    fresh();
    static int other_task;
    hal_set_owner_task(&other_task);                        /* the fake's current task is not this one */
    H->assert_owner(H->ctx);
    H->assert_owner(H->ctx);
    CN_ASSERT_EQ(hal_owner_violations(), 2);
    hal_dlog_print(8);
    CN_ASSERT_EQ(fake_log_count("owner_violation"), 1);
    hal_set_owner_task(NULL);
}


/* 2026-12-09f: the pure rules (cn_vrise.h), also the run-time edge: low -> high sustained 5 s opens once; the rest voltage, a short spike, a
 * wobble around 14.0 V, an invalid sample and a high start without a low sample open nothing */
static void hal_vrise_pure_rules(void)
{
    CN_ASSERT(cn_replace_wake_rule(true, false, false, false));              /* a CAN wake (not in the car image) */
    CN_ASSERT(!cn_replace_wake_rule(false, true, true, false));              /* a confirmed rest voltage: no */
    CN_ASSERT(cn_replace_wake_rule(false, true, true, true));
    CN_ASSERT(!cn_replace_wake_rule(false, true, false, true));
    CN_ASSERT(!cn_replace_wake_rule(false, false, true, true));              /* not a timer wake */
    bool latch = false;
    CN_ASSERT(!cn_vrise_wake_step(&latch, true, 15000, 15000, true) && !latch);   /* never low: no rise */
    CN_ASSERT(!cn_vrise_wake_step(&latch, true, 13200, 13200, true) && latch);
    CN_ASSERT(!cn_vrise_wake_step(&latch, true, 14500, 13800, true) && latch);    /* the confirming sample is not high enough */
    CN_ASSERT(!cn_vrise_wake_step(&latch, true, 13800, 14500, true) && latch);
    CN_ASSERT(!cn_vrise_wake_step(&latch, true, 15000, 15000, false) && latch);   /* not confirmed */
    CN_ASSERT(!cn_vrise_wake_step(&latch, false, 0, 0, true) && latch);           /* no sample at all */
    CN_ASSERT(cn_vrise_wake_step(&latch, true, 14000, 15000, true) && !latch);    /* exactly the DC/DC level counts */
    /* run-time edge */
    cn_vrise_t v;
    cn_vrise_init(&v, false);
    uint32_t t = 1000;
    for (int i = 0; i < 20; i++, t += 1000) {
        CN_ASSERT(!cn_vrise_step(&v, t, true, 13200));                       /* the locked car: rest voltage, only sets the latch */
    }
    CN_ASSERT(v.low_seen);
    for (int i = 0; i < 4; i++, t += 1000) {
        CN_ASSERT(!cn_vrise_step(&v, t, true, 15000));                       /* 0..3 s high */
    }
    CN_ASSERT(!cn_vrise_step(&v, t, true, 13200));                           /* a spike of 4 s only: nothing, and the hold starts over */
    t += 1000;
    for (int i = 0; i < 4; i++, t += 1000) {
        CN_ASSERT(!cn_vrise_step(&v, t, true, i == 2 ? 13700 : 15000));      /* a dip to 13.7 V (between the levels) restarts the hold */
    }
    CN_ASSERT(!cn_vrise_step(&v, t, false, 0));                              /* an invalid sample interrupts */
    t += 1000;
    int fired = 0;
    for (int i = 0; i < 12; i++, t += 1000) {
        fired += cn_vrise_step(&v, t, true, 15000) ? 1 : 0;
    }
    CN_ASSERT_EQ(fired, 1);                                                  /* exactly once, after 5 s high; the latch is consumed */
    CN_ASSERT(!v.low_seen);
    cn_vrise_init(&v, false);                                                /* a start at 15 V without a low sample: never */
    for (int i = 0; i < 30; i++, t += 1000) {
        CN_ASSERT(!cn_vrise_step(&v, t, true, 15000));
    }
    cn_vrise_init(&v, true);                                                 /* the RTC latch said "was low": the first 5 s high fire */
    uint32_t t0 = t;
    int n = 0;
    for (int i = 0; i < 8; i++, t += 1000) {
        n += cn_vrise_step(&v, t, true, 14100) ? 1 : 0;
    }
    CN_ASSERT_EQ(n, 1);
    CN_ASSERT(t - t0 >= 5000);
    /* 2026-12-09g (review 09f S-b): the low side is debounced */
    latch = false;
    CN_ASSERT(!cn_vrise_wake_step(&latch, true, 13200, 15000, true) && !latch);   /* only the first sample low (a low-biased reading): no arming */
    CN_ASSERT(!cn_vrise_wake_step(&latch, true, 15000, 13200, true) && !latch);   /* only the last sample low: no arming */
    CN_ASSERT(!cn_vrise_wake_step(&latch, true, 13200, 13200, true) && latch);    /* the 13.2 V rest case arms (first and last low) */
    cn_vrise_init(&v, false);                                                      /* run time: one glitch while V12 is steadily high */
    for (int i = 0; i < 5; i++, t += 1000) {
        CN_ASSERT(!cn_vrise_step(&v, t, true, 15000));
    }
    CN_ASSERT(!cn_vrise_step(&v, t, true, 13200));
    t += 1000;
    CN_ASSERT(!v.low_seen);
    for (int i = 0; i < 12; i++, t += 1000) {
        CN_ASSERT(!cn_vrise_step(&v, t, true, 15000));                             /* ... opens nothing 5 s later */
    }
    CN_ASSERT(!v.low_seen);
    CN_ASSERT(!cn_vrise_step(&v, t, true, 13200));                                 /* two low samples, then high: still nothing */
    t += 1000;
    CN_ASSERT(!cn_vrise_step(&v, t, true, 13200));
    t += 1000;
    CN_ASSERT(!cn_vrise_step(&v, t, true, 15000));
    t += 1000;
    CN_ASSERT(!v.low_seen);
    CN_ASSERT(!cn_vrise_step(&v, t, true, 13200));                                 /* low, low, invalid, low: not consecutive */
    t += 1000;
    CN_ASSERT(!cn_vrise_step(&v, t, true, 13200));
    t += 1000;
    CN_ASSERT(!cn_vrise_step(&v, t, false, 0));
    t += 1000;
    CN_ASSERT(!cn_vrise_step(&v, t, true, 13200));
    t += 1000;
    CN_ASSERT(!v.low_seen);
    for (int i = 0; i < 3; i++, t += 1000) {
        CN_ASSERT(!cn_vrise_step(&v, t, true, 13200));                             /* the 13.2 V rest case: 3 consecutive samples arm the latch */
    }
    CN_ASSERT(v.low_seen);
}
const cn_test_case_t glue_suite_hal[] = {
    { "hal_rx_exactly_one_receive_per_callback", hal_rx_exactly_one_receive_per_callback },
    { "hal_rx_wake_notifies_the_owner_task_only_while_armed", hal_rx_wake_notifies_the_owner_task_only_while_armed },
    { "hal_rx_overflow_is_reported_as_rx_error", hal_rx_overflow_is_reported_as_rx_error },
    { "hal_listen_only_errata_passive_is_ignored", hal_listen_only_errata_passive_is_ignored },
    { "hal_twai_state_log_is_rate_limited", hal_twai_state_log_is_rate_limited },
    { "hal_listen_only_node_never_routes_tx", hal_listen_only_node_never_routes_tx },
    { "hal_normal_mode_is_accepted_now_that_tx_is_built_in", hal_normal_mode_is_accepted_now_that_tx_is_built_in },
    { "hal_tx_disabled_agrees_with_the_fw_info_record", hal_tx_disabled_agrees_with_the_fw_info_record },
    { "hal_can_tx_sends_once_every_precondition_is_met_else_refuses", hal_can_tx_sends_once_every_precondition_is_met_else_refuses },
    { "hal_tx_slot_is_released_by_node_destroy_and_tx_done", hal_tx_slot_is_released_by_node_destroy_and_tx_done },
#ifndef CONFIG_CARNAV_MOCK_CAN
    { "hal_real_gpio_only_on_tx_and_standby", hal_real_gpio_only_on_tx_and_standby },
    { "hal_real_txd_high_before_hold_and_before_restart", hal_real_txd_high_before_hold_and_before_restart },
    { "hal_real_deep_sleep_entry_sequence", hal_real_deep_sleep_entry_sequence },
    { "hal_real_fast_path_low_voltage_sleeps_at_once", hal_real_fast_path_low_voltage_sleeps_at_once },
    { "hal_real_fast_path_confirmed_voltage_continues", hal_real_fast_path_confirmed_voltage_continues },
    { "hal_real_fast_path_failed_adc_stays_asleep", hal_real_fast_path_failed_adc_stays_asleep },
    { "hal_real_power_on_skips_the_fast_path", hal_real_power_on_skips_the_fast_path },
#if CONFIG_CARNAV_BLE_REPLACE_WAKE_S != 0
    { "hal_real_fast_path_rise_needs_a_low_reading_first_and_the_dcdc_level", hal_real_fast_path_rise_needs_a_low_reading_first_and_the_dcdc_level },
#else
    { "hal_real_fast_path_with_the_wake_window_off_arms_no_latch_and_reports_no_rise", hal_real_fast_path_with_the_wake_window_off_arms_no_latch_and_reports_no_rise },
#endif
#else
    { "hal_mock_drives_no_pin_in_early_silent_sleep_hold_or_fast_path", hal_mock_drives_no_pin_in_early_silent_sleep_hold_or_fast_path },
#endif
    { "hal_vrise_pure_rules", hal_vrise_pure_rules },
    { "hal_debug_log_survives_a_reset_and_is_printed", hal_debug_log_survives_a_reset_and_is_printed },
    { "hal_owner_violation_is_recorded_in_the_debug_log", hal_owner_violation_is_recorded_in_the_debug_log },
};
const size_t glue_suite_hal_n = sizeof glue_suite_hal / sizeof glue_suite_hal[0];
