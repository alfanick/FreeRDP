// SPDX-License-Identifier: Apache-2.0
// Use the Playwright setup from atomic.cjs. No desktop, relay or network
// connection is opened. Test WebRTC counters with a deterministic clock and
// replay WebSocket frames through the actual viewer and connection panel.
const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const vm = require('node:vm');
const playwright = require('playwright-core');
const asset = file => readFileSync(join(__dirname, '../static', file));

async function testCounters() {
  let now = 100, rtt = 83, probe = 40, selected = true, earlyFailure = false;
  let responses = 1, currentRoundTripTime = 0.111;
  const samples = [];
  class Channel {
    readyState = 'open';
    send() {}
    close() {}
    deliver(size) { this.onmessage({ data: new ArrayBuffer(size) }); }
  }
  class Peer {
    iceGatheringState = 'complete';
    createDataChannel(name) { return this[name] = new Channel(); }
    createOffer() { return {}; }
    setLocalDescription() { this.localDescription = { sdp: 'fixture' }; }
    setRemoteDescription() {
      // Deliver some stream bytes before the second channel opens.
      this.rdp.deliver(100);
      if (earlyFailure) throw new Error('RTC rejected');
    }
    close() {}
    async getStats() {
      return new Map([
        ['old', { type: 'candidate-pair', state: 'succeeded', nominated: true, currentRoundTripTime: 0.019 }],
        ['new', { type: 'candidate-pair', state: 'succeeded', currentRoundTripTime, responsesReceived: responses,
          availableOutgoingBitrate: 10000000, availableIncomingBitrate: 3000000 }],
        ['audio', { type: 'inbound-rtp', packetsLost: 80, jitter: 0.5 }],
        ['transport', { type: 'transport', selectedCandidatePairId: selected ? 'new' : undefined }]
      ]);
    }
  }
  class Socket extends Channel {
    static OPEN = 1;
    readyState = 1;
  }
  const sandbox = {
    window: { RTCPeerConnection: Peer }, RTCPeerConnection: Peer, WebSocket: Socket,
    location: new URL('http://127.0.0.1/'), URL, ArrayBuffer, AbortController, setTimeout, clearTimeout,
    performance: { now: () => now },
    async fetch(path, { headers, body }) {
      assert.equal(headers.Authorization, 'Bearer synthetic');
      if (path === '/api/stats') {
        samples.push(JSON.parse(body));
        now += rtt;
        return { ok: true, json: () => ({ probe_ms: probe }) };
      }
      return { ok: true, json: () => ({ session: 'test', answer: {} }) };
    }
  };
  const source = asset('relay.js').toString().replace('export class Relay', 'class Relay');
  const Relay = vm.runInNewContext(source + '\nRelay;', sandbox);
  const relay = new Relay('synthetic', () => {}, () => {});
  await relay.connect('auto');
  relay.stream.deliver(4000);
  relay.datagrams.deliver(200);
  now += 350;
  const first = await relay.stats();
  assert.deepEqual(samples[0], { session: 'test', received: 4100, datagrams: 200, sample_ms: 350,
    arrival_samples: 3, arrival_gap_ms: 0 });
  assert.equal(first.http, 43);
  relay.stream.deliver(9000);
  relay.datagrams.deliver(750);
  now += 267;
  rtt = 25;
  probe = 26; // Clock quantization must never send a negative estimate.
  await relay.stats();
  assert.deepEqual(samples[1], {
    session: 'test', received: 13100, datagrams: 950, sample_ms: 700, http_rtt_ms: 43, ice_rtt_ms: 111,
    ice_age_ms: 350, arrival_samples: 2, arrival_gap_ms: 0
  });
  selected = false;
  now += 1000;
  await relay.stats();
  now += 350;
  await relay.stats();
  assert.equal(samples[3].http_rtt_ms, 1);
  assert(!('ice_rtt_ms' in samples[3]), 'nominated candidate is not a selected pair');
  assert.equal(samples[3].arrival_samples, 0);
  assert(!('arrival_gap_ms' in samples[3]) && !('arrival_jitter_ms' in samples[3]));

  selected = true;
  currentRoundTripTime = 0; // A completed STUN check on a coarsely timed browser.
  now += 1000;
  await relay.stats();
  for (const gap of [1, 10, 15, 10, 15, 10, 15, 10]) {
    now += gap;
    relay.stream.deliver(120);
  }
  await relay.stats();
  const burst = samples.at(-1);
  assert.equal(burst.arrival_samples, 8);
  assert.equal(burst.arrival_gap_ms, 15);
  assert.equal(burst.arrival_jitter_ms, 5);
  assert.equal(burst.ice_rtt_ms, 1);
  // Repeatedly reading the same ICE result must not refresh its age.
  for (let i = 0; i < 3; i++) {
    now += 1010;
    await relay.stats();
  }
  assert(!('ice_rtt_ms' in samples.at(-1)));
  responses = 2;
  now += 1010;
  await relay.stats();
  now += 200;
  await relay.stats();
  assert.equal(samples.at(-1).ice_rtt_ms, 1);
  currentRoundTripTime = undefined;
  now += 1200;
  await relay.stats();
  now += 200;
  await relay.stats();
  assert(!('ice_rtt_ms' in samples.at(-1)));
  relay.stream.deliver(320);
  relay.resetTimings();
  await relay.stats();
  const resumed = samples.at(-1);
  assert.equal(resumed.received, 13100 + 960 + 320);
  assert.equal(resumed.arrival_samples, 0);
  assert(!('http_rtt_ms' in resumed));
  currentRoundTripTime = 0;
  responses = 0;
  now += 1200;
  await relay.stats();
  relay.stream.deliver(1);
  now += 65000;
  relay.stream.deliver(1);
  await relay.stats();
  const suspended = samples.at(-1);
  assert.equal(suspended.arrival_samples, 2);
  assert(!('arrival_gap_ms' in suspended) && !('http_rtt_ms' in suspended));
  now += 200;
  await relay.stats();
  assert(!('ice_rtt_ms' in samples.at(-1)), 'no STUN responses cannot be a zero-ms RTT');
  await relay.close();

  earlyFailure = true;
  const retry = new Relay('synthetic', () => {}, () => {});
  await retry.connect('auto');
  retry.stream.deliver(512);
  now += 150;
  await retry.stats(64);
  assert.deepEqual(samples.at(-1), {
    session: 'test', received: 512, datagrams: 0, sample_ms: 150, decode_queue: 64, arrival_samples: 1
  });
  await retry.close();
}

function record(op, ...words) {
  const data = Buffer.alloc(5 + words.length * 2);
  data.writeUInt32LE(data.length - 4);
  data[4] = op;
  words.forEach((v, i) => data.writeUInt16LE(v, 5 + i * 2));
  return data;
}

async function testPage(browser) {
  const page = await browser.newPage();
  const project = 'https://alfanick.github.io/FreeRDP/';
  const samples = [], errors = [];
  const stream = Buffer.concat([record(1, 640, 480), record(9),
    ...Array.from({ length: 600 }, (_, x) => record(6, x, 0, 1, 1, 65535, 65535)), record(8, 1, 0)]);
  page.on('pageerror', error => errors.push(error.message));
  await page.addInitScript(encoded => {
    window.remoteInputs = 0;
    window.WebSocket = class extends EventTarget {
      static OPEN = 1;
      readyState = 1;
      bufferedAmount = 0;
      send(data) {
        if (data === 'test') {
          const bytes = Uint8Array.from(atob(encoded), c => c.charCodeAt(0));
          this.onmessage({ data: bytes.buffer });
        } else if ([1, 2, 3].includes(data[0])) window.remoteInputs++;
      }
      close() {}
    };
    window.setHidden = hidden => {
      Object.defineProperty(document, 'hidden', { value: hidden, configurable: true });
      document.dispatchEvent(new Event('visibilitychange'));
    };
  }, stream.toString('base64'));
  try {
    // The new tab's first request belongs to the context, not the viewer.
    await page.context().route('**/*', route => {
      const req = route.request();
      if (req.url() !== project || req.headers().referer || req.headers().authorization ||
          req.headers()['x-rdp-session']) return route.abort();
      return route.fulfill({ contentType: 'text/html', body: '<title>Project</title>' });
    });
    async function checkLink(selector) {
      const link = page.locator(selector + ' a.project');
      assert.equal(await link.getAttribute('href'), project);
      const [tab] = await Promise.all([
        page.context().waitForEvent('page', { timeout: 5000 }), link.click()
      ]);
      await tab.waitForLoadState();
      assert.equal(await tab.title(), 'Project');
      assert(await tab.evaluate(() => !window.opener && !document.referrer));
      await tab.close();
      await page.bringToFront();
    }
    await page.route('**/*', async route => {
      const req = route.request(), path = new URL(req.url()).pathname;
      if (path === '/api/desktop') {
        if (req.headers().authorization !== 'Bearer amber-fox-quiet-panda') return route.fulfill({ status: 401 });
        return route.fulfill({ json: { user: 'test<name>', host: 'example.test' } });
      }
      if (path === '/api/offer') {
        await new Promise(resolve => setTimeout(resolve, 250));
        const authorized = req.headers().authorization === 'Bearer amber-fox-quiet-panda';
        return authorized ? route.fulfill({ json: { session: 'test' } }) : route.fulfill({ status: 401 });
      }
      if (path === '/api/close' || path === '/api/diagnostic') return route.fulfill({ status: 204 });
      if (path === '/api/stats') {
        samples.push(req.postDataJSON());
        await new Promise(resolve => setTimeout(resolve, 75));
        return route.fulfill({ json: {
          tcpRx: 9000000, udpRx: 1000000, probe_ms: 15, ack_ms: 92,
          relay_live: 1, relay_limited: 1, delivery_kbps: 3900, filter_kbps: 4500,
          filter_rtt_ms: 84, confidence_pct: 68, forecast_ms: 17,
          target_kbps: 12600, relay_queue_bytes: 2048, relay_limit_kbps: samples.length === 1 ? 0 : 4500
        } });
      }
      if (!/^\/(?:[\w-]+\.(?:js|css))?$/.test(path)) return route.abort();
      return route.fulfill({
        contentType: path === '/' ? 'text/html' : path.endsWith('.css') ? 'text/css' : 'text/javascript',
        body: asset(path === '/' ? 'index.html' : path.slice(1))
      });
    });
    await page.goto('http://127.0.0.1/?codec=progressive&tiles=off');
    await checkLink('#message');
    await page.fill('#words', 'four wrong words here');
    await page.press('#words', 'Enter');
    await page.waitForFunction(() => document.getElementById('status').textContent.includes('incorrect'));
    assert.equal(await page.textContent('#desktop-name'), '');
    assert(await page.isHidden('#desktop-name'));
    await page.fill('#words', 'Amber FOX quiet panda');
    await page.click('#join button');
    await page.waitForSelector('#desktop-name:visible');
    assert(await page.isVisible('#message a.project'));
    assert.equal(await page.textContent('#desktop-name'), 'test<name>@example.test');
    assert.equal(await page.locator('#desktop-name *').count(), 0);
    await page.waitForFunction(() => window.consoleRDPStats?.sample_ms > 0, null, { timeout: 5000 });
    assert.equal(await page.textContent('#desktop-name'), '');
    assert(await page.isHidden('#desktop-name'));
    const first = await page.evaluate(() => {
      document.getElementById('stats-button').click();
      const text = ['send-target','relay-backlog','frame-ack','relay-budget','rate']
        .map(id => document.getElementById(id).textContent);
      return { stats: window.consoleRDPStats, text };
    });
    assert.equal(first.stats.mode, 'auto');
    assert.equal(await page.inputValue('#words'), '');
    assert.equal(page.url(), 'http://127.0.0.1/?codec=progressive&tiles=off');
    assert.equal(samples[0].received, stream.length);
    assert.equal(samples[0].datagrams, 0);
    assert.equal(samples[0].decode_queue, 0);
    assert.equal(samples[0].arrival_samples, 1);
    assert.equal(samples[0].present_samples, 1);
    assert(Number.isInteger(samples[0].present_ms) && samples[0].present_ms > 0);
    assert.equal(first.stats.relay_rtt_ms, first.stats.http_total_ms - 15);
    assert.deepEqual(first.text, ['12.60 Mbps', '2.0 KiB', '92 ms', 'Auto',
      (stream.length * 8 / (samples[0].sample_ms * 1000)).toFixed(2) + ' Mbps']);
    await page.waitForFunction(() => document.getElementById('relay-budget').textContent === '4.50 Mbps');
    assert.equal(samples[1].http_rtt_ms, first.stats.relay_rtt_ms);
    assert(!('present_ms' in samples[1]) && !('present_samples' in samples[1]));
    assert(samples[1].sample_ms - samples[0].sample_ms < 800, 'expected faster busy-link sampling');
    await page.waitForFunction(last => window.consoleRDPStats.sample_ms > last, samples[1].sample_ms);
    assert(samples[2].sample_ms - samples[1].sample_ms >= 900, 'expected idle cadence');
    // The stats readout is pinned to the desktop, independent of the toolbar.
    assert.equal(await page.textContent('#link-model'), '≥ 4.50 Mbps · 68%');
    assert.equal(await page.textContent('#rtt'), '84 ms');
    const rect = await page.locator('#stats').boundingBox();
    assert(rect && rect.height < 170 && rect.width < 270, JSON.stringify(rect));
    assert(await page.isHidden('#extra-stats'));
    await checkLink('#stats');
    assert.equal(await page.evaluate(() => window.remoteInputs), 0);
    assert.equal(await page.evaluate(() => document.activeElement.id), 'screen');
    await page.click('#screen', { position: { x: 80, y: 150 } });
    await page.keyboard.press('a');
    await page.click('#more-stats');
    assert(await page.isVisible('#extra-stats'));
    assert.equal(await page.evaluate(() => document.activeElement.id), 'screen');
    await page.keyboard.press('b');
    await page.click('#toggle');
    await page.click('#keyboard');
    assert(await page.isVisible('#stats'));
    assert(await page.isHidden('#tools'));
    await page.click('#hide-keys');
    assert(await page.isVisible('#stats'));
    await page.waitForFunction(() => window.consoleRDPStats.input_sent >= 2);
    await page.click('#close-stats');
    assert(await page.isHidden('#stats'));
    await page.click('#toggle');
    await page.click('#stats-button');
    assert(await page.isVisible('#stats'));
    assert.equal(await page.evaluate(() => document.activeElement.id), 'screen');
    await page.evaluate(() => window.setHidden(true));
    const count = samples.length;
    await page.waitForTimeout(1100);
    assert.equal(samples.length, count, 'hidden tab continued polling');
    await page.evaluate(() => window.setHidden(false));
    await page.waitForFunction(last => window.consoleRDPStats.sample_ms > last, samples.at(-1).sample_ms);
    await page.click('#toggle');
    await page.click('#disconnect');
    await page.waitForSelector('body[data-state=disconnected] #reconnect:visible', { timeout: 5000 });
    await checkLink('#message');
    assert.deepEqual(errors, []);
  } finally { await page.close(); }
}

async function main() {
  await testCounters();
  console.log('Passed transport counters, arrival timing, selected ICE, HTTP probe correction and fallback reset');
  for (const name of process.argv.length > 2 ? process.argv.slice(2) : ['chromium']) {
    const browser = await playwright[name].launch({ executablePath: process.env['WEB_' + name.toUpperCase()] });
    try {
      await testPage(browser);
      console.log(name + ' passed WebSocket delivery, rates, display and visibility');
    } finally { await browser.close(); }
  }
}
main().catch(error => { console.error(error); process.exitCode = 1; });
