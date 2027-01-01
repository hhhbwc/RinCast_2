// Real-DOM gate for the r33 multi-source OSC eye-tracking editor.
// Serves the production UI, drives a headless Chrome over CDP with a minimal native
// bridge fixture, then exercises the add-source / port-edit save envelope and the
// per-source status list. Companion to tools/test-osc-multi-sources.py (static wiring).
//
// Run: node tools/test-osc-multi-ui.mjs [output-dir]
import assert from 'node:assert/strict';
import { spawn } from 'node:child_process';
import { createServer } from 'node:http';
import { existsSync, readFileSync, mkdtempSync, rmSync } from 'node:fs';
import { dirname, join, resolve } from 'node:path';
import { fileURLToPath } from 'node:url';
import { tmpdir } from 'node:os';
import { once } from 'node:events';

const repo = resolve(dirname(fileURLToPath(import.meta.url)), '..');
const ui = join(repo, 'pc/streamer/ui');
const out = resolve(process.argv[2] || join(repo, 'build'));
assert(existsSync(out), 'Output directory must already exist');
const browserExe = process.env.RINCAST_TEST_BROWSER || 'C:/Program Files/Google/Chrome/Application/chrome.exe';

const allowed = new Map([
  ['/', ['index.html', 'text/html']],
  ['/index.html', ['index.html', 'text/html']],
  ['/app.js', ['app.js', 'text/javascript']],
  ['/i18n.js', ['i18n.js', 'text/javascript']],
  ['/app.css', ['app.css', 'text/css']],
]);
const server = createServer((req, res) => {
  const entry = allowed.get(new URL(req.url, 'http://127.0.0.1').pathname);
  if (!entry) { res.writeHead(404); res.end(); return; }
  res.writeHead(200, { 'Content-Type': entry[1], 'Cache-Control': 'no-store' });
  res.end(readFileSync(join(ui, entry[0])));
});

const bridgeFixture = () => {
  const clone = x => structuredClone(x);
  Object.defineProperty(navigator, 'language', { get: () => 'zh-CN' });
  Object.defineProperty(navigator, 'languages', { get: () => ['zh-CN'] });
  const base = {
    type: 'state', version: 'r33 osc fixture', downloadUrl: '', downloadSite: '',
    settings: {
      _revision: 1, pcName: 'OSC fixture', externalEyeTracking: true, externalEyeOscPort: 9945,
      externalEyeInvertX: false, externalEyeInvertY: false, externalEyeOffsetX: 0, externalEyeOffsetY: 0,
      externalEyeGainX: 1, externalEyeGainY: 1, oscEyeSources: [],
      trustedDevices: [],
    },
    oscEye: {
      enabled: true, listening: true, active: true, port: 9945, bindError: 0, rateHz: 60,
      lastNormX: 0.1, lastNormY: -0.2, lastAddress: '127.0.0.1', unrecognizedPackets: 0,
      sources: [{
        id: 'primary', kind: 'subscribe', port: 9945, priority: 0, enabled: true,
        listening: true, active: true, selected: true, bindError: 0, localPort: 0, rateHz: 60,
        lastNormX: 0.1, lastNormY: -0.2, lastAddress: '127.0.0.1', unrecognizedPackets: 0,
        subscribeCount: 1, rebindCount: 0,
      }],
    },
    cloud: { signedIn: false },
    system: { gpu: 'fixture', port: 38711, addresses: [], firewall: {}, encoder: { backend: 'nvenc' }, steamvr: {}, openxr: {}, audioDriver: {} },
    session: { deviceName: 'Fixture', model: 'Fixture', address: '127.0.0.1', vrState: 'idle', desktop: [], client: {} },
    pendingApproval: null,
  };
  const sent = [];
  const listeners = [];
  const pageErrors = [];
  addEventListener('error', e => pageErrors.push(String(e.error?.stack || e.message)));
  addEventListener('unhandledrejection', e => pageErrors.push(String(e.reason?.stack || e.reason)));
  const emit = m => listeners.forEach(fn => fn({ data: clone(m) }));
  window.__bridge = {
    base, sent, pageErrors, emit,
    hold: false, queued: [],
    postMessage(text) {
      const m = JSON.parse(text);
      if (m.type === 'getState') { emit(clone(base)); return; }
      if (m.type === 'setSettings') {
        if (Object.keys(m.settings).length !== 1) throw Error('setSettings envelope must carry one key');
        sent.push(m);
        Object.assign(base.settings, m.settings);
        base.settings._revision++;
        if (window.__bridge.hold) { window.__bridge.queued.push(m.requestId); return; }
        emit({ type: 'reply', requestId: m.requestId, ok: true, settings: clone(base.settings) });
      }
    },
    flush() {
      const ids = window.__bridge.queued.splice(0);
      ids.forEach(id => emit({ type: 'reply', requestId: id, ok: true, settings: clone(base.settings) }));
    },
  };
  window.chrome ||= {};
  window.chrome.webview = {
    addEventListener: (event, fn) => listeners.push(fn),
    postMessage: window.__bridge.postMessage,
  };
};

let browser, ws;
const wait = ms => new Promise(r => setTimeout(r, ms));

try {
  await new Promise(r => server.listen(0, '127.0.0.1', r));
  const url = `http://127.0.0.1:${server.address().port}/`;
  const profile = mkdtempSync(join(tmpdir(), 'rincast-osc-ui-'));
  browser = spawn(browserExe, ['--headless=new', '--remote-debugging-port=0', '--remote-debugging-address=127.0.0.1',
    `--user-data-dir=${profile}`, '--no-first-run', '--no-default-browser-check', 'about:blank'], { stdio: ['ignore', 'ignore', 'pipe'] });
  const wsUrl = await new Promise((ok, fail) => {
    const timer = setTimeout(() => fail(Error('Browser startup timed out')), 20000);
    browser.once('error', e => { clearTimeout(timer); fail(e); });
    let startup = '';
    browser.stderr.on('data', d => {
      startup += d.toString();
      const match = startup.match(/DevTools listening on (ws:\/\/[^\s]+)/);
      if (match) { clearTimeout(timer); ok(match[1]); }
    });
  });
  ws = new WebSocket(wsUrl);
  await once(ws, 'open');
  let nextId = 0;
  const pending = new Map();
  const send = (method, params = {}, sessionId) => new Promise((ok, fail) => {
    const id = ++nextId;
    pending.set(id, { ok, fail });
    ws.send(JSON.stringify({ id, method, params, sessionId }));
  });
  ws.addEventListener('message', e => {
    const m = JSON.parse(e.data);
    if (m.id && pending.has(m.id)) {
      const p = pending.get(m.id); pending.delete(m.id);
      m.error ? p.fail(Error(m.error.message || JSON.stringify(m.error))) : p.ok(m.result);
    }
  });
  const { targetId } = await send('Target.createTarget', { url: 'about:blank' });
  const { sessionId } = await send('Target.attachToTarget', { targetId, flatten: true });
  const page = (method, params) => send(method, params, sessionId);
  const js = async expression => {
    const r = await page('Runtime.evaluate', { expression, awaitPromise: true, returnByValue: true });
    if (!r) throw Error('Runtime.evaluate returned no result: ' + JSON.stringify(r));
    if (r.exceptionDetails) throw Error(r.exceptionDetails.exception?.description || r.exceptionDetails.text);
    return r.result?.value;
  };

  await page('Page.enable');
  await page('Runtime.enable');
  await page('Page.addScriptToEvaluateOnNewDocument', { source: `(${bridgeFixture.toString()})()` });
  await page('Page.navigate', { url });
  await wait(600);
  // The editor lives on the Streaming (video) page; the default load lands on Home.
  await js(`document.querySelector('.rail [data-page="video"]').click()`);
  await wait(300);
  assert.equal(await js(`document.querySelector('.page.active').dataset.page`), 'video');
  // The OSC eye panel lives inside the collapsed advanced fold; open it so the inputs
  // are visible and focusable, matching the real user flow.
  await js(`document.querySelector('#advancedHead').click()`);
  await wait(200);
  assert.equal(await js(`document.querySelector('#advancedBody').hidden`), false, 'advanced fold opened');

  // The fixture starts with an empty source list: the legacy single source is reported in status,
  // so the editor has no rows yet.
  assert.equal(await js(`document.querySelectorAll('#oscSourceList .osc-source-row').length`), 0, 'no editor rows for empty config');
  assert.equal(await js(`document.querySelectorAll('#oscSourceStatusList .osc-source-status').length`), 1, 'one legacy source status line');

  // Add a source through the real button; the save envelope must carry the array under oscEyeSources.
  await js(`document.querySelector('#oscSourceAddBtn').click()`);
  await wait(300);
  assert.equal(await js(`document.querySelectorAll('#oscSourceList .osc-source-row').length`), 1, 'one row after add');
  const firstEnvelope = await js(`window.__bridge.sent.map(m => m.settings)[0]`);
  assert.ok(firstEnvelope && Array.isArray(firstEnvelope.oscEyeSources), 'first save commits oscEyeSources array');
  assert.equal(firstEnvelope.oscEyeSources.length, 1);
  assert.deepEqual(firstEnvelope.oscEyeSources[0],
    { kind: 'subscribe', address: '127.0.0.1', port: 9945, priority: 0, enabled: true });

  // Edit the row's port input; the latest envelope must persist the clamped value.
  await js(`(() => { const inp = document.querySelector('#oscSourceList .osc-source-row input[type=number]'); inp.value = '9999'; inp.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  const latest = await js(`window.__bridge.sent.map(m => m.settings).at(-1)`);
  assert.equal(latest.oscEyeSources[0].port, 9999, 'port edit persists');

  // Switch the row to Listen mode.
  await js(`(() => { const sel = document.querySelector('#oscSourceList .osc-source-row select'); sel.value = 'listen'; sel.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  const latest2 = await js(`window.__bridge.sent.map(m => m.settings).at(-1)`);
  assert.equal(latest2.oscEyeSources[0].kind, 'listen', 'mode switch persists');

  // P3-1: with an explicit source listed, the legacy fallback port input is disabled.
  assert.equal(await js(`document.querySelector('#externalEyePortInput').disabled`), true,
    'legacy OSC port disabled while a source is listed');

  // P3-2: JS sanitize mirrors settings.cpp: a non-integer port falls back to 9945.
  await js(`(() => { const inp = document.querySelector('#oscSourceList .osc-source-row input[data-osc-field="port"]'); inp.value = '1.5'; inp.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  let latest3 = await js(`window.__bridge.sent.map(m => m.settings).at(-1)`);
  assert.equal(latest3.oscEyeSources[0].port, 9945, 'non-integer port falls back to 9945');

  // r33 D1: a Listen source with an IPv6/garbled address is REFUSED visibly instead of
  // being silently rewritten to loopback: no new envelope, a .failed note appears,
  // and the input keeps the typed text.
  const sentBeforeIpv6 = await js(`window.__bridge.sent.length`);
  await js(`(() => { const inp = document.querySelector('#oscSourceList .osc-source-row input[data-osc-field="address"]'); inp.value = ' fe80::1 '; inp.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  assert.equal(await js(`window.__bridge.sent.length`), sentBeforeIpv6, 'IPv6 listen address sends no envelope');
  const errNote1 = await js(`(() => { const n = document.querySelector('#oscSourceList + .failed'); return n ? n.textContent : ''; })()`);
  assert.match(errNote1, /IPv4/, 'visible refusal note names the IPv4 requirement');
  assert.equal(await js(`document.querySelector('#oscSourceList .osc-source-row input[data-osc-field="address"]').value`), ' fe80::1 ',
    'refused input keeps the typed text instead of a silent rewrite');
  await js(`(() => { const inp = document.querySelector('#oscSourceList .osc-source-row input[data-osc-field="address"]'); inp.value = '127.0.0.1'; inp.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  latest3 = await js(`window.__bridge.sent.map(m => m.settings).at(-1)`);
  assert.equal(latest3.oscEyeSources[0].address, '127.0.0.1', 'valid IPv4 address commits again');
  assert.equal(await js(`(() => { const n = document.querySelector('#oscSourceList + .failed'); return n ? n.textContent : ''; })()`), '',
    'refusal note cleared on success');

  // r33 INT_MAX overflow: port/priority beyond the 32-bit range clamp to the defaults,
  // mirroring the int64 read in settings.cpp — no wraparound to negative values.
  await js(`(() => { const inp = document.querySelector('#oscSourceList .osc-source-row input[data-osc-field="port"]'); inp.value = '2147483648'; inp.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  latest3 = await js(`window.__bridge.sent.map(m => m.settings).at(-1)`);
  assert.equal(latest3.oscEyeSources[0].port, 9945, 'port beyond INT_MAX falls back to 9945 instead of wrapping');
  await js(`(() => { const inp = document.querySelector('#oscSourceList .osc-source-row input[data-osc-field="priority"]'); inp.value = '2147483648'; inp.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  latest3 = await js(`window.__bridge.sent.map(m => m.settings).at(-1)`);
  assert.equal(latest3.oscEyeSources[0].priority, 0, 'priority beyond INT_MAX falls back to 0 instead of wrapping');
  await js(`(() => { const inp = document.querySelector('#oscSourceList .osc-source-row input[data-osc-field="port"]'); inp.value = ''; inp.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  latest3 = await js(`window.__bridge.sent.map(m => m.settings).at(-1)`);
  assert.equal(latest3.oscEyeSources[0].port, 9945, 'empty port falls back to 9945');

  // P2-1: a per-second stats/oscEye push must not rebuild the editor away from the
  // focused field; unsaved text and caret position must survive, and no re-save fires.
  await js(`(() => { const inp = document.querySelector('#oscSourceList .osc-source-row input[data-osc-field="address"]'); inp.focus(); inp.value = '192.168.1.77'; inp.setSelectionRange(12, 12); })()`);
  const sentBefore = await js(`window.__bridge.sent.length`);
  await js(`window.__bridge.emit({ type: 'stats', session: {} })`);
  await wait(100);
  await js(`window.__bridge.emit({ type: 'oscEye', oscEye: { enabled: true, listening: true, active: true, port: 9945, bindError: 0, rateHz: 60, lastNormX: 0, lastNormY: 0, lastAddress: '', unrecognizedPackets: 0, sources: [] } })`);
  await wait(100);
  const focusAfter = await js(`(() => { const inp = document.querySelector('#oscSourceList .osc-source-row input[data-osc-field="address"]'); return { focused: document.activeElement === inp, value: inp.value, start: inp.selectionStart, rows: document.querySelectorAll('#oscSourceList .osc-source-row').length }; })()`);
  assert.equal(focusAfter.rows, 1, 'editor still one row after status push');
  assert.equal(focusAfter.focused, true, 'focus stays on the focused address field after push');
  assert.equal(focusAfter.value, '192.168.1.77', 'unsaved address text survives status push');
  assert.equal(focusAfter.start, 12, 'caret position restored after push');
  assert.equal(await js(`window.__bridge.sent.length`), sentBefore, 'status push does not re-save committed settings');

  // r33 P1-1 single flight: while a submit is in flight, further edits merge into the
  // intent instead of starting a parallel submit an older reply could overwrite.
  await js(`window.__bridge.hold = true`);
  const sentBeforeBurst = await js(`window.__bridge.sent.length`);
  await js(`document.querySelector('#oscSourceAddBtn').click(); document.querySelector('#oscSourceAddBtn').click(); document.querySelector('#oscSourceAddBtn').click();`);
  await wait(200);
  assert.equal(await js(`window.__bridge.sent.length`), sentBeforeBurst + 1, 'rapid saves while in flight send exactly one envelope');
  await js(`window.__bridge.hold = false; window.__bridge.flush()`);
  await wait(300);
  const oscEnvelopes = await js(`window.__bridge.sent.map(m => m.settings).filter(s => s.oscEyeSources)`);
  // Each add sees the overlaid pending value, so three rapid clicks accumulate to four
  // rows — but only two envelopes go out (the merged in-flight one, plus the newer-edit
  // resend), never three racing submits.
  assert.equal(oscEnvelopes.at(-1).oscEyeSources.length, 4, 'merged burst settles with all four rows saved');
  assert.ok(await js(`window.__bridge.sent.length`) <= sentBeforeBurst + 2, 'burst never fires a third parallel envelope');
  assert.equal(await js(`document.querySelectorAll('#oscSourceList .osc-source-row').length`), 4, 'four rows after burst settles');

  // r33: hard cap at 8 sources; the add button is disabled and a 9th click is a no-op.
  for (let i = 0; i < 4; i++) { await js(`document.querySelector('#oscSourceAddBtn').click()`); await wait(200); }
  assert.equal(await js(`document.querySelectorAll('#oscSourceList .osc-source-row').length`), 8, 'editor caps at 8 rows');
  assert.equal(await js(`document.querySelector('#oscSourceAddBtn').disabled`), true, 'add button disabled at cap');
  const sentAtCap = await js(`window.__bridge.sent.length`);
  await js(`document.querySelector('#oscSourceAddBtn').click()`);
  await wait(200);
  assert.equal(await js(`window.__bridge.sent.length`), sentAtCap, 'ninth source sends nothing');
  assert.equal(await js(`document.querySelectorAll('#oscSourceList .osc-source-row').length`), 8, 'still 8 rows after capped click');

  // r33 D1: subscribe rows pin the address field instead of rewriting it.
  assert.equal(await js(`document.querySelectorAll('#oscSourceList .osc-source-row')[1].querySelector('input[data-osc-field="address"]').disabled`), true,
    'subscribe row address input is disabled');

  // r33: two enabled Listen sources on one port are refused visibly, and disabling the
  // second one makes the commit pass.
  const sentBeforeDup = await js(`window.__bridge.sent.length`);
  await js(`(() => { const sel = document.querySelectorAll('#oscSourceList .osc-source-row')[7].querySelector('select'); sel.value = 'listen'; sel.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  assert.equal(await js(`window.__bridge.sent.length`), sentBeforeDup, 'duplicate Listen port is refused, no envelope');
  const dupNote = await js(`(() => { const n = document.querySelector('#oscSourceList + .failed'); return n ? n.textContent : ''; })()`);
  assert.match(dupNote, /端口|port/i, 'duplicate-port refusal note is visible');
  await js(`(() => { const cb = document.querySelectorAll('#oscSourceList .osc-source-row')[7].querySelector('input[type=checkbox]'); cb.checked = false; cb.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  const oscLatest = await js(`window.__bridge.sent.map(m => m.settings).filter(s => s.oscEyeSources).at(-1)`);
  assert.ok(oscLatest.oscEyeSources.length === 8 && oscLatest.oscEyeSources[7].enabled === false && oscLatest.oscEyeSources[7].kind === 'subscribe',
    'disabling the conflicting row commits');
  assert.equal(await js(`(() => { const n = document.querySelector('#oscSourceList + .failed'); return n ? n.textContent : ''; })()`), '',
    'duplicate-port note cleared after the fix commits');

  // r33: language switch re-renders the editor labels (i18n key parity is gated in .py;
  // here we prove the DOM actually picks the new table up).
  await js(`(() => { const s = document.querySelector('#language'); s.value = 'de'; s.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);
  assert.equal(await js(`document.querySelector('#oscSourceList .osc-source-row select option').textContent`), 'Abonnieren',
    'German editor labels render after language switch');
  await js(`(() => { const s = document.querySelector('#language'); s.value = 'zh-CN'; s.dispatchEvent(new Event('change', { bubbles: true })); })()`);
  await wait(300);

  // r33: Remove keeps focus on the untouched row that holds unsaved text.
  await js(`(() => { const inp = document.querySelectorAll('#oscSourceList .osc-source-row')[0].querySelector('input[data-osc-field="address"]'); inp.focus(); inp.value = '10.20.30.40'; })()`);
  await js(`document.querySelector('#oscSourceList [data-osc-remove="7"]').click()`);
  await wait(300);
  const removeFocus = await js(`(() => {
    const rows = document.querySelectorAll('#oscSourceList .osc-source-row');
    const inp = rows[0].querySelector('input[data-osc-field="address"]');
    return { rows: rows.length, active: document.activeElement === inp, value: inp.value };
  })()`);
  assert.equal(removeFocus.rows, 7, 'Remove drops exactly one row');
  assert.equal(removeFocus.active, true, 'focus returns to the untouched row after Remove');
  assert.equal(removeFocus.value, '10.20.30.40', 'unsaved text survives the Remove rebuild');

  // r33: a status push that carries no settings change must not rebuild the editor —
  // an open <select> keeps its value and focus and nothing re-saves.
  await js(`(() => { const sel = document.querySelectorAll('#oscSourceList .osc-source-row')[0].querySelector('select'); sel.focus(); })()`);
  const sentBeforePush2 = await js(`window.__bridge.sent.length`);
  await js(`window.__bridge.emit({ type: 'oscEye', oscEye: { enabled: true, listening: true, active: true, port: 9945, bindError: 0, rateHz: 60, lastNormX: 0, lastNormY: 0, lastAddress: '', unrecognizedPackets: 0, sources: [] } })`);
  await wait(150);
  const selectKept = await js(`(() => { const sel = document.querySelectorAll('#oscSourceList .osc-source-row')[0].querySelector('select'); return { active: document.activeElement === sel, value: sel.value }; })()`);
  assert.equal(selectKept.active, true, 'focused select keeps focus across an unchanged status push');
  assert.equal(selectKept.value, 'listen', 'select value survives the push without a re-save');
  assert.equal(await js(`window.__bridge.sent.length`), sentBeforePush2, 'unchanged push sends nothing');

  // P3 #2: the reset button still has both invert checkboxes wired as real settings.
  assert.equal(await js(`!!document.querySelector('[data-setting="externalEyeInvertX"]')`), true, 'invert X checkbox present');
  assert.equal(await js(`!!document.querySelector('[data-setting="externalEyeInvertY"]')`), true, 'invert Y checkbox present');

  const errors = await js(`window.__bridge.pageErrors`);
  assert.deepEqual(errors, [], `page errors: ${errors.join(' | ')}`);

  console.log('PASS: real-DOM OSC multi-source editor (add/edit/mode, save envelope, status list)');
} finally {
  if (ws) ws.close();
  if (browser) browser.kill();
  server.close();
  rmSync(join(tmpdir(), 'rincast-osc-ui-*'), { recursive: true, force: true });
}
