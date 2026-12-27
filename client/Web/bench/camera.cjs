// SPDX-License-Identifier: Apache-2.0
// Node.js 20+ and Playwright, install as in atomic.cjs. From the repo root:
// NODE_PATH="$deps/node_modules" node client/Web/bench/camera.cjs chromium webkit
// WEB_CHROMIUM can select Chromium with AVC enabled. No network or sensors.
// A synthetic canvas feeds the browser's actual video and JPEG/AVC encoders.
const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const playwright = require('playwright-core');
const script = readFileSync(join(__dirname, '../static/camera.js'));

async function exercise(mockVideo) {
  const { createCamera, cameraAvcSupported } = await import('/camera.js');
  const wait = ms => new Promise(resolve => setTimeout(resolve, ms));
  const check = (ok, message) => { if (!ok) throw new Error(message); };
  async function until(predicate, description) {
    for (let i = 0; i < 120 && !predicate(); ++i) await wait(25);
    check(predicate(), description);
  }
  const canvas = document.createElement('canvas');
  canvas.width = 1280;
  canvas.height = 720;
  const ctx = canvas.getContext('2d');
  // WPE WebKit can lose canvas.captureStream() after a stream replacement.
  // Feed the same CanvasImageSource directly to its encoders. Chromium also
  // exercises HTMLVideoElement.play() with a real synthetic MediaStream.
  if (mockVideo) {
    const create = document.createElement.bind(document);
    document.createElement = name => {
      if (name !== 'video') return create(name);
      const video = create('canvas');
      video.width = canvas.width;
      video.height = canvas.height;
      return Object.assign(video, {
        videoWidth: canvas.width, videoHeight: canvas.height, readyState: 3,
        play() {}, pause() {},
        requestVideoFrameCallback(fn) {
          return setTimeout(() => {
            video.getContext('2d').drawImage(canvas, 0, 0);
            fn();
          }, 33);
        },
        cancelVideoFrameCallback: clearTimeout.bind(window)
      });
    };
  }
  const paint = setInterval(() => {
    ctx.fillStyle = '#2483ba';
    ctx.fillRect(0, 0, ctx.canvas.width, ctx.canvas.height);
    ctx.fillStyle = 'white';
    ctx.fillRect(Math.round(performance.now()) % 900, 25, 75, 125);
  }, 30);
  const tracks = [], constraints = [], requests = [], metrics = {};
  let deferred, fail, status, ack = true, rejected = false, dropped = false;
  Object.defineProperty(navigator, 'mediaDevices', { value: {
    async getUserMedia(opts) {
      check(tracks.every(t => t.readyState === 'ended'), 'multiple streams');
      constraints.push(opts);
      if (fail) throw new DOMException('test', 'NotAllowedError');
      if (deferred) await new Promise(resolve => { deferred = resolve; });
      const track = { readyState: 'live', stop() { this.readyState = 'ended'; }, getSettings() { return {}; } };
      const stream = mockVideo ? { getTracks: () => [track], getVideoTracks: () => [track] } :
        canvas.captureStream(30);
      tracks.push(stream.getVideoTracks()[0]);
      return stream;
    }
  } });
  const avc = await cameraAvcSupported();
  const camera = createCamera({
    state(device, name) { check(device === 'camera', 'device name'); status = name; },
    stats(values) { Object.assign(metrics, values); },
    send(op, id, bytes) {
      if (op === 19) return true;
      check(op === 18 && bytes.length >= 9, 'frame envelope');
      const payload = bytes.subarray(4);
      const seq = new DataView(bytes.buffer, bytes.byteOffset).getUint32(0, true);
      const key = payload[0] === 255 || payload.some((v, i) =>
        i >= 3 && (v & 31) === 5 && payload[i - 1] === 1 && !payload[i - 2] && !payload[i - 3]);
      if (rejected) {
        dropped = true;
        rejected = false;
        return false;
      }
      requests.push({ id, seq, key, jpeg: payload[0] === 255 && payload[1] === 216 &&
        payload.at(-2) === 255 && payload.at(-1) === 217 });
      if (ack) {
        const bytes = new Uint8Array(5);
        new DataView(bytes.buffer).setUint32(0, seq, true);
        setTimeout(() => camera.receive(20, id, bytes), 10);
      }
      return true;
    }
  });
  const demand = (id, codec = 2) => camera.receive(16, id, new Uint8Array([codec]));
  const stop = id => camera.receive(17, id, new Uint8Array());
  await camera.approve();
  demand(1);
  check(!constraints.length && status === 'pending', 'must not open on discovery or demand');
  camera.deny();
  check(status === 'blocked' && !constraints.length, 'deny without acquiring');
  fail = true;
  await camera.approve();
  check(!tracks.length && status === 'blocked', 'browser rejection');
  fail = false;
  deferred = true;
  const attempt = camera.approve();
  stop(1);
  deferred();
  deferred = null;
  await attempt;
  check(tracks[0].readyState === 'ended' && status === 'idle', 'discard late permission');
  demand(2);
  await camera.approve();
  await until(() => requests.length >= 2, 'MJPEG capture');
  check(status === 'active' && requests.every(p => p.jpeg && p.id === 2), 'JPEG format');
  check(!constraints.at(-1).audio && constraints.at(-1).video.facingMode.ideal === 'user', 'front');
  stop(1);
  check(status === 'active', 'ignore stale stop');
  await camera.flip();
  check(constraints.at(-1).video.facingMode.exact === 'environment', 'rear');
  camera.feedback({ pressure: 2, device_buffered_bytes: 800000 });
  await wait(200);
  const mark = requests.length;
  await wait(1100);
  check(requests.length === mark, 'backpressure before encoding');
  camera.feedback({});
  await until(() => requests.length > mark, 'resume');
  ack = false;
  const pause = requests.length;
  await wait(2200);
  check(requests.length > pause && requests.length <= pause + 6, 'bounded in-flight frames');
  stop(2);
  const completed = requests.length;
  check(tracks.at(-1).readyState === 'ended', 'demand release');
  demand(3, avc ? 1 : 2);
  await wait(100);
  check(status === 'pending' && requests.length === completed, 'fresh consent required');
  ack = true;
  await camera.approve();
  await until(() => requests.length >= completed + 3, 'second capture');
  check(requests[completed].key && requests[completed].jpeg === !avc, 'first frame decodable');
  rejected = true;
  const before = requests.length;
  await until(() => dropped && requests.length > before, 'recover after rejected upload');
  check(requests[before].key, 'requested IDR after failed send');
  camera.pause();
  check(status === 'paused' && tracks.at(-1).readyState === 'ended' && !metrics.camera_fps, 'pause');
  stop(3);
  check(status === 'idle', 'paused reader closed');
  Object.defineProperty(document, 'hidden', { configurable: true, value: true });
  demand(4);
  const prior = tracks.length;
  await camera.approve();
  check(status === 'paused' && tracks.length === prior, 'hidden demand');
  delete document.hidden;
  await camera.approve();
  check(status === 'active' && tracks.length === prior + 1, 'review paused request');
  camera.stop();
  check(tracks.at(-1).readyState === 'ended' && !metrics.camera_fps, 'manual stop');
  camera.close();
  demand(5);
  await camera.approve();
  check(status === 'idle' && tracks.every(t => t.readyState === 'ended'), 'closed');
  clearInterval(paint);
  return { avc, frames: requests.length };
}

(async () => {
  const names = process.argv.slice(2);
  for (const name of names.length ? names : ['chromium']) {
    const browser = await playwright[name].launch({ executablePath: process.env['WEB_' + name.toUpperCase()] });
    try {
      const page = await browser.newPage();
      const errors = [];
      page.on('pageerror', error => errors.push(error.message));
      await page.route('**/*', route => {
        const path = new URL(route.request().url()).pathname;
        if (path === '/') return route.fulfill({ contentType: 'text/html', body: '<title>Camera</title>' });
        if (path === '/camera.js') return route.fulfill({ contentType: 'text/javascript', body: script });
        return route.abort();
      });
      await page.goto('http://127.0.0.1/');
      const result = await page.evaluate(exercise, name === 'webkit');
      assert.deepEqual(errors, []);
      console.log(name, 'MJPEG', result.avc ? '+ AVC' : '(no AVC encoder)', result.frames, 'frames, passed');
    } finally {
      await browser.close();
    }
  }
})().catch(error => { console.error(error); process.exitCode = 1; });
