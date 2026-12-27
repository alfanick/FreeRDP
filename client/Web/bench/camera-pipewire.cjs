// SPDX-License-Identifier: Apache-2.0
// Private browser side of camera-pipewire.py. Requires its isolated runtime.
const { chromium } = require('playwright-core');
const { spawn } = require('node:child_process');
const assert = require('node:assert/strict');
const runtime = process.env.WEB_TEST_RUNTIME;
if (!runtime || process.env.PIPEWIRE_RUNTIME_DIR !== runtime || process.env.XDG_RUNTIME_DIR === runtime)
  throw Error('Run camera-pipewire.py to isolate the media stack');
const url = require('node:fs').readFileSync(0, 'utf8').trim();
if (!url.startsWith('http://127.0.0.1:')) throw Error('Expected an isolated loopback test');
let browser, page, reader;
const wait = ms => new Promise(resolve => setTimeout(resolve, ms));
async function until(fn, desc) {
  for (let i=0; i<100; i++) { if (await fn()) return; await wait(100); }
  throw Error(desc);
}
async function check() {
  browser = await chromium.launch({ executablePath: process.env.WEB_CHROMIUM,
    args: ['--no-sandbox', '--disable-gpu', '--disable-dev-shm-usage',
      '--allow-loopback-in-peer-connection', '--disable-features=WebRtcHideLocalIpsWithMdns',
      '--use-fake-device-for-media-stream', '--use-fake-ui-for-media-stream'] });
  page = await browser.newPage({ viewport: { width: 1280, height: 720 } });
  await page.addInitScript(forceJPEG => {
    if (forceJPEG) Object.defineProperty(window, 'VideoEncoder', { value: undefined });
    const fake = navigator.mediaDevices.getUserMedia.bind(navigator.mediaDevices);
    window.tracks = [];
    window.lenses = [];
    navigator.mediaDevices.getUserMedia = async ({video, audio}) => {
      if (audio || window.tracks.some(t => t.readyState !== 'ended')) throw Error('unexpected device');
      window.lenses.push(video.facingMode.exact || video.facingMode.ideal);
      // Chromium has one simulated camera. Check the requested lens and
      // acquire that same fake source even for the rear-facing test.
      delete video.facingMode;
      const stream = await fake({ video, audio: false });
      window.tracks.push(stream.getVideoTracks()[0]);
      return stream;
    };
  }, process.env.WEB_FORCE_MJPEG === '1');
  await page.goto(url);
  const stopped = () => page.evaluate(() => window.tracks.every(t => t.readyState === 'ended'));
  const visible = id => page.locator('#camera-' + id).isVisible();
  await until(() => page.evaluate(() => window.consoleRDPStats?.state === 'connected'), 'RDP connection');
  const node = 'freerdp.camera.unknown';
  await until(() => require('node:child_process').execFileSync('pw-cli', ['ls','Node']).includes(node),
    'PipeWire source enumeration');
  assert.equal(await visible('approve'), false);
  assert.equal(await page.evaluate(() => window.tracks.length), 0);
  for (let attempt = 0; attempt < 2; attempt++) {
    let frames = 0, previous, data = Buffer.alloc(0);
    reader = spawn('gst-launch-1.0', ['-q','pipewiresrc','target-object=' + node,'!',
      'video/x-raw,format=YUY2,width=1920,height=1080','!','videoscale','!','videoconvert','!',
      'video/x-raw,format=GRAY8,width=160,height=90','!','fdsink','fd=1']);
    reader.stdout.on('data', piece => {
      data = Buffer.concat([data, piece]);
      while (data.length >= 14400) {
        const frame = data.subarray(0,14400);
        data = data.subarray(14400);
        if (new Set(frame).size > 8 && !frame.equals(previous || Buffer.alloc(0))) frames++;
        previous = frame;
      }
    });
    await until(async () => await page.getAttribute('#toggle', 'data-camera') === 'pending', 'consumer demand');
    assert.equal(await visible('approve'), false);
    await page.click('#toggle');
    await until(() => visible('approve'), 'camera in session menu');
    if (!attempt) await wait(3500); // longer than the first-frame watchdog
    assert(await stopped());
    assert.equal(frames, 0);
    await page.click('#camera-approve', {timeout: 3000});
    await until(() => frames >= 4, 'motion reaching PipeWire');
    assert.equal(await page.getAttribute('#toggle', 'data-camera'), 'active');
    await page.click('#toggle');
    assert.equal(await visible('flip'), false);
    assert.equal(await visible('stop'), false);
    await page.click('#toggle');
    if (!attempt) {
      await page.click('#camera-flip', {timeout: 3000});
      await until(() => page.evaluate(() => window.tracks.length === 2), 'lens switch');
      const changed = frames;
      await until(() => frames >= changed + 8, 'motion after switching');
      assert.deepEqual(await page.evaluate(() => window.lenses), ['user','environment']);
      await until(() => page.evaluate(() => window.consoleRDPStats?.camera_fps > 0), 'camera metrics');
      if (process.env.WEB_CAMERA_HD === '1')
        await until(() => page.evaluate(() => window.consoleRDPStats.camera_height === 1080), '1080p promotion');
      if (process.env.WEB_FORCE_MJPEG === '1')
        assert.equal(await page.evaluate(() => window.consoleRDPStats.camera_codec), 'MJPEG');
      console.log('PipeWire 1080p output, source', await page.evaluate(() => {
        const s = window.consoleRDPStats;
        return { link: s.transport, rdp: s.rdp_transport, udpReady: s.udp_ready,
          cameraUdpBytes: s.udp_camera, codec: s.camera_codec,
          width: s.camera_width, height: s.camera_height, fps: s.camera_fps, kbps: s.camera_kbps };
      }));
    } else {
      await page.evaluate(() => {
        Object.defineProperty(document, 'hidden', { value: true, configurable: true });
        document.dispatchEvent(new Event('visibilitychange'));
        delete document.hidden;
        document.dispatchEvent(new Event('visibilitychange'));
      });
      assert(await stopped());
      const review = page.locator('#camera-resume');
      assert(await review.evaluate(button => !button.hidden));
      await review.evaluate(button => button.click());
      await until(() => visible('approve'), 'review paused camera');
      assert(await stopped());
      await page.click('#camera-approve', {timeout: 3000});
      await until(() => visible('flip'), 'reapprove');
      await page.click('#camera-stop', {timeout: 3000});
      assert(await stopped());
    }
    await page.click('#toggle');
    reader.kill();
    await until(stopped, 'release after reader exit');
    await wait(400);
  }
  assert.equal(await page.evaluate(() => window.tracks.length), 4);
  console.log('PASS permission delay, motion, flip, release, reopen, pause, reapprove, stop');
}
check().catch(async error => {
  console.error(String(error.message).split('\n')[0].replace(/https?:\S+/g,'[redacted]'));
  if (page) console.error(await page.evaluate(() => {
    const s = window.consoleRDPStats || {};
    return [s.state, s.camera_state, s.camera_codec, s.camera_fps, window.tracks?.length];
  }).catch(() => 'closed'));
  process.exitCode = 1;
}).finally(async () => { reader?.kill(); await browser?.close(); });
