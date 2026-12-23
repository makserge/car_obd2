// SPDX-License-Identifier: Apache-2.0
// 2026-12-10l: the web page script (app.js, dumped by test_web.c --dump) run against a fake DOM, a fake clock and a fake adapter. Checks the Cells check
// (progressive fill, no reset between chunks, "N / 108", Stop, stop on leaving the section), the fault codes (Waiting..., highlighted ECU, switching
// cancels the running read and shows only the selected ECU's result). Usage: node test/web/page_sim.js <app.js>
'use strict';
const fs = require('fs');
const src = fs.readFileSync(process.argv[2], 'utf8');

let now = 1000000, timers = [], tid = 0, fails = 0;
const setT = (f, ms) => { timers.push({ id: ++tid, t: now + (ms || 0), f }); return tid; };
const clearT = (id) => { timers = timers.filter((x) => x.id !== id); };
const tick = () => new Promise((r) => setImmediate(r));
async function flush() { for (let i = 0; i < 12; i++) await tick(); }
async function advance(ms) {
    const end = now + ms;
    for (;;) {
        await flush();
        timers.sort((a, b) => a.t - b.t);
        const t = timers[0];
        if (!t || t.t > end) break;
        timers.shift();
        now = Math.max(now, t.t);
        t.f();
    }
    now = end;
    await flush();
}
function check(c, msg) { if (!c) { console.log('PAGE SIM FAIL: ' + msg); fails++; } }

class El {
    constructor(id) { this.id = id; this.children = []; this.className = ''; this.textContent = ''; this.hidden = false; this.disabled = false; this.value = ''; this.onclick = null; this.max = 1; this._h = ''; }
    appendChild(c) { this.children.push(c); return c; }
    insertBefore(c) { this.children.unshift(c); return c; }
    set innerHTML(v) { this.children = []; this._h = v; }
    get innerHTML() { return this._h; }
    get firstChild() { return this.children[0]; }
    get lastChild() { return this.children[this.children.length - 1]; }
    insertRow() { const r = new El(null); r.insertCell = () => new El(null); return r; }
    // 10q: a model of the value line's text width (for the page's measured 100 / 85 / 70 % step): 0.6 em per character at 30 px, the unit at 60 %
    get scrollWidth() {
        if (!/^vl/.test(this.className)) return 0;
        const k = /k1/.test(this.className) ? 0.85 : /k2/.test(this.className) ? 0.7 : 1;
        return this.children.reduce((a, c) => a + c.textContent.length * 0.6 * 30 * k * (/^u/.test(c.className) ? 0.6 : 1), 0);
    }
    get clientWidth() { return /^vl/.test(this.className) ? srv.cw : 0; }
}
const els = {};
const docHandlers = {};
const document = {
    hidden: false,
    addEventListener(n, f) { (docHandlers[n] = docHandlers[n] || []).push(f); },
    getElementById(id) { return els[id] || (els[id] = new El(id)); },
    createElement() { return new El(null); },
    createTextNode(t) { const e = new El(null); e.textContent = t; return e; },
};
const winHandlers = {};
const window = { addEventListener(n, f) { (winHandlers[n] = winHandlers[n] || []).push(f); } };
class FakeDate extends Date { static now() { return now; } }

// ---- the fake adapter
const srv = { refuse: null, fx: 'none', cw: 144, cells: null, job: null, dtc: null, reqs: [], cancelDelay: 300, busyUntil: 0, glitch: 0 };
function resetSrv() {
    srv.cells = { base: 0, t0: 0, state: 'idle', frozen: 0, running: false };
    srv.dtc = { ecu: 0, state: 'idle', t0: 0, running: false, pend: [] };
    srv.reqs = [];
}
function cellsDoc() {
    const c = srv.cells;
    let att = c.base;
    let state = c.state;
    if (c.running) {
        att = Math.min(108, c.base + Math.floor((now - c.t0) / 100));
        if (att - c.base >= 20) { state = 'done'; c.running = false; c.base = att; c.state = 'done'; }
        else state = 'running';
    } else if (c.state === 'stopped') att = c.frozen;
    const mv = [];
    for (let i = 0; i < 108; i++) mv.push(i < att ? 3700 + (i % 5) : null);
    if (srv.glitch > 0) { srv.glitch--; for (let i = 0; i < 40; i++) mv[i] = null; }       // a response that lost the first cells
    return { state, count: 108, attempted: att, complete: att >= 108, t_ms: 1000, age_ms: att ? 1000 : null, source: 'web', mv };
}
function dtcDoc() {
    const d = srv.dtc;
    if (d.running && now - d.t0 >= 2000) {
        d.running = false;
        d.state = 'done';
        d.done = { ecu: d.ecu, t: now };
    }
    if (d.state === 'done' && d.done) {
        return { state: 'done', ecu: d.done.ecu, ecu_name: ['Battery', 'Cluster', 'Gateway'][d.done.ecu], source: 'web', age_ms: now - d.done.t, nrc: 0,
            codes: [{ code: ['P0A7F00', 'C1234', 'U0100'][d.done.ecu], raw: '0A7F00', status: 8, active: false, pending: false, confirmed: true, warning: false, since_clear: false }],
            count: 1, total: 1, more: false, active_count: 0 };
    }
    return { state: d.running ? 'running' : 'idle', ecu: d.ecu, ecu_name: 'Battery', source: 'web', age_ms: null, nrc: 0, codes: [], count: 0, total: 0, more: false, active_count: 0 };
}
function respond(status, obj) {
    return Promise.resolve({ ok: status >= 200 && status < 300, status, json: () => Promise.resolve(obj), text: () => Promise.resolve(JSON.stringify(obj)), headers: { get: () => null } });
}
function fetch(url, o) {
    const m = (o && o.method) || 'GET';
    srv.reqs.push(m + ' ' + url);
    const p = url.split('?')[0];
    if (p === '/api/status') return respond(200, { web: { mode: 'permanent', ssid: 'CarNav', ap: 'open', car_awake: true, park_hold_min: 300 }, adapter: { v12_mv: 12400 } });
    if (p === '/api/values') return respond(200, { api: 1, mock: false, bus: { read: true, link: 'listening', car: 'awake', note: '', link_code: 2 }, signals: sigDoc(srv.fx) });
    if (p === '/api/cells' && m === 'GET') return respond(200, cellsDoc());
    if (p === '/api/dtc' && m === 'GET') return respond(200, dtcDoc());
    if (p === '/api/job/cancel') {
        const t = now + srv.cancelDelay;                                  // the owner task takes the flag a moment later
        srv.busyUntil = t;
        setT(() => {
            const c = srv.cells;
            if (c.running) { c.frozen = Math.min(108, c.base + Math.floor((now - c.t0) / 100)); c.running = false; c.state = 'stopped'; c.base = c.frozen; }
            const d = srv.dtc;
            if (d.running) { d.running = false; d.state = 'idle'; d.done = null; d.late = d.ecu; }
        }, srv.cancelDelay);
        return respond(200, { ok: true });
    }
    if (srv.refuse && (p === '/api/poll' || p === '/api/cells/check' || (p === '/api/dtc' && m === 'POST'))) return respond(409, { ok: false, why: srv.refuse });
    if (p === '/api/poll' || p === '/api/poll/stop') return respond(200, { ok: true });
    if (p === '/api/cells/check') {
        if (now < srv.busyUntil || srv.cells.running || srv.dtc.running) return respond(409, { ok: false, why: 'busy' });
        const c = srv.cells;
        c.running = true; c.t0 = now; c.state = 'running';
        if (c.base >= 108) c.base = 0;
        return respond(200, { ok: true });
    }
    if (p === '/api/dtc' && m === 'POST') {
        if (now < srv.busyUntil || srv.cells.running || srv.dtc.running) return respond(409, { ok: false, why: 'busy' });
        const ecu = Number(url.split('ecu=')[1]);
        srv.dtc.running = true; srv.dtc.ecu = ecu; srv.dtc.t0 = now; srv.dtc.state = 'running'; srv.dtc.done = null;
        return respond(200, { ok: true });
    }
    return respond(404, { error: 'not found' });
}

// ---- 10q fixtures for /api/values (page tiles). The fake DOM has no layout: the text width of the value line is modelled (0.6 em per character at 30 px, the unit at 60 %).
const SIGS = ['SOC_DISPLAY', 'SOC_BMS', 'HV_POWER', 'CHARGE_POWER', 'HV_TEMP_MIN', 'HV_TEMP_MAX', 'V12_CAR', 'V12_SOC_EST', 'SPEED', 'OUTSIDE_TEMP', 'ODOMETER', 'RANGE_REMAINING',
    'HV_VOLTAGE', 'HV_CURRENT', 'V12_ADAPTER', 'ENERGY_NOW', 'CHG_LIMIT_A', 'OBC_DC_CURRENT', 'OBC_OUT_VOLTAGE', 'SOCKET_TEMP', 'CABLE_PROX', 'CELL_V_DELTA', 'CELL_V_MIN', 'CELL_V_MAX',
    'CELL_V_MIN_NO', 'CELL_V_MAX_NO', 'CELL_SOC_MIN', 'CELL_SOC_MAX', 'ENERGY_MAX', 'ENERGY_IN_TOTAL', 'ENERGY_OUT_TOTAL', 'V12_TEMP', 'V12_CURRENT'];
const TXT = { SOC_DISPLAY: '55.0', HV_CURRENT: '-10.0', SPEED: '0', ODOMETER: '1234567', CABLE_PROX: '3000', CELL_V_DELTA: '25', CELL_V_MIN: '3700', CELL_V_MAX: '3725', CELL_V_MIN_NO: '12',
    CELL_V_MAX_NO: '88', ENERGY_NOW: '30.0', ENERGY_IN_TOTAL: '64000', ENERGY_OUT_TOTAL: '60000', HV_TEMP_MIN: '5.0', HV_TEMP_MAX: '9.0' };
const LAB = { HV_VOLTAGE: 'HV voltage', HV_CURRENT: 'HV current', V12_ADAPTER: '12 V at the adapter' };
function sigDoc(fxName) {
    if (fxName === 'none') return [];
    const out = [];
    SIGS.forEach((name, i) => {
        if (fxName === 'partial' && name !== 'SOC_DISPLAY') return;
        if (fxName === 'v12fb' && name !== 'V12_ADAPTER') { out.push({ name, label: LAB[name] || name, unit: 'u', state: 'no_data', text: null }); return; }
        const state = fxName === 'v12fb' || fxName === 'v12both' ? 'fresh' : fxName === 'mix' ? ['fresh', 'stale', 'no_data', 'unavailable'][i % 4] : fxName === 'nodata' ? 'no_data' : fxName === 'unavail' ? 'unavailable' : fxName === 'partial' ? 'fresh' : fxName === 'fresh' ? 'fresh' : 'stale';
        const s = { name, label: LAB[name] || name, unit: name === 'ODOMETER' ? 'km' : 'u', state, text: state === 'no_data' || state === 'unavailable' || fxName === 'stale_null' ? null : (name === 'V12_ADAPTER' && fxName.indexOf('v12') === 0 ? '14.71' : TXT[name] || '12.5') };
        if (state === 'stale') s.age_ms = fxName === 'stale_null' ? 130000 : 12000 + (i % 3) * 61000;
        out.push(s);
    });
    return out;
}

function load() {
    for (const k of Object.keys(els)) delete els[k];
    document.getElementById('cs').hidden = true;                              // the hidden attributes of the page
    document.getElementById('cp').hidden = true;
    timers = [];
    resetSrv();
    new Function('document', 'window', 'fetch', 'setTimeout', 'clearTimeout', 'Date', 'confirm', 'URL', src)(document, window, fetch, setT, clearT, FakeDate, () => true, URL);
}
const filled = () => els.cg.children.filter((c) => c.lastChild && c.lastChild.textContent !== '').length;
const posts = (re) => srv.reqs.filter((r) => re.test(r)).length;

(async () => {
    load();
    await advance(500);
    els.b_ba.onclick();
    await advance(1500);
    check(els.cg.children.length === 108, 'the cell grid has 108 cells');
    check(els.cs.hidden === true, 'Stop is hidden while no check runs');

    // ---- progressive cells, "N / 108", Stop visible
    els.ck.onclick();
    await advance(1200);
    const n1 = filled();
    check(/^Checking \d+ \/ 108$/.test(els.cks.textContent), 'progress text is "Checking N / 108", got "' + els.cks.textContent + '"');
    check(els.cs.hidden === false && els.cp.hidden === false && els.ck.disabled === true, 'Stop and the progress bar are visible while the check runs');
    await advance(1000);
    const n2 = filled();
    check(n1 > 0 && n2 > n1, 'the grid fills progressively (' + n1 + ' then ' + n2 + ')');
    srv.glitch = 1;                                                          // one answer that lost the first cells (a chunk boundary)
    await advance(1000);
    check(filled() >= n2 && els.cg.children[0].lastChild.textContent !== '', 'the cells already read stay between chunks (no reset / flash): ' + filled() + ' of ' + n2);

    // ---- Stop
    const chunksBefore = posts(/POST \/api\/cells\/check/);
    els.cs.onclick();
    await advance(100);
    check(posts(/POST \/api\/job\/cancel/) === 1, 'Stop posts /api/job/cancel once');
    check(els.ck.disabled === false && els.cs.hidden === true && els.cp.hidden === true, 'after Stop the controls are back');
    check(els.cks.textContent === 'Stopped', 'text right after Stop is the short marker (10s: no number computed on the page): "' + els.cks.textContent + '"');
    await advance(1000);
    check(els.cks.textContent === 'Stopped: ' + srv.cells.frozen + ' / 108 read (partial)', 'text after Stop is the ADAPTER count: "' + els.cks.textContent + '" vs ' + srv.cells.frozen);
    await advance(4000);
    check(posts(/POST \/api\/cells\/check/) === chunksBefore, 'no further chunk request after Stop');
    check(/^Stopped: \d+ \/ 108 read \(partial\)$/.test(els.cks.textContent), 'the stopped state of the adapter is shown as partial: "' + els.cks.textContent + '"');
    check(filled() > 0, 'the partial result stays on screen');

    // ---- leaving the section stops the check
    els.ck.onclick();
    await advance(1500);
    const c0 = posts(/POST \/api\/job\/cancel/);
    els.b_da.onclick();
    await advance(5000);
    check(posts(/POST \/api\/job\/cancel/) === c0 + 1, 'leaving the Battery tab cancels the running check');
    check(posts(/POST \/api\/cells\/check/) <= chunksBefore + 2, 'no chunk request after leaving the tab');
    els.b_ba.onclick();
    await advance(1500);

    // ---- fault codes: waiting state, selection, switch
    load();
    await advance(500);
    els.b_ba.onclick();
    await advance(1500);
    els.d0.onclick();
    await advance(100);
    check(els.dtx.textContent === 'Battery: Waiting...', 'a running read shows "Waiting...": "' + els.dtx.textContent + '"');
    check(els.d0.className === 'on' && els.d1.className === '' && els.d2.className === '', 'the selected ECU button is highlighted');
    const dp = posts(/POST \/api\/dtc\?ecu=0/);
    els.d0.onclick();
    await advance(100);
    check(posts(/POST \/api\/dtc\?ecu=0/) === dp, 'the same ECU again while it runs does nothing');
    await advance(500);
    els.d2.onclick();                                                        // switch while the Battery read runs
    await advance(100);
    check(posts(/POST \/api\/job\/cancel/) === 1, 'switching the ECU cancels the running read');
    check(els.dtx.textContent === 'Gateway: Waiting...' && els.d2.className === 'on' && els.d0.className === '', 'the new selection is highlighted and waiting');
    check(els.dres.children.length === 0, 'nothing of the old ECU is shown');
    await advance(4000);
    check(posts(/POST \/api\/dtc\?ecu=2/) >= 2, 'the new read is started again until the adapter has taken the cancel (busy retry)');
    check(/^Gateway: 1 fault code/.test(els.dtx.textContent), 'the Gateway result is shown: "' + els.dtx.textContent + '"');
    check(els.dres.children.length > 0 && els.dres.children.every((c) => !/P0A7F00/.test(JSON.stringify(c))), 'only the selected ECU result is shown');
    check(els.d2.className === 'on', 'the selection stays highlighted after the result');
    els.d1.onclick();
    await advance(100);
    els.b_da.onclick();                                                      // leaving the section while a read runs
    await advance(500);
    check(posts(/POST \/api\/job\/cancel/) === 2, 'leaving the tab cancels a running fault-code read');

    // 10p: a hidden page (tab in the background, screen off) stops re-posting /api/poll and sends one stop; Start must be pressed again
    load();
    document.hidden = false;
    els.ps.onclick();
    await advance(6000);
    const pp = posts(/POST \/api\/poll$/);
    check(pp >= 2, 'the page re-posts /api/poll every 2.5 s while visible (' + pp + ')');
    document.hidden = true;
    (docHandlers.visibilitychange || []).forEach((f) => f());
    await advance(100);
    check(posts(/POST \/api\/poll\/stop/) === 1, 'hidden page: one /api/poll/stop');
    const pp2 = posts(/POST \/api\/poll$/);
    await advance(10000);
    check(posts(/POST \/api\/poll$/) === pp2, 'hidden page: no further /api/poll');
    document.hidden = false;
    await advance(6000);
    check(posts(/POST \/api\/poll$/) === pp2, 'visible again: nothing restarts by itself (Start must be pressed)');
    // the loop itself also checks the flag: a hidden page without a visibilitychange event (timer fires while hidden) posts nothing
    els.ps.onclick();
    await advance(100);
    const pp3 = posts(/POST \/api\/poll$/);
    document.hidden = true;
    await advance(3000);
    check(posts(/POST \/api\/poll$/) === pp3 && posts(/POST \/api\/poll\/stop/) === 2, 'hidden at the next loop tick: no post, a stop is sent');
    document.hidden = false;
    // pagehide stops it too
    load();
    els.ps.onclick();
    await advance(100);
    (winHandlers.pagehide || []).forEach((f) => f());
    await advance(100);
    check(posts(/POST \/api\/poll\/stop/) === 1, 'pagehide sends the stop');


    // ---- 10s: a restart does not keep the cells of the old partial; the 'Stopped' text goes away when a new state arrives; the marker of a stopped fault-code read is not left behind;
    // a refused request (409 why) is shown with its reason
    load();
    await advance(500);
    els.b_ba.onclick();
    await advance(1500);
    srv.cells.base = 74; srv.cells.state = 'done';                           // a partial of 74 cells is in the adapter (and on the page)
    await advance(2500);
    check(filled() === 74 && els.cks.textContent === '74 of 108 read', 'the page shows the adapter result without a press (periodic refresh): ' + filled() + ' "' + els.cks.textContent + '"');
    srv.cells.base = 0; srv.cells.state = 'idle';                            // the adapter restarts: the old 74 are gone there
    els.ck.onclick();
    await advance(1300);
    check(filled() < 20, 'a restarted check does not merge the old partial (' + filled() + ' cells on screen, not 74)');
    els.cs.onclick();
    await advance(1500);
    check(els.cks.textContent === 'Stopped: ' + srv.cells.frozen + ' / 108 read (partial)' && filled() === srv.cells.frozen, 'Stopped shows the adapter count, not the old partial: "' + els.cks.textContent + '" ' + filled() + ' vs ' + srv.cells.frozen);
    // a new job (started by the app) replaces the Stopped text
    srv.cells.running = true; srv.cells.t0 = now; srv.cells.state = 'running'; srv.cells.base = srv.cells.frozen;
    await advance(2600);
    check(/^\d+ of 108 read$/.test(els.cks.textContent), 'a new running job replaces the stale Stopped text: "' + els.cks.textContent + '"');
    srv.cells = { base: 0, t0: 0, state: 'idle', frozen: 0, running: false };   // and an idle adapter: nothing stale is left
    await advance(2600);
    check(els.cks.textContent === 'Not checked yet. Press Check.', 'an idle adapter replaces it too: "' + els.cks.textContent + '"');
    els.d0.onclick();
    await advance(200);
    els.b_da.onclick();
    await advance(300);
    els.b_ba.onclick();
    await advance(300);
    check(els.dtx.textContent === 'Choose a control unit' && els.d0.className === '', 'a fault-code read cut by leaving the tab leaves no Stopped text: "' + els.dtx.textContent + '"');
    srv.refuse = 'car_locked_or_sleeping';
    els.d1.onclick();
    await advance(300);
    check(els.dtx.textContent === 'Cluster: Car locked or asleep (12 V low)', 'fault codes refused by the lock gate say why: "' + els.dtx.textContent + '"');
    els.ck.onclick();
    await advance(300);
    check(els.cks.textContent === 'Car locked or asleep (12 V low)' && els.ck.disabled === false, 'the cell check refused by the lock gate says why: "' + els.cks.textContent + '"');
    srv.refuse = 'car_asleep';
    els.d0.onclick();
    await advance(300);
    check(els.dtx.textContent === 'Battery: Car not ready (asleep)', 'fault codes with nothing polling say car asleep: "' + els.dtx.textContent + '"');
    els.b_da.onclick();
    srv.refuse = 'car_locked_or_sleeping';
    els.ps.onclick();
    await advance(300);
    check(els.msg.textContent === 'Car locked or asleep (12 V low)' && els.msg.className === 'bad' && els.pst.textContent === 'stopped', 'Start refused by the lock gate says why: "' + els.msg.textContent + '"');
    srv.refuse = null;

    // ---- 10q: every tile has the same structure and a fixed-height card (the page CSS gives the height; the fake DOM has no layout, so this checks what the script puts into
    // the grid): the same tiles for every fixture (none left out), exactly three rows label / value / note, a dash with a reason instead of 'no data', the age first on a stale note,
    // the value stepped down 100 / 85 / 70 % by measurement (the fake DOM models the text width), and never a different number of tiles.
    const DASH = '—', MID = '·';
    const AGE = /^\d+ (s|min) ago/;
    const COUNTS = { b_da: { tiles: 11, more: 3 }, b_ch: { ctl: 11 }, b_ba: { bh: 3, bp: 9 } };
    function checkTile(t, where) {
        const ok3 = t.children.length === 3 && t.children[0].className === 'lb' && /^vl( k[12])?$/.test(t.children[1].className) && t.children[2].className === 'ag';
        check(ok3, where + ': a tile is exactly label / value / note (got ' + t.children.map((c) => c.className).join(',') + ')');
        if (!ok3) return;
        check(/^tl( w)?( x)?( h)?( old)?$/.test(t.className), where + ': tile class "' + t.className + '"');
        const v = t.children[1], n = v.children[0], note = t.children[2].textContent;
        check(n && /^n( e)?( bad| wn)?$/.test(n.className) && n.textContent !== '', where + ': the number element is "n" (+ e / bad / wn), never empty: ' + (n && n.className));
        check(n && n.textContent !== 'no data' && !/no data/.test(t.children[0].textContent + note), where + ': "no data" is not drawn');
        check(n && (n.className.indexOf(' e') < 0 || n.textContent === DASH), where + ': an empty tile shows the dash');
        check(note !== '' && note.indexOf('\n') < 0, where + ': the note line always has text (nbsp when empty) and no line break: "' + note + '"');
        check(!/ ago/.test(note) || AGE.test(note), where + ': the age comes first: "' + note + '"');
        check(v.children.length <= 2 && (v.children.length < 2 || v.children[1].className === 'u'), where + ': value + unit only');
    }
    function grids() { return { tiles: els.tiles, more: els.more, ctl: els.ctl, bh: els.bh, bp: els.bp }; }
    async function view(btn, fxName, cw) {
        srv.fx = fxName;
        srv.cw = cw || 144;
        els[btn].onclick();
        await advance(2300);
        const g = grids(), want = COUNTS[btn], out = {};
        for (const k of Object.keys(want)) {
            out[k] = g[k].children;
            check(g[k].children.length === want[k], btn + '/' + fxName + ': grid ' + k + ' has ' + want[k] + ' tiles (got ' + g[k].children.length + ')');
            g[k].children.forEach((t, i) => checkTile(t, btn + '/' + fxName + '/' + k + '#' + i));
        }
        return out;
    }
    load();
    await advance(500);
    const notes = (tl) => tl.map((t) => t.children[2].textContent);
    for (const fxName of ['none', 'nodata', 'fresh', 'stale', 'stale_null', 'unavail', 'mix', 'partial']) {
        for (const btn of ['b_da', 'b_ch', 'b_ba']) await view(btn, fxName);
    }
    // Car: the content of the states
    let r = await view('b_da', 'nodata');
    check(notes(r.tiles).every((x) => x === 'not read yet') && r.tiles.every((t) => t.children[1].children[0].textContent === DASH && t.className.indexOf('old') > 0), 'Car / no data: a dash and "not read yet" in every tile');
    r = await view('b_da', 'fresh');
    check(r.tiles.every((t) => t.children[2].textContent === ' ' && t.className.indexOf('old') < 0 && t.children[1].children[0].textContent !== DASH), 'Car / fresh: values, an empty (nbsp) note line, not dimmed');
    r = await view('b_da', 'stale');
    check(r.tiles.every((t) => /^\d+ (s|min) ago$/.test(t.children[2].textContent) && t.className.indexOf('old') > 0), 'Car / stale: the age alone on the note line, dimmed');
    r = await view('b_da', 'unavail');
    check(notes(r.tiles).every((x) => x === 'not available'), 'Car / unavailable: "not available"');
    r = await view('b_da', 'partial');
    check(r.tiles.length === 11 && r.tiles[0].children[1].children[0].textContent === '55.0' && r.tiles.slice(1).every((t) => t.children[1].children[0].textContent === DASH && t.children[2].textContent === 'not read yet'), 'Car / only one signal present: all 11 tiles stay, the missing ones are a dash with a reason');
    check(r.more.map((t) => t.children[0].textContent).join('|') === 'HV voltage|HV current|12 V at the adapter', 'Car / More values: a missing signal keeps its tile and its label: ' + r.more.map((t) => t.children[0].textContent).join('|'));
    // Charge: "press Start" (not "press Start to read"), age first on a stale note with a note
    r = await view('b_ch', 'nodata');
    check(notes(r.ctl).some((x) => x === 'press Start') && notes(r.ctl).every((x) => x.indexOf('press Start to read') < 0), 'Charge / no data: the reason is "press Start"');
    check(r.ctl[0].className.indexOf(' w') > 0 && r.ctl[0].className.indexOf(' h') > 0, 'Charge: the first tile is the wide hero (class w h)');
    r = await view('b_ch', 'stale');
    check(/^\d+ (s|min) ago · 10\.0 A$/.test(r.ctl[1].children[2].textContent), 'Charge / stale: age first, then the note: "' + r.ctl[1].children[2].textContent + '"');
    r = await view('b_ch', 'fresh');
    check(r.ctl[1].children[2].textContent === '10.0 A' && r.ctl[0].children[2].textContent === ' ', 'Charge / fresh: the note alone, or nbsp');
    // Battery: all 3 + 9 always
    r = await view('b_ba', 'nodata');
    check(r.bh.length === 3 && r.bp.length === 9 && notes(r.bh.concat(r.bp)).every((x) => x === 'not read yet'), 'Battery / no data: 3 + 9 tiles, "not read yet"');
    r = await view('b_ba', 'stale');
    check(/^\d+ (s|min) ago · Cell 12$/.test(r.bh[1].children[2].textContent), 'Battery / stale: "Low" note is age first: "' + r.bh[1].children[2].textContent + '"');
    // the same tile count and structure whatever the data: counted above for every fixture; the heading of each grid keeps its class
    check(els.bh.children[0].className.indexOf(' x') > 0, 'Battery: Spread keeps the x class (full row on a phone only)');
    // value stepping 100 / 85 / 70 % by measurement
    r = await view('b_da', 'fresh', 144);
    const odo = (tl) => tl[9].children[1];
    check(r.tiles[9].children[0].textContent === 'Odometer' && odo(r.tiles).className === 'vl k1', 'a value that does not fit steps down to 85 %: ' + odo(r.tiles).className);
    r = await view('b_da', 'fresh', 100);
    check(odo(r.tiles).className === 'vl k2' && odo(r.tiles).children[0].textContent === '1234567', 'then 70 %, and the text is never shortened by the script (the ellipsis is the CSS): ' + odo(r.tiles).className);
    r = await view('b_da', 'fresh', 100000);
    check(r.tiles.every((t) => t.children[1].className === 'vl'), 'a wide tile keeps 100 %');
    check(r.tiles.every((t) => t.children[1].children[0].className.indexOf('k') < 0), 'the step is on the value line, the number class does not depend on the data');
    srv.fx = 'none';

    // ---- 10s: the 12 V tiles. Nothing read from the car yet: the adapter's own 12 V (V12_ADAPTER, fresh) fills the 12 V battery tile, marked 'at the adapter' (dimmed); the car's own
    // reading (fresh or stale with its age) always wins; no V12 value at all stays a dash with a reason
    r = await view('b_da', 'v12fb');
    check(r.tiles[5].children[0].textContent === '12 V battery' && r.tiles[5].children[1].children[0].textContent === '14.71' && r.tiles[5].children[2].textContent === 'at the adapter' && r.tiles[5].className.indexOf('old') > 0,
        'Car / nothing read: the 12 V tile shows the adapter 12 V: "' + r.tiles[5].children[1].children[0].textContent + '" / "' + r.tiles[5].children[2].textContent + '"');
    check(r.tiles[6].children[1].children[0].textContent === DASH && r.tiles[6].children[2].textContent === 'not read yet', 'Car / nothing read: 12 V charge stays a dash with a reason');
    r = await view('b_ba', 'v12fb');
    check(r.bp[5].children[0].textContent === '12 V battery' && r.bp[5].children[1].children[0].textContent === '14.71' && r.bp[5].children[2].textContent === 'at the adapter', 'Battery / nothing read: the 12 V card shows the adapter 12 V');
    check(r.bp.slice(6).every((t) => t.children[1].children[0].textContent === DASH && t.children[2].textContent === 'not read yet'), 'Battery / nothing read: 12 V charge, temperature and current stay a dash with a reason');
    r = await view('b_ba', 'v12both');
    check(r.bp[5].children[1].children[0].textContent === '12.50' && r.bp[5].children[2].textContent === ' ' && r.bp.slice(6).every((t) => t.children[1].children[0].textContent !== DASH), 'Battery / values present: the car reading (12.50) wins over the adapter (14.71), all four 12 V cards show their value');
    r = await view('b_ba', 'stale');
    check(r.bp.slice(5).every((t) => t.children[1].children[0].textContent !== DASH && /^\d+ (s|min) ago$/.test(t.children[2].textContent)), 'Battery / stale 12 V values: the last values with their age');
    r = await view('b_da', 'stale');
    check(r.tiles[5].children[1].children[0].textContent === '12.50' && /^\d+ (s|min) ago$/.test(r.tiles[5].children[2].textContent), 'Car / stale 12 V: the last value with its age');
    r = await view('b_ba', 'none');
    check(r.bp[5].children[1].children[0].textContent === DASH && r.bp[5].children[2].textContent === 'not read yet', 'Battery / no values at all: a dash and a reason (no exception when a signal is missing)');
    srv.fx = 'none';

    if (fails === 0) console.log('page sim ok (progressive cells, Stop, leave, Waiting..., selection, switch cancels, fixed three-row tiles, 100 / 85 / 70 % steps)');
    process.exit(fails === 0 ? 0 : 1);
})();
