// SPDX-License-Identifier: Apache-2.0
// Regression tests for atomic scroll copies and browser decode feedback.
// Requires Node.js 20+ and Playwright. From the repository root:
//   deps=$(mktemp -d)
//   npm install --prefix "$deps" playwright
//   "$deps/node_modules/.bin/playwright" install chromium webkit
//   NODE_PATH="$deps/node_modules" node client/Web/bench/atomic.cjs chromium webkit
// The default engine is chromium. Optional WEB_CHROMIUM, WEB_WEBKIT or
// WEB_FIREFOX executable overrides can select an existing Playwright browser.
// Only synthetic pixels are used. All requests stay inside Playwright.

const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const { deflateSync } = require('node:zlib');
const playwright = require('playwright-core');

const source = readFileSync(join(__dirname, '../static/viewer.js'));
const origin = 'http://127.0.0.1/';
const frames = [0x1ffff, 0x20000]; // Verify the high word and rollover in each ACK.

function packet(op, words = [], payload = Buffer.alloc(0)) {
  const header = Buffer.alloc(5 + words.length * 2);
  header.writeUInt32LE(header.length - 4 + payload.length);
  header[4] = op;
  words.forEach((v, i) => header.writeUInt16LE(v, 5 + i * 2));
  return Buffer.concat([header, payload]);
}

function fill(x, y, w, h, value = 0) {
  return packet(6, [x, y, w, h], Buffer.from([value, value, value, 255]));
}

function end(id) {
  return packet(8, [id & 0xffff, id >>> 16]);
}

// As in TestShadowPredictive.motion, the two 160 × 16 strips encode the
// same frame number as ten black or white blocks. Change marker 1 to 2.
const strip = Buffer.alloc(160 * 16 * 4, 255);
for (let pixel = 0; pixel < 160 * 16; pixel++) {
  const x = pixel % 160;
  if (x < 16 || x >= 32) strip.fill(0, 4 * pixel, 4 * pixel + 3);
}
const deliveries = [
  [packet(1, [640, 480]), packet(9), fill(0, 0, 640, 480),
    fill(0, 0, 16, 16, 255), fill(0, 464, 16, 16, 255), end(frames[0])],
  [packet(5, [0, 16, 640, 464, 0, 0])], // Scroll over the top marker.
  [fill(0, 464, 160, 16), fill(16, 464, 16, 16, 255)],
  [packet(4, [0, 0, 160, 16], deflateSync(strip))],
  [end(frames[1])]
].map(commands => Buffer.concat(commands).toString('base64'));

async function exercise(deliveries) {
  const { Viewer } = await import('/viewer.js');
  const context = document.querySelector('canvas').getContext('2d', { willReadFrequently: true });
  const acks = [], errors = [], samples = [];

  function marker(y) {
    const { data } = context.getImageData(0, y, 160, 1);
    let code = 0;
    for (let bit = 0; bit < 10; bit++) {
      if (data[bit * 64 + 32] > 128) code |= 1 << bit;
    }
    return code;
  }

  const viewer = new Viewer({
    context,
    webResize() {},
    painted() {},
    frame() {},
    webStatus(code, message) { if (code === 'error') errors.push(message); },
    webSend(udp, bytes) {
      const msg = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
      if (udp || bytes.length !== 8 || msg.getUint16(0, true) !== 5)
        errors.push('Invalid presentation ACK');
      else acks.push([msg.getUint32(4, true), marker(8), marker(472)]);
    }
  });

  for (const delivery of deliveries) {
    // Split every length prefix, field and payload across transport messages.
    for (const char of atob(delivery)) viewer.receive(Uint8Array.of(char.charCodeAt(0)));
    await viewer.pending;
    // Leave time for several browser paints before the next group of bytes.
    // The old frame must remain intact even after both new strips arrive.
    const phase = [];
    for (let i = 0; i < 3; i++) {
      await new Promise(requestAnimationFrame);
      phase.push([marker(8), marker(472)]);
    }
    samples.push(phase);
  }
  return { acks, errors, samples };
}

async function queueFeedback() {
  const { Viewer } = await import('/viewer.js');
  const context = document.createElement('canvas').getContext('2d');
  const errors = [], depths = [];
  let ack;
  const viewer = new Viewer({
    context, painted() {}, frame() {}, webCursor() {},
    webStatus(code, message) { if (code === 'error') errors.push(message); },
    webSend(udp, bytes) {
      const msg = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
      depths.push([msg.getUint32(4, true), msg.getUint16(2, true), viewer.decodeQueue]);
      ack();
    }
  });
  function send(op, length, delivered = length) {
    const bytes = new Uint8Array(delivered + 4);
    const header = new DataView(bytes.buffer);
    header.setUint32(0, length, true);
    bytes[4] = op;
    if (op === 6) {
      header.setUint16(9, 1, true);
      header.setUint16(11, 1, true);
    } else if (op === 7) {
      header.setUint16(5, 64, true);
      header.setUint16(7, 64, true);
    }
    viewer.receive(bytes);
  }
  function present(id) {
    const receipt = new Promise(resolve => { ack = resolve; });
    viewer.present(id);
    return receipt;
  }
  // Delay dispatch after presenting a frame, as if the next decoder were busy.
  let resume;
  viewer.pending = new Promise(resolve => { resume = resolve; });
  const first = present(5);
  send(7, 9 + 4 * 64 * 64); // Cursor data is separate from graphics.
  for (let i = 0; i < 10; i++) send(6, 13);
  await first;
  resume();
  await viewer.pending;
  const drained = viewer.decodeQueue; // Fills retained until the next presentation.
  await present(6);

  // A split command reserves a large buffer. Charge only complete commands
  // and saturate the 16-bit field instead of wrapping a large backlog to zero.
  const size = 4 * 1024 * 1024;
  send(11, size, 1024);
  await present(7);
  viewer.pending = new Promise(resolve => { resume = resolve; });
  viewer.receive(new Uint8Array(size - 1024));
  await present(8);
  viewer._web_eof();
  resume();
  await viewer.pending;
  return { errors, depths, drained, closed: viewer.decodeQueue };
}

async function test(name) {
  assert(['chromium', 'webkit', 'firefox'].includes(name), 'Unsupported browser: ' + name);
  const browser = await playwright[name].launch({ executablePath: process.env['WEB_' + name.toUpperCase()] });
  let watchdog;
  try {
    const page = await browser.newPage();
    await page.route('**/*', route => {
      switch (route.request().url()) {
        case origin:
          return route.fulfill({ contentType: 'text/html', body: '<canvas width="640" height="480"></canvas>' });
        case origin + 'color.js':
          return route.fulfill({ contentType: 'text/javascript', path: join(__dirname, '../static/color.js') });
        case origin + 'viewer.js':
          return route.fulfill({ contentType: 'text/javascript', body: source });
        default:
          return route.abort();
      }
    });
    await page.goto(origin);
    const [{ samples, errors, acks }, queue] = await Promise.race([
      Promise.all([page.evaluate(exercise, deliveries), page.evaluate(queueFeedback)]),
      new Promise((_, reject) => {
        watchdog = setTimeout(() => reject(new Error(name + ' stalled during presentation')), 10000);
      })
    ]);
    assert.deepEqual(errors, []);
    for (const [phase, paints] of samples.entries()) {
      const expected = phase === deliveries.length - 1 ? 2 : 1;
      for (const markers of paints)
        assert.deepEqual(markers, [expected, expected], name + ' exposed a partial frame in phase ' + phase);
    }
    assert.deepEqual(acks, [[frames[0], 1, 1], [frames[1], 2, 2]]);
    assert.deepEqual(queue, {
      errors: [], drained: 0, closed: 0,
      depths: [[5, 2, 130], [6, 0, 0], [7, 0, 0], [8, 65535, 4 * 1024 * 1024]]
    });
    console.log(name + ' passed atomic scroll presentation, ACK ordering and decode queue feedback');
  } finally {
    clearTimeout(watchdog);
    await browser.close();
  }
}

async function main() {
  const names = process.argv.slice(2);
  for (const name of names.length ? names : ['chromium']) await test(name);
}
main().catch(error => { console.error(error); process.exitCode = 1; });
