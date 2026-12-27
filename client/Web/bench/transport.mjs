// SPDX-License-Identifier: Apache-2.0
// Run with node client/Web/bench/transport.mjs. No network or desktop access.
import assert from 'node:assert/strict';
import { readFileSync } from 'node:fs';
import vm from 'node:vm';

// Simulate Emscripten initializing the clock library once in each worker.
// A drifting timeOrigin must not turn a sub-ms interval into an unsigned
// peer timeout. Genuine elapsed time must still advance across long pauses.
{
  const clock = readFileSync(new URL('../clock.js', import.meta.url), 'utf8');
  function worker(origin, elapsed) {
    const performance = { timeOrigin: origin, now: () => elapsed };
    const context = vm.createContext({ performance, addToLibrary(lib) {
      context.webTimeOrigin = vm.runInContext(lib.$webTimeOrigin, context);
      context.read = lib.emscripten_get_now;
    } });
    vm.runInContext(clock, context);
    return (drift, ms) => {
      performance.timeOrigin = origin + drift;
      elapsed += ms;
      return Math.floor(context.read());
    };
  }
  const main = worker(100000, 200);
  const thread = worker(100100, 100);
  const last = main(0, 0);
  assert.equal(thread(0, 0), last);
  assert.equal(thread(-2, 0.25), last);
  assert.equal(thread(3, 0.75), last + 1);
  assert.equal(thread(-1, 17000), last + 17001);
}

const source = readFileSync(new URL('../static/relay.js', import.meta.url));
const { Relay } = await import('data:text/javascript;base64,' + source.toString('base64'));
globalThis.window = globalThis;
globalThis.location = new URL('https://desktop.example/');

function fixture({ error, fallback, status, rtcError } = {}) {
  const steps = [];
  const relay = new Relay('synthetic', () => {}, () => steps.push('stopped'));
  globalThis.fetch = async (path, { headers, body }) => {
    assert.equal(headers.Authorization, 'Bearer synthetic');
    if (path === '/api/diagnostic') {
      steps.push(body + ':' + headers['X-RDP-Session']);
      return { ok: true };
    }
    const { type, session } = JSON.parse(body);
    assert.equal(headers['X-RDP-Session'], session);
    if (path === '/api/offer') {
      steps.push(type);
      if (status) return { ok: false, status };
      return { ok: true, json: () => ({ session: type + '-id', webrtc: fallback, answer: {} }) };
    }
    steps.push(path + ':' + session);
    return { ok: true, json: () => ({}) };
  };
  globalThis.WebSocket = class extends EventTarget {
    static OPEN = 1;
    readyState = 1;
    constructor(url) {
      super();
      assert.equal(url.href, 'wss://desktop.example/api/ws');
      if (error) {
        this.readyState = 0;
        queueMicrotask(() => this.dispatchEvent(new Event('error')));
      }
    }
    send(id) { assert.equal(id, 'websocket-id'); }
    close() { steps.push('ws-close'); }
  };
  globalThis.RTCPeerConnection = class {
    iceGatheringState = 'complete';
    createDataChannel(label) {
      steps.push(label);
      return { readyState: 'open', close() {} };
    }
    createOffer() { return { sdp: 'synthetic' }; }
    setLocalDescription(o) { this.localDescription = o; }
    setRemoteDescription() { if (rtcError) throw new Error('RTC failed'); }
    close() { steps.push('rtc-close'); }
  };
  return { relay, steps };
}

const viewer = { viewer: true };
{
  const { relay, steps } = fixture({ fallback: true });
  await relay.connect('viewer-auto', viewer);
  await relay.stats();
  relay.stream.onclose();
  await relay.close();
  assert.deepEqual(steps, ['websocket', '/api/stats:websocket-id', 'ws-closed:websocket-id',
    'stopped', 'ws-close', '/api/close:websocket-id']);
}
const initial = ['websocket', 'ws-close', '/api/close:websocket-id'];
for (const rtcError of [false, true]) {
  const { relay, steps } = fixture({ fallback: true, error: true, rtcError });
  const opening = relay.connect('viewer-auto', viewer);
  if (rtcError) await assert.rejects(opening, /RTC failed/);
  else {
    assert.equal((await opening).session, 'offer-id');
    await relay.close();
  }
  assert.deepEqual(steps, [...initial, 'viewer-v1', 'offer', 'rtc-close', '/api/close:offer-id']);
}
for (const [mode, fallback] of [['viewer-auto', undefined], ['viewer-auto', false], ['websocket', true]]) {
  const { relay, steps } = fixture({ error: true, fallback });
  await assert.rejects(relay.connect(mode, viewer), /Transport setup/);
  assert.deepEqual(steps, initial);
}
{
  const { relay, steps } = fixture({ error: true, fallback: true });
  const release = relay.release.bind(relay);
  relay.release = () => { relay.stopped = true; return release(); };
  await assert.rejects(relay.connect('viewer-auto', viewer), /Transport setup/);
  assert.deepEqual(steps, initial);
}
{
  const { relay, steps } = fixture({ error: true, fallback: true });
  globalThis.RTCPeerConnection = undefined;
  await assert.rejects(relay.connect('viewer-auto', viewer), /Transport setup/);
  assert.deepEqual(steps, initial);
}
for (const [status, reason] of [[401, /incorrect or expired/], [429, /5 seconds/]]) {
  const { relay, steps } = fixture({ status, fallback: true });
  await assert.rejects(relay.connect('viewer-auto', viewer), reason);
  assert.deepEqual(steps, ['websocket']);
}
{
  const { relay, steps } = fixture();
  await relay.connect('auto');
  await relay.close();
  assert.deepEqual(steps, ['rdp', 'rdp-udp', 'offer', 'rtc-close', '/api/close:offer-id']);
}
{
  const { relay, steps } = fixture();
  await relay.connect('auto');
  const full = () => { throw new DOMException('busy', 'OperationError'); };
  Object.assign(relay.datagrams, { bufferedAmount: 0, send: full });
  Object.assign(relay.stream, { bufferedAmount: 0, send: full });
  assert.equal(relay.send(true, Uint8Array.of(99)), true);
  assert.equal(relay.queued, 0);
  const delivered = [];
  relay.datagrams.send = bytes => delivered.push(...bytes);
  assert.equal(relay.send(true, Uint8Array.of(42)), true);
  assert.equal(relay.send(false, Uint8Array.of(1, 2)), true);
  assert.equal(relay.send(false, Uint8Array.of(3)), true);
  assert.equal(relay.queued, 3);
  relay.stream.send = relay.datagrams.send;
  clearTimeout(relay.timer);
  relay.drain();
  assert.deepEqual(delivered, [42, 1, 2, 3]);
  assert.equal(relay.queued, 0);
  relay.diagnostic('resize-rejected');
  relay.diagnostic('page-error');
  relay.datagrams.readyState = 'closed';
  relay.datagrams.send = full;
  assert.equal(relay.send(true, Uint8Array.of(4)), false);
  await Promise.resolve();
  assert.deepEqual(steps.slice(3), ['resize-rejected:offer-id', 'send-failed:offer-id', 'stopped']);
  await relay.close();
}
{
  const { relay, steps } = fixture();
  await relay.connect('auto');
  relay.stream.bufferedAmount = 4 << 20;
  relay.send(false, Uint8Array.of(1));
  clearTimeout(relay.timer);
  relay.lastDrain -= 10001;
  relay.drain();
  assert.deepEqual(steps.slice(3), ['queue-full:offer-id', 'stopped']);
  await relay.close();
  assert.equal(relay.queued, 0);
}
console.log('Viewer selection, fallback, refusal, session headers, UDP and send backpressure passed');
