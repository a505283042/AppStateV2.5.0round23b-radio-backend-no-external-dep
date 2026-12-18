// Run with: node --test tests/web_audio_output_route.test.js
const assert = require('node:assert/strict');
const fs = require('node:fs');
const path = require('node:path');
const vm = require('node:vm');
const { test } = require('node:test');

const header = fs.readFileSync(path.join(__dirname, '../src/web/web_page.h'), 'utf8');
const anchor = header.indexOf('let settingsRescanning = false;');
assert.notEqual(anchor, -1);
const script = header.slice(header.lastIndexOf('<script>', anchor) + 8, header.indexOf('</script>', anchor));
// Verify syntax of the entire embedded settings script, not only the tested functions.
new vm.Script(script);
const globals = script.slice(script.indexOf('let audioOutputBusy = false;'), script.indexOf('let systemDiagnosticsBusy = false;'));
const functions = script.slice(script.indexOf('function btDeviceStateLabel('), script.indexOf('async function applyAmpMute('));
assert.ok(globals.length && functions.length);

function harness() {
  const elements = new Map();
  const requests = [];
  const alerts = [];
  const timers = [];
  let confirmResult = true;
  let confirmation = '';
  function el(id) {
    if (!elements.has(id)) elements.set(id, { value: '', textContent: '', disabled: false, hidden: false });
    return elements.get(id);
  }
  const context = vm.createContext({
    document: { getElementById: el, activeElement: null },
    URLSearchParams,
    alert: message => alerts.push(message),
    confirm: message => { confirmation = message; return confirmResult; },
    setTimeout: (fn, delay) => {
      if (delay === 350) queueMicrotask(fn);
      else timers.push(fn);
    },
    fetchWithTimeout: (url, options) => new Promise((resolve, reject) => {
      requests.push({ url, options, reply: json => resolve({ json: async () => json }), reject });
    })
  });
  vm.runInContext(globals + '\n' + functions, context);
  const run = code => vm.runInContext(code, context);
  const tick = () => new Promise(resolve => setImmediate(resolve));
  const status = route => ({ ok: true, route, can_amp_control: route === 'speaker' });
  const startPoll = () => run('loadAudioOutputStatus(true)');
  const pop = () => {
    assert.ok(requests.length, 'expected an audio-output HTTP request');
    return requests.shift();
  };
  const poll = async route => {
    const pending = startPoll();
    const get = pop();
    assert.equal(get.url, '/api/audio-output/status');
    get.reply(status(route));
    await pending;
  };
  const choose = route => {
    el('audio_output_route').value = route;
    run('handleAudioOutputRouteChange()');
  };
  const apply = () => run('applyAudioOutputRoute()');
  const finishApply = async (pending, actual) => {
    await tick(); // let the action's first follow-up GET start
    const get = pop();
    assert.equal(get.url, '/api/audio-output/status');
    get.reply(status(actual));
    await pending;
  };
  return { el, requests, alerts, timers, run, status, startPoll, pop, poll, choose, apply, finishApply,
    confirmation: () => confirmation, cancel: () => { confirmResult = false; } };
}

test('polling and manual refresh preserve a pending choice, and submit the selected route', async () => {
  const h = harness();
  await h.poll('speaker');
  h.choose('headphone');
  await h.poll('speaker');
  const manual = h.run('loadAudioOutputStatus(false)');
  h.pop().reply(h.status('speaker'));
  await manual;
  assert.equal(h.el('audio_output_route').value, 'headphone');
  assert.equal(h.el('audioOutputStatusText').textContent, '功放（待应用：耳机）');
  assert.equal(h.el('speakerSettingsCard').hidden, false);
  assert.equal(h.el('bluetoothSettingsCard').hidden, true);
  h.choose('bluetooth');
  await h.poll('speaker');
  const applying = h.apply();
  assert.match(h.confirmation(), /蓝牙/);
  const post = h.pop();
  assert.equal(post.url, '/api/audio-output/route');
  assert.equal(post.options.method, 'POST');
  assert.equal(post.options.body, 'route=bluetooth');
  assert.equal(h.el('audio_output_route').disabled, true);
  await h.startPoll(); // must not start another GET during the action
  assert.equal(h.requests.length, 0);
  post.reply(h.status('bluetooth'));
  await h.finishApply(applying, 'bluetooth');
  assert.equal(h.el('audio_output_route').value, 'bluetooth');
  assert.equal(h.el('audio_output_route').disabled, false);
  assert.equal(h.el('audioOutputStatusText').textContent, '蓝牙');
  assert.equal(h.el('bluetoothSettingsCard').hidden, false);
  await h.poll('headphone'); // with no pending choice, external changes still synchronize
  assert.equal(h.el('audio_output_route').value, 'headphone');
});

test('a GET started before switching cannot overwrite the successful POST result', async () => {
  const h = harness();
  await h.poll('speaker');
  const stale = h.startPoll();
  const oldGet = h.pop();
  h.choose('headphone');
  const applying = h.apply();
  h.pop().reply(h.status('headphone'));
  await h.finishApply(applying, 'headphone');
  oldGet.reply(h.status('speaker'));
  await stale;
  assert.equal(h.el('audio_output_route').value, 'headphone');
  assert.equal(h.el('audioOutputStatusText').textContent, '耳机');
  assert.equal(h.el('speakerSettingsCard').hidden, true);
});

test('older overlapping GET responses cannot overwrite newer rendered status', async () => {
  const h = harness();
  const older = h.startPoll();
  const oldGet = h.pop();
  await h.poll('bluetooth');
  oldGet.reply(h.status('speaker'));
  await older;
  assert.equal(h.el('audio_output_route').value, 'bluetooth');
});

test('cancel discards the pending choice without issuing a POST', async () => {
  const h = harness();
  await h.poll('speaker');
  h.choose('bluetooth');
  h.cancel();
  await h.apply();
  assert.equal(h.requests.length, 0);
  assert.equal(h.el('audio_output_route').value, 'speaker');
  assert.equal(h.el('audioOutputStatusText').textContent, '功放');
});

test('failed POST preserves target for retry; timeout recovery reflects actual device route', async () => {
  const h = harness();
  await h.poll('speaker');
  h.choose('bluetooth');
  let applying = h.apply();
  h.pop().reply({ ok: false, message: 'switch failed' });
  await h.finishApply(applying, 'headphone'); // hardware may fall back to the safe route
  assert.equal(h.el('audio_output_route').value, 'bluetooth');
  assert.equal(h.el('audioOutputStatusText').textContent, '耳机（待应用：蓝牙）');
  assert.equal(h.el('bluetoothSettingsCard').hidden, true);
  assert.equal(h.alerts[0], 'switch failed');
  applying = h.apply();
  const retry = h.pop();
  assert.equal(retry.options.body, 'route=bluetooth');
  retry.reject(new Error('timeout'));
  await h.finishApply(applying, 'bluetooth');
  assert.equal(h.el('audioOutputStatusText').textContent, '蓝牙');
  assert.equal(h.el('audio_output_route').value, 'bluetooth');
  assert.equal(h.el('bluetoothSettingsCard').hidden, false);
});

test('a different actual route in an ok response is reported, not shown as success', async () => {
  const h = harness();
  await h.poll('speaker');
  h.choose('bluetooth');
  const applying = h.apply();
  h.pop().reply(h.status('headphone'));
  await h.finishApply(applying, 'headphone');
  assert.match(h.alerts[0], /实际输出路径与目标不一致/);
  assert.equal(h.el('audioOutputStatusText').textContent, '耳机（待应用：蓝牙）');
});
