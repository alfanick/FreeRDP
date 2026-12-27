// SPDX-License-Identifier: Apache-2.0
// Verify the browser's final sRGB pixels from synthetic X11 charts. After
// building the host worker and tiles bundle, generate the fixtures with
// python3 -B client/Web/native/test_worker.py build-web/native/baseline --hevc --charts build-web/colors
// With the Playwright prerequisites in atomic.cjs, run
// node client/Web/bench/colors.cjs build-web/colors chromium webkit

const assert = require('node:assert/strict');
const { readFileSync, existsSync } = require('node:fs');
const { join } = require('node:path');
const playwright = require('playwright-core');

const origin = 'http://127.0.0.1/';
const source = readFileSync(join(__dirname, '../static/viewer.js'));
const dist = join(__dirname, '../../../build-web/dist');
const [folder, ...names] = process.argv.slice(2);
const samples = JSON.parse(readFileSync(join(folder, 'samples.json')));

async function render({ packet, samples, flags }) {
  const { Viewer } = await import('/viewer.js');
  const context = document.querySelector('canvas').getContext('2d', { alpha: false });
  const errors = [];
  let space, format, frames = 0;
  const draw = context.drawImage.bind(context);
  context.drawImage = (frame, ...args) => {
    if (frame.colorSpace) {
      const { primaries, transfer, matrix, fullRange } = frame.colorSpace;
      space = { primaries, transfer, matrix, fullRange };
      format = frame.format;
    }
    return draw(frame, ...args);
  };
  const viewer = new Viewer({
    context, tiles: flags === 4, webHardware: {},
    webResize(w, h) {
      context.canvas.width = w;
      context.canvas.height = h;
    },
    webPaint(x, y, w, h, stride, ptr, heap) {
      const image = context.createImageData(w, h);
      for (let i = 0; i < h; i++, ptr += stride)
        image.data.set(heap.subarray(ptr, ptr + w * 4), i * w * 4);
      context.putImageData(image, x, y);
    },
    loadScript: src => new Promise((resolve, reject) => {
      const script = document.createElement('script');
      script.src = src;
      script.onload = resolve;
      script.onerror = reject;
      document.head.appendChild(script);
    }),
    webDecoder() {},
    webDecoderError(name) { errors.push('decode failed: ' + name); },
    tileFailed() { errors.push('tile decode failed'); },
    webStatus(code, message) { if (code === 'error') errors.push(message); },
    webSend() {},
    painted() {},
    frame() { frames++; }
  });
  viewer.receive(Uint8Array.from(atob(packet), value => value.charCodeAt(0)));
  await viewer.pending;
  const actual = samples.map(([x, y]) => [...context.getImageData(x, y, 1, 1).data.slice(0, 3)]);
  viewer._web_eof();
  return { frames, errors, actual, format, space };
}

async function test(name) {
  assert(['chromium', 'webkit', 'firefox'].includes(name));
  const browser = await playwright[name].launch({ executablePath: process.env['WEB_' + name.toUpperCase()] });
  try {
    let unmodified = false;
    const page = await browser.newPage();
    await page.route('**/*', route => {
      switch (route.request().url()) {
        case origin:
          return route.fulfill({ contentType: 'text/html', body: '<canvas></canvas>' });
        case origin + 'color.js':
          if (unmodified)
            return route.fulfill({ contentType: 'text/javascript', body: 'export const fullRange = data => data;' });
          return route.fulfill({ contentType: 'text/javascript', path: join(__dirname, '../static/color.js') });
        case origin + 'viewer.js':
          return route.fulfill({ contentType: 'text/javascript', body: source });
        case origin + 'tiles.js':
          return route.fulfill({ contentType: 'text/javascript', path: join(dist, 'tiles.js') });
        case origin + 'tiles.wasm':
          return route.fulfill({ contentType: 'application/wasm', path: join(dist, 'tiles.wasm') });
        default:
          return route.abort();
      }
    });
    for (const flags of [1, 3, 0, 4]) {
      for (const depth of [24, 30]) {
        const fixture = join(folder, 'x' + depth + '-' + flags + '.bin');
        if (flags === 3 && !existsSync(fixture)) continue;
        await page.goto(origin);
        const codec = flags === 3 ? 'hvc1.1.6.L93.B0' : 'avc1.42e01f';
        if ((flags & 1) && !await page.evaluate(async codec =>
          typeof VideoDecoder === 'function' && (await VideoDecoder.isConfigSupported({ codec })).supported, codec)) {
          console.log(name, 'skipped unsupported', codec);
          break;
        }
        const packet = readFileSync(fixture).toString('base64');
        const { actual, errors, format, space, frames } = await page.evaluate(render, { packet, samples, flags });
        const label = [name, 'X' + depth, ['Native tiles', 'H.264', '', 'HEVC', 'WASM tiles'][flags]].join(' ');
        // Linux WebKit/GStreamer may pass the AVC probe but require AVCC.
        // Confirm on an untouched stream before skipping this combination.
        if (name === 'webkit' && flags === 1 && errors.includes('decode failed: avc1')) {
          unmodified = true;
          await page.goto(origin);
          const baseline = await page.evaluate(render, { packet, samples, flags });
          unmodified = false;
          if (baseline.errors.includes('decode failed: avc1')) {
            console.log(label, 'skipped unsupported AVC Annex B');
            continue;
          }
        }
        assert.deepEqual(errors, [], label);
        assert.equal(frames, 4, label);
        const delta = actual.flatMap((rgb, i) => rgb.map((v, j) => Math.abs(samples[i][j + 2] - v)));
        const peak = Math.max(...delta);
        assert(peak <= 8, label + ' peak channel error ' + peak);
        for (let i = 1; i < 14; i++)
          assert(actual[i][0] > actual[i - 1][0], label + ' clipped grayscale at ' + samples[i][2]);
        if (flags & 1) {
          assert.equal(space?.fullRange, true, label + ' range');
          assert.equal(space?.matrix, 'bt709', label + ' matrix');
        }
        console.log(label, format || 'RGBA', 'peak channel error', peak);
      }
    }
  } finally {
    await browser.close();
  }
}

async function main() {
  for (const name of names.length ? names : ['chromium']) await test(name);
}
main().catch(error => { console.error(error); process.exitCode = 1; });
