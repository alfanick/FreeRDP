// SPDX-License-Identifier: Apache-2.0
// Same Playwright setup as atomic.cjs. Uses an in-memory sine source and a
// virtual render clock. No permissions or real audio devices are touched.
// WEB_TEST_OPUS=build-web/opus/opus.wasm node client/Web/bench/audio.cjs chromium webkit
const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const playwright = require('playwright-core');
const wasm = readFileSync(process.env.WEB_TEST_OPUS || 'build-web/opus/opus.wasm');
const asset = name => readFileSync(join(__dirname, '../static', name), 'utf8');

async function check(browser, forceWasm) {
  const page = await browser.newPage();
  const errors = [];
  let downloads = 0;
  page.on('pageerror', error => errors.push(error.message));
  try {
    await page.route('**/*', route => {
      const name = new URL(route.request().url()).pathname;
      if (name === '/') return route.fulfill({ body: '<!doctype html><title>Audio</title>', contentType: 'text/html' });
      if (name === '/audio.js') return route.fulfill({ body: asset('audio.js'), contentType: 'text/javascript' });
      if (name === '/opus.wasm') {
        downloads++;
        return route.fulfill({ body: wasm, contentType: 'application/wasm' });
      }
      return route.abort();
    });
    await page.goto('http://127.0.0.1/');
    const result = await page.evaluate(async ({ forceWasm, source }) => {
      const { createAudio } = await import('/audio.js');
      const wait = ms => new Promise(resolve => setTimeout(resolve, ms));
      function check(value, reason) { if (!value) throw new Error(reason); }
      if (forceWasm === 'late') {
        class Broken {
          static async isConfigSupported() { return { supported: true }; }
          configure() { this.state = 'configured'; }
          encode() { throw new Error('late encode failure'); }
          decode() { throw new Error('late decode failure'); }
          close() { this.state = 'closed'; }
        }
        Object.defineProperty(window, 'AudioEncoder', { value: Broken });
        Object.defineProperty(window, 'AudioDecoder', { value: Broken });
      } else if (forceWasm) {
        Object.defineProperty(window, 'AudioDecoder', { value: undefined });
        Object.defineProperty(window, 'AudioEncoder', { value: undefined });
      }
      // Run the actual processor against synthetic 128-sample render quanta.
      let Processor, playback, capture, channels = 0, requests = 0;
      const tracks = [], states = {}, packets = [], metrics = {}, controls = [];
      const rate = 48000;
      window.currentFrame = window.currentTime = 0;
      class ProcessorBase { constructor() { this.port = {}; } }
      new Function('AudioWorkletProcessor', 'sampleRate', 'registerProcessor', source)(
        ProcessorBase, rate, (_, P) => { Processor = P; });
      class Node {
        connect(dest) { return dest; }
        disconnect() {}
      }
      window.AudioWorkletNode = class extends Node {
        constructor(ctx, name, params) {
          super();
          const instance = new Processor(params);
          this.port = { postMessage(data) { instance.port.onmessage({ data }); } };
          instance.port.postMessage = data => this.port.onmessage?.({ data });
          if (params.processorOptions.capture) capture = instance;
          else playback = instance;
        }
      };
      const session = { type: 'auto' };
      if (forceWasm === true) Object.defineProperty(navigator, 'audioSession', { value: session });
      if (forceWasm === 'late') Object.defineProperty(navigator, 'audioSession', {
        get() { throw new Error('Unavailable audio routes'); }
      });
      const route = type => {
        if (forceWasm === true) check(session.type === type, 'expected audio route ' + type + ', got ' + session.type);
      };
      let context, resumes = 0;
      window.AudioContext = class {
        constructor() { context = this; }
        sampleRate = rate;
        state = 'running';
        audioWorklet = { addModule: async path => check(path === '/audio-worklet.js', 'module') };
        resume() { resumes++; this.state = 'running'; return Promise.resolve(); }
        close() { return Promise.resolve(); }
        get currentTime() { return window.currentTime; }
        createMediaStreamSource() { return new Node(); }
        createGain() { return Object.assign(new Node(), { gain: { setTargetAtTime() {} } }); }
      };
      let grant;
      Object.defineProperty(navigator, 'mediaDevices', { value: {
        getUserMedia(opts) {
          check(opts.audio && opts.video === false, 'Requested unnecessary media');
          requests++;
          return new Promise((resolve, reject) => {
            grant = ok => {
              if (!ok) return reject(new DOMException('denied', 'NotAllowedError'));
              const track = { stopped: false, stop() { this.stopped = true; } };
              tracks.push(track);
              resolve({ getTracks: () => [track], getAudioTracks: () => [track] });
            };
          });
        }
      } });
      let report;
      window.setInterval = fn => { report = fn; return 0; };
      const audio = createAudio({
        state(key, value) { states[key] = value; },
        stats(update) { Object.assign(metrics, update); },
        send(op, id, data) {
          if (op === 6) {
            check(data.length > 0 && data.length <= 1275 && id === 22, 'invalid voice packet');
            packets.push(data.slice());
          } else controls.push([op, id]);
          return true;
        }
      });
      await audio.approve();
      audio.receive(4, 19);
      route('auto');
      check(requests === 0 && states.mic === 'pending', 'opened microphone before consent');
      audio.deny();
      check(requests === 0 && controls[0].join() === '7,19', 'deny');
      audio.receive(4, 20);
      const late = audio.approve();
      route('play-and-record');
      audio.receive(5, 20);
      grant(true);
      await late;
      route('auto');
      check(tracks[0].stopped && !capture, 'late grant survived cancel');
      audio.receive(4, 21);
      const blocked = audio.approve();
      grant(false);
      await blocked;
      route('auto');
      check(states.mic === 'blocked', 'permission rejection');
      await audio.start();
      route('playback');
      const beforeResume = resumes;
      context.state = 'interrupted';
      audio.resume();
      audio.resume();
      check(context.state === 'running' && resumes === beforeResume + 1, 'resume interrupted audio exactly once');
      const id = controls.find(([op]) => op === 1)?.[1];
      check(id && states.speaker === 'active', 'speaker init ' + JSON.stringify(states));
      audio.volume(0.8);
      audio.receive(4, 22);
      const approved = audio.approve();
      grant(true);
      await approved;
      route('play-and-record');
      audio.receive(5, 21);
      check(states.mic === 'active' && !tracks[1].stopped, 'stale cancel');
      const tone = new Float32Array(128);
      const out = [new Float32Array(128), new Float32Array(128)];
      const samples = [];
      function render() {
        out.forEach(c => c.fill(0));
        playback.process([], [out]);
        for (let i = 0; i < out[0].length; i++) {
          if (out[0][i] || out[1][i]) channels++;
          samples.push(out[0][i]);
        }
      }
      let consumed = 0;
      for (let n = 0; n < 150; n++) {
        for (let i = 0; i < 128; i++) tone[i] = 0.6 * Math.sin((currentFrame + i) * 2 * Math.PI * 440 / rate);
        capture.process([[tone]], []);
        if (n % 7 === 0) await wait(forceWasm === 'late' && n === 7 ? 80 : 5);
        while (consumed < packets.length) audio.receive(3, id, packets[consumed++]);
        render();
        window.currentFrame += 128;
        window.currentTime = currentFrame / rate;
      }
      await wait(25);
      check(packets.length >= 15, 'voice missing ' + JSON.stringify(states));
      check(channels > 9000, 'playback missing ' + JSON.stringify(states));
      const power = f => {
        let a = 0, b = 0;
        samples.forEach((v, i) => {
          a += v * Math.sin(i * 2 * Math.PI * f / rate);
          b += v * Math.cos(i * 2 * Math.PI * f / rate);
        });
        return Math.hypot(a, b);
      };
      check(power(440) > power(900) * 5, 'wrong playback frequency');
      audio.receive(3, id, new Uint8Array(1276));
      const count = packets.length;
      audio.receive(5, 22);
      route('playback');
      check(tracks[1].stopped && states.mic === 'idle', 'reader departure');
      check(!capture.process([[tone]], []), 'worklet survived cancel');
      // Flush the last buffered samples before ending the tone interval.
      for (let i = 0; i < 200; i++) { render(); window.currentFrame += 128; }
      report();
      check(metrics.speaker_drops >= 1 && typeof metrics.mic_drops === 'number', 'drop counters');
      check(Number.isFinite(metrics.speaker_peak_dbfs) && metrics.speaker_peak_dbfs > -30 &&
        metrics.speaker_peak_dbfs < 0, 'missing speaker peak ' + metrics.speaker_peak_dbfs);
      for (let i = 0; i < 100; i++) { render(); window.currentFrame += 128; }
      report();
      check(metrics.speaker_peak_dbfs === -100, 'speaker peak did not return to silence');
      report();
      check(metrics.speaker_peak_dbfs === null, 'stalled renderer reported a level');
      audio.mute(true);
      route('auto');
      check(!playback.process([], [out]) && states.speaker === 'muted', 'mute');
      await audio.mute(false);
      route('playback');
      audio.receive(3, id, packets[0]);
      await wait(20);
      check(!playback.used && count === packets.length, 'stale packet');
      for (const packet of packets) {
        audio.receive(3, id + 1, packet);
        await wait(2);
      }
      await wait(30);
      check(playback.dropped && playback.used <= 14400, 'unbounded playback');
      audio.receive(4, 23);
      const closing = audio.approve();
      audio.close();
      route('auto');
      grant(true);
      await closing;
      check(tracks.every(t => t.stopped), 'device still open after disconnect');
      return { packets: packets.length, decoder: metrics.speaker_codec, requests, channels };
    }, { forceWasm, source: asset('audio-worklet.js') });
    if (forceWasm) {
      assert.equal(downloads, 1);
      assert.equal(result.decoder, 'Opus WASM');
    } else assert(downloads <= 1);
    assert.deepEqual(errors, []);
    return { ...result, downloads };
  } finally { await page.close(); }
}

(async () => {
  for (const engine of process.argv.length > 2 ? process.argv.slice(2) : ['chromium']) {
    const browser = await playwright[engine].launch({
      executablePath: process.env['WEB_' + engine.toUpperCase()]
    });
    try {
      for (const fallback of [true, 'late', false]) console.log(engine, await check(browser, fallback));
    } finally { await browser.close(); }
  }
})().catch(error => { console.error(error); process.exitCode = 1; });
