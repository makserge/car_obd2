#!/bin/sh
# Self test of scripts/check_web.sh: it must PASS on a clean copy and FAIL on every mutation below (each applied to a fresh
# scratch copy; the repository is never modified). A mutation that does not change its file is itself a failure.
# The mutations run in parallel (WEB_SELFTEST_JOBS, default 4).
ROOT=$(cd "$(dirname "$0")/.." && pwd)
T=$(mktemp -d 2>/dev/null || echo /tmp/cn_web_self_$$)
mkdir -p "$T"
trap 'rm -rf "$T"' EXIT
fail=0
n=0
JOBS=${WEB_SELFTEST_JOBS:-4}
running=0
(cd "$ROOT" && tar cf "$T/src.tar" components/cn_web components/cn_ota components/cn_codec main scripts/check_web.sh) || { echo "WEB SELFTEST FAIL: cannot copy the tree"; exit 1; }
new_tree() { rm -rf "$1"; mkdir -p "$1"; (cd "$1" && tar xf "$T/src.tar"); }
check() { WEB_ROOT="$1" sh "$1/scripts/check_web.sh" >"$1.out" 2>&1; }
throttle() { running=$((running + 1)); if [ "$running" -ge "$JOBS" ]; then wait; running=0; fi; }
# mut <label> <file> <sed script>
mut() {
    n=$((n + 1)); D="$T/j$n"
    (
        new_tree "$D"
        cp "$D/$2" "$D.orig"
        sed -i "$3" "$D/$2"
        if cmp -s "$D.orig" "$D/$2"; then echo "WEB SELFTEST FAIL: mutation '$1' did not change $2" > "$D.fail"; exit 0; fi
        if check "$D"; then echo "WEB SELFTEST FAIL: '$1' was not detected" > "$D.fail"; fi
        rm -rf "$D"
    ) &
    throttle
}
# app <label> <file> <text appended>
app() {
    n=$((n + 1)); D="$T/j$n"
    (
        new_tree "$D"
        printf '%s\n' "$3" >> "$D/$2"
        if check "$D"; then echo "WEB SELFTEST FAIL: '$1' was not detected" > "$D.fail"; fi
        rm -rf "$D"
    ) &
    throttle
}
# the clean tree passes
new_tree "$T/clean"
check "$T/clean" || { echo "WEB SELFTEST FAIL: the clean tree does not pass check_web.sh:"; cat "$T/clean.out"; exit 1; }
C=components/cn_web/src/cn_web_core.c; H=components/cn_web/include/cn_web.h; L=components/cn_web/src/cn_web_log.c
W=main/ota_web.c; G=main/ota_glue.c; M=main/main.c; K=main/Kconfig.projbuild
mut "window opens without the cn_ota BEGIN interlocks" $C 's/cn_ota_interlock_begin(gate_open, env)/CN_OTA_OK/'
mut "the open window ignores bus / car / V12" $C 's/cn_ota_interlock_session(true, env)/CN_OTA_OK/'
mut "no heap check" $C 's/free_heap < CN_WEB_MIN_HEAP/0/'
mut "token compared with strcmp" $C 's/unsigned diff = len != CN_WEB_TOKEN_HEX ? 1u : 0u;/unsigned diff = strcmp(tok != NULL ? tok : "", w->token) != 0;/'
mut "token difference not accumulated over every byte" $C 's/diff |= c ^ (unsigned)(uint8_t)w->token\[i\];/diff = c ^ (unsigned)(uint8_t)w->token[i];/'
mut "no lockout" $C 's/        cn_webwin_close(w, now, CN_WEB_CLOSE_LOCKOUT);//'
mut "credentials not wiped" $C 's/^    memset(w->token, 0, sizeof w->token);$//'
mut "Host not checked" $C 's/!host_ok(rq->host)/0/'
mut "Origin not checked" $C 's/!origin_ok(rq->origin)/0/'
mut "token not checked" $C 's/cn_webwin_token_check(w, rq->token, now)/1/'
mut "mutating request allowed while closing" $C 's/post \&\& w->st != CN_WEB_ON/0/'
mut "window of 60 min" $H '/CN_WEB_WINDOW_MS/s/(10u/(60u/'
mut "30 token tries" $H 's/^\(#define CN_WEB_MAX_BAD_TOKENS *\)3u/\130u/'
mut "any Host" $H 's/"192.168.4.1"/"0.0.0.0"/'
mut "log not quiet after init" $L 's/l->level = CN_WL_OFF;/l->level = CN_WL_INFO;/'
mut "lines stored unscrubbed" $L 's/(void)cn_weblog_scrub(l, buf, sizeof buf);//'
mut "OFF still captures" $L 's/return l->level != CN_WL_OFF \&\& /return /'
app "web log writes the RTC debug log" $L 'static void zz(void) { cn_dlog_push(0, 0, 0, 0); }'
mut "SoftAP open" $W 's/WIFI_AUTH_WPA2_PSK/WIFI_AUTH_OPEN/'
mut "four stations" $W 's/max_connection = 1;/max_connection = 4;/'
mut "STA mode" $W 's/esp_wifi_set_mode(WIFI_MODE_AP)/esp_wifi_set_mode(WIFI_MODE_APSTA)/'
mut "upload without the gate" $W 's/cn_web_upload_check(&s_web, rq, now_ms())/0/'
mut "h_any bypasses cn_web_handle" $W 's/cn_web_handle(&s_web, &rq, buf, CN_WEB_RESP_MAX, now_ms(), &rs);/rs.status = 200;/'
mut "log level not restored" $W 's/    esp_log_level_set("\*", s_log_default);//'
mut "owner switch without the busy guard" $W 's/s_up_busy || ota_glue_busy()/false/'
mut "owner request does more than leave the request" $W 's/^    s_owner_req = mode;/    s_owner_req = mode; ota_glue_set_web_hold(false);/'
app "an HTTP route changes the owner switch" components/cn_web/src/cn_web_http.c 'static void zz(cn_web_t *w) { (void)cn_webwin_set_owner(\&w->win, 0, 0); }'
app "web code writes flash" $W 'static void zz(void) { esp_ota_set_boot_partition(0); }'
app "web code drives cn_ota" $W 'static void zz(void) { cn_ota_on_data(0, 0, 0, 0, 0); }'
app "web code touches NVS" $W 'static void zz(void) { nvs_open(0, 0, 0); }'
app "web code reaches the CAN side" $W 'static void zz(void) { hal_can_tx_probe(); }'
app "portable core includes an IDF header" components/cn_web/src/cn_web_http.c '#include "freertos/FreeRTOS.h"'
app "portable core includes a HAL header" components/cn_web/src/cn_web_up.c '#include "hal_esp32s3.h"'
mut "web chunks accepted without owning the session" $G '/^static void web_msg/,/^}/s/        if (s_web_owner) {/        if (1) {/'
mut "web ABORT without owning the session" $G 's/s_web_owner \&\& (op == CN_OTA_OP_ABORT/(op == CN_OTA_OP_ABORT/'
mut "web ctl accepts STATUS / WIFI_ON" $G 's/ \&\& op != CN_OTA_OP_REBOOT) {/) {/'
app "glue uses web code outside the option" $G 'void zz(void) { ota_web_on_notify(0, 0); }'
app "main uses web code outside the option" $M 'static void yy(void) { web_post(0, 0); }'
mut "permanent mode without the web UI" $K '/config CARNAV_WEB_PERMANENT/,/help/s/depends on CARNAV_WEB_UI/depends on CARNAV_REAL_POLLING/'
# WEB-7 permanent mode (2026-12-03)
mut "open AP outside the permanent glue" $W 's/^    wc.ap.authmode = WIFI_AUTH_WPA2_PSK; /    wc.ap.authmode = WIFI_AUTH_OPEN; /'
mut "open AP with a passphrase set" $W "s/pw\[0\] == '\\\\0' ? WIFI_AUTH_OPEN/1 ? WIFI_AUTH_OPEN/"
app "CN_WEB_PERMANENT forced in a header" $H '#define CN_WEB_PERMANENT 1'
mut "CN_WEB_PERMANENT always defined" components/cn_web/CMakeLists.txt 's/^if(CONFIG_CARNAV_WEB_PERMANENT)$/if(1)/'
mut "low V12 does not close the permanent AP" $C 's/    if (cn_web_v12_low(env)) {/    if (0) {/'
mut "low V12 level below the core's" $C 's/e->v12_mv < CN_OTA_V12_ABORT_MV/e->v12_mv < 9000u/'
mut "park hold without an end" $C 's/(uint32_t)(now - w->awake_ms) >= w->hold_ms/0/'
mut "raw interlock without the commit rules" $C 's/cn_ota_interlock_commit(true, e)/CN_OTA_OK/'
mut "raw update while the car is awake" components/cn_web/src/cn_web_http.c 's/cn_web_raw_interlock(env, true)/CN_OTA_OK/'
mut "raw update without Host / Origin" components/cn_web/src/cn_web_http.c '/^int cn_web_raw_update_check/,/^}/s/cn_web_authorize(&w->win, rq, false, now)/0/'
mut "raw update in the windowed mode" components/cn_web/src/cn_web_http.c 's/    if (!w->win.permanent) {/    if (0) {/'
mut "raw upload without its gate" $W 's/cn_web_raw_update_check(&s_web, rq, &env, now_ms(), &why)/0/'
mut "raw upload not re-checked per block" $W 's/cn_web_raw_interlock(&env, false)/CN_OTA_OK/'
mut "boot switch without the parked check" $W '/^static esp_err_t h_raw_update/,/^}/{/ota_glue_web_raw_finish/,$!s/cn_web_raw_interlock(&env, true)/CN_OTA_OK/}'
mut "web hold not set" $W 's/ota_glue_set_web_hold(hold);/ota_glue_set_web_hold(true);/'
mut "passphrase in another NVS namespace" $W 's/^#define WEB_NVS_NS "cn_web"$/#define WEB_NVS_NS "nimble_bond"/'
mut "NVS outside the passphrase store" $W 's/^static int on_psk(void \*ctx, const char \*psk, size_t len)$/static int on_psk(void *ctx, const char *psk, size_t len) { nvs_handle_t q; (void)nvs_open("x", 0, \&q); }\nstatic int on_psk2(void *ctx, const char *psk, size_t len)/'
mut "ota_web.c always built" main/CMakeLists.txt 's/^set(CN_MAIN_SRCS "main.c" "ota_glue.c")/set(CN_MAIN_SRCS "main.c" "ota_glue.c" "ota_web.c")/'
# WEB-8: the web page's batch request (2026-12-04)
mut "poll route not POST only" components/cn_web/src/cn_web_http.c 's/strcmp(p, "\/api\/poll") == 0 || strcmp(p, "\/api\/poll\/stop") == 0 ||/strcmp(p, "\/api\/poll\/stop") == 0 ||/'
mut "rate limit removed" components/cn_web/src/cn_web_http.c 's/start \&\& w->have_poll \&\& (uint32_t)(now - w->last_poll_ms) < CN_WEB_POLL_MIN_MS/false/'
mut "rate limit weakened (0 ms)" components/cn_web/include/cn_web.h 's/^#define CN_WEB_POLL_MIN_MS 2000u/#define CN_WEB_POLL_MIN_MS 0u/'
mut "busy answer changed" components/cn_web/src/cn_web_http.c 's/\\"busy\\":true/\\"busy\\":false/'
mut "callback ignores start / stop" components/cn_web/src/cn_web_http.c 's/w->on_poll(w->ctx, mode);/w->on_poll(w->ctx, CN_WEB_POLL_DASH);/'
mut "second on_poll call site" components/cn_web/src/cn_web_http.c 's/^    if (strcmp(p, "\/api\/close") == 0) {/    if (strcmp(p, "\/api\/close") == 0) { if (w->on_poll != NULL) { w->on_poll(w->ctx, CN_WEB_POLL_DASH); }/'
mut "glue on_poll does more than the hook" main/ota_web.c 's/^        s_poll_hook(mode);/        s_poll_hook(mode); s_poll_hook(1);/'
mut "glue on_poll not wired" main/ota_web.c 's/^    s_web.on_poll = on_poll;//'
mut "web hook calls something else" main/main.c 's/^        cn_fsm_post_web_poll(&g_fsm, mode == CN_WEB_POLL_DASH);/        cn_fsm_post_web_poll(\&g_fsm, true);/'
mut "web hook not registered" main/main.c 's/^    ota_web_set_poll_hook(web_poll_hook);//'
mut "web glue calls the core itself" main/ota_web.c 's/^    (void)ctx;\n    if (s_poll_hook/XX/;s/^        s_poll_hook(mode);/        cn_fsm_post_web_poll(NULL, 1);/'
mut "page polls every 1 s" components/cn_web/src/cn_web_html.c 's/setTimeout(ptick,2500)/setTimeout(ptick,1000)/'
mut "page polls every 2 s" components/cn_web/src/cn_web_html.c 's/setTimeout(ptick,2500)/setTimeout(ptick,2000)/'
mut "page loop ignores Stop" components/cn_web/src/cn_web_html.c 's/if(!pon)return;pq(true)/pq(true)/'
mut "page keeps polling after it is closed" components/cn_web/src/cn_web_html.c "s/window.addEventListener('pagehide',pend);//"
mut "page keeps polling while hidden (no visibilitychange)" components/cn_web/src/cn_web_html.c "s/document.addEventListener('visibilitychange',function(){if(document.hidden)pend()});//"
mut "page loop ignores a hidden page" components/cn_web/src/cn_web_html.c 's/if(document.hidden){pend();return}if(!pon)return;pq(true)/if(!pon)return;pq(true)/'
mut "page uses setInterval" components/cn_web/src/cn_web_html.c 's/pt=setTimeout(ptick,2500)}/pt=setTimeout(ptick,2500);setInterval(ptick,2500)}/'
mut "page without the Stop button" components/cn_web/src/cn_web_html.c "s/<button id='pt'>Stop<\/button>//"
mut "page without the car-data note" components/cn_web/src/cn_web_html.c 's/only while a batch runs/at all times/'
mut "page uses an unknown route" components/cn_web/src/cn_web_html.c "s|'/api/poll/stop'|'/api/can/send'|"
mut "stale never-starts text" components/cn_web/src/cn_web_html.c 's/Press Start to read the charging values (socket, cable, charger)\./Press Start to read the charging values: the web page never starts them./'
# WEB-10: EV parity (2026-12-10h): profile choice, cell check, fault codes. Every rule below must catch its mutation.
mut "cell check route not POST only" components/cn_web/src/cn_web_http.c 's/strcmp(p, "\/api\/cells\/check") == 0 || post_dtc ||/post_dtc ||/'
mut "fault-code write route also on GET" components/cn_web/src/cn_web_http.c 's/bool post_dtc = dtc_path \&\& post;/bool post_dtc = dtc_path;/'
mut "poll profile value not checked" components/cn_web/src/cn_web_http.c 's/if (pc < 0) {/if (0) {/'
mut "poll profile list widened" components/cn_web/src/cn_web_http.c 's/static const char \*const pw\[2\] = { "dash", "chg" };/static const char *const pw[3] = { "dash", "chg", "drive" };/'
mut "Charge batch without the awake check" components/cn_web/src/cn_web_http.c '/Charge batch needs the car awake/s/!web_car_awake(w)/0/'
mut "ECU value not checked" components/cn_web/src/cn_web_http.c 's/if (ei <= 0) {/if (0) {/'
mut "ECU list widened" components/cn_web/src/cn_web_http.c 's/static const char \*const ew\[3\] = { "0", "1", "2" };/static const char *const ew[4] = { "0", "1", "2", "3" };/'
mut "jobs without the awake check" components/cn_web/src/cn_web_http.c 's/^        if (!web_car_awake(w)) {$/        if (0) {/'
mut "awake check always true" components/cn_web/src/cn_web_http.c 's/return w->have_env \&\& cn_web_car_awake(&w->env);/return true;/'
mut "awake check ignores the missing environment" components/cn_web/src/cn_web_http.c 's/return w->have_env \&\& cn_web_car_awake(&w->env);/return cn_web_car_awake(\&w->env);/'
mut "job rate limit removed" components/cn_web/src/cn_web_http.c 's/if (have \&\& (uint32_t)(now - last) < (cells ? CN_WEB_CELLS_MIN_MS : CN_WEB_DTC_MIN_MS)) {/if (0) {/'
mut "fault-code rate limit weakened" components/cn_web/include/cn_web.h 's/^#define CN_WEB_DTC_MIN_MS 5000u/#define CN_WEB_DTC_MIN_MS 0u/'
mut "cell check rate limit weakened" components/cn_web/include/cn_web.h 's/^#define CN_WEB_CELLS_MIN_MS 2000u/#define CN_WEB_CELLS_MIN_MS 100u/'
mut "job callback gets a free ECU number" components/cn_web/src/cn_web_http.c 's/w->on_job(w->ctx, cells ? CN_WEB_JOB_CELLS : CN_WEB_JOB_DTC, ecu);/w->on_job(w->ctx, cells ? CN_WEB_JOB_CELLS : CN_WEB_JOB_DTC, (uint8_t)(rq->body_len));/'
mut "second on_job call site" components/cn_web/src/cn_web_http.c 's/^    if (strcmp(p, "\/api\/close") == 0) {/    if (strcmp(p, "\/api\/close") == 0) { if (w->on_job != NULL) { w->on_job(w->ctx, 1, 0); }/'
mut "job checks after the callback" components/cn_web/src/cn_web_http.c 's/^        bool have = cells ? w->have_cells : w->have_dtc;/        if (w->on_job != NULL) { (void)w->on_job(w->ctx, 1, 0); }\n        bool have = cells ? w->have_cells : w->have_dtc;/'
mut "glue on_job does more than the hook" main/ota_web.c 's/return s_job_hook != NULL ? s_job_hook(kind, ecu) : CN_WEB_JOB_NO_POLLER;/(void)s_job_hook(1, 0); return s_job_hook != NULL ? s_job_hook(kind, ecu) : CN_WEB_JOB_NO_POLLER;/'
mut "glue on_job not wired" main/ota_web.c 's/^    s_web.on_job = on_job;//'
mut "job hook not registered" main/main.c 's/^    ota_web_set_job_hook(web_job_hook);//'
mut "job hook starts the poller job itself" main/main.c 's/cn_webjob_request_dtc(&g_wjob, ecu)/(cn_poller_dtc_start(\&g_cpoller, ecu) ? 0 : 1)/'
mut "job hook calls the poller for cells" main/main.c 's/cn_webjob_request_cells(&g_wjob)/(cn_poller_cells_start(\&g_cpoller, \&g_cell) ? 0 : 1)/'
mut "poll hook passes the number on" main/main.c 's/^        cn_fsm_post_web_poll_chg(&g_fsm);/        cn_fsm_post_web_poll_chg(\&g_fsm); (void)mode;/'
mut "second post_web_poll_chg call site" main/main.c 's/^    cn_fsm_post_web_poll(&g_fsm, start);//;s/^static int web_job_hook(uint8_t kind, uint8_t ecu)$/static int web_job_hook(uint8_t kind, uint8_t ecu) { cn_fsm_post_web_poll_chg(\&g_fsm); return 0; }\nstatic int web_job_hook_x(uint8_t kind, uint8_t ecu)/'
mut "page: chunk requests without the 2.1 s gap" components/cn_web/src/cn_web_html.c 's/Math.max(0,2100-/Math.max(0,100-/'
mut "page: no 12 chunk limit" components/cn_web/src/cn_web_html.c 's/ck.n>=12/ck.n>=1200/'
mut "page: no 150 s limit" components/cn_web/src/cn_web_html.c 's/>150000/>1500000/g'
mut "page: raw ECU route" components/cn_web/src/cn_web_html.c "s|'/api/dtc?ecu='+k.e|'/api/diag?ecu='+k.e|"
mut "page: profile as a number" components/cn_web/src/cn_web_html.c "s|'?p=chg'|'?p=3'|"
mut "page: unknown route for the cell check" components/cn_web/src/cn_web_html.c "s|'/api/cells/check'|'/api/cells/send'|"
mut "cancel route also starts a job" components/cn_web/src/cn_web_http.c 's/^            w->on_cancel(w->ctx);/            w->on_cancel(w->ctx); (void)w->on_job(w->ctx, 1, 0);/'
mut "cancel route needs the car awake" components/cn_web/src/cn_web_http.c 's/^            w->on_cancel(w->ctx);/            if (!web_car_awake(w)) { return; } w->on_cancel(w->ctx);/'
mut "cancel glue not wired" main/ota_web.c 's/^    s_web.on_cancel = on_cancel;//'
mut "cancel glue does more than the hook" main/ota_web.c 's/(void)s_job_hook(CN_WEB_JOB_CANCEL, 0u);/(void)s_job_hook(CN_WEB_JOB_CANCEL, 0u); (void)s_job_hook(CN_WEB_JOB_CELLS, 0u);/'
mut "cancel hook starts a job" main/main.c 's/cn_webjob_request_dtc(&g_wjob, CN_WJ_ECU_CANCEL)/cn_webjob_request_cells(\&g_wjob)/'
mut "page without the cancel route" components/cn_web/src/cn_web_html.c "s|'/api/job/cancel'|'/api/poll/stop'|"
wait
for f in "$T"/j*.fail; do
    [ -f "$f" ] || continue
    cat "$f"
    fail=1
done
[ $fail -eq 0 ] && echo "web checks self test ok ($n mutations, each detected; the clean tree passes check_web.sh)"
exit $fail
