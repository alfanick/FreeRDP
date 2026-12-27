// SPDX-License-Identifier: Apache-2.0
// After the regular web build, with playwright-core, Xvfb, xauth, pulseaudio,
// PipeWire, WirePlumber and GStreamer pipewiresrc installed:
//   node client/Web/bench/audio-session.cjs viewer-ws websocket
//   WEB_BROWSER=webkit node client/Web/bench/audio-session.cjs viewer-ws
// WEB_FORCE_OPUS_WASM=1 disables native codecs in the test page.
// All subprocesses see private runtimes. The only inputs are synthetic tones.
const playwright = require('playwright-core');
const { spawn, execFileSync } = require('node:child_process');
const { mkdtempSync, mkdirSync, rmSync, writeFileSync, existsSync } = require('node:fs');
const { join, resolve } = require('node:path');
const { randomBytes, randomInt } = require('node:crypto');
const { once } = require('node:events');
const { setTimeout: wait } = require('node:timers/promises');
const assert = require('node:assert/strict');
const root = resolve(__dirname, '../../..');
const engine = process.env.WEB_BROWSER || 'chromium';
assert(['chromium', 'webkit'].includes(engine), 'Expected WEB_BROWSER=chromium or webkit');

async function ready(probe, description, timeout = 12000) {
  const deadline = Date.now() + timeout;
  while (Date.now() < deadline) {
    if (await probe()) return;
    await wait(100);
  }
  throw new Error('Timed out waiting for ' + description);
}

async function stop(child) {
  if (!child.pid || child.exitCode !== null || child.signalCode) return;
  const timeout = setTimeout(() => child.kill('SIGKILL'), 5000);
  try { child.kill(); await once(child, 'exit'); }
  finally { clearTimeout(timeout); }
}

function installTones(forceFallback) {
  if (forceFallback) {
    Object.defineProperty(window, 'AudioEncoder', { value: undefined });
    Object.defineProperty(window, 'AudioDecoder', { value: undefined });
  }
  // Keep render timing real, but give Chromium a null output sink. Probe
  // actual decoded output with an analyser, then mute it a second time.
  const Native = AudioContext;
  let context, analyser, oscillator, track;
  window.AudioContext = class extends Native {
    constructor(opts) {
      super({ ...opts, sinkId: { type: 'none' } });
      context = this;
    }
    createGain() {
      const gain = super.createGain();
      analyser = this.createAnalyser();
      const silent = super.createGain();
      silent.gain.value = 0;
      gain.connect(analyser).connect(silent).connect(this.destination);
      gain.connect = () => gain;
      return gain;
    }
  };
  window.heard = () => {
    if (!analyser) return false;
    const bins = new Float32Array(analyser.frequencyBinCount);
    analyser.getFloatFrequencyData(bins);
    const peak = Math.max(...bins);
    const hz = bins.indexOf(peak) * context.sampleRate / analyser.fftSize;
    const dbfs = window.consoleRDPStats?.speaker_peak_dbfs;
    return peak > -45 && Math.abs(hz - 440) < 25 && Number.isFinite(dbfs) && dbfs > -45 &&
      { analyser_hz: Math.round(hz), speaker_peak_dbfs: dbfs };
  };
  window.captures = 0;
  window.released = () => track?.readyState === 'ended';
  Object.defineProperty(navigator, 'mediaDevices', { value: {
    getUserMedia({ audio, video }) {
      if (!audio || video) throw new Error('Unexpected device');
      window.captures++;
      const dest = context.createMediaStreamDestination();
      oscillator = context.createOscillator();
      oscillator.frequency.value = 660;
      oscillator.connect(dest);
      oscillator.start();
      track = dest.stream.getAudioTracks()[0];
      return Promise.resolve(dest.stream);
    }
  } });
}

async function run(mode) {
  const work = mkdtempSync('/tmp/crdp-audio-');
  const audio = join(work, 'audio');
  const runtime = join(work, 'runtime');
  const pulse = join(audio, 'pulse/native');
  const children = [];
  let browser, page, logs = '';
  try {
    for (const name of ['audio', 'audio/pulse', 'runtime', 'config', 'state', 'cache'])
      mkdirSync(join(work, name), { mode: 0o700 });
    writeFileSync(join(work, 'alsa.conf'), 'pcm.!default { type null }\n');
    const go = JSON.parse(execFileSync('go', ['env', '-json', 'GOPATH', 'GOCACHE', 'GOMODCACHE']));
    const env = {
      PATH: process.env.PATH, HOME: work, ...go, TMPDIR: work, WEB_TEST_RUNTIME: audio,
      ALSA_CONFIG_PATH: join(work, 'alsa.conf'), PULSE_SERVER: 'unix:' + pulse,
      PULSE_RUNTIME_PATH: join(audio, 'pulse'), PIPEWIRE_RUNTIME_DIR: audio,
      XDG_CONFIG_HOME: join(work, 'config'), XDG_STATE_HOME: join(work, 'state'),
      XDG_CACHE_HOME: join(work, 'cache'), XDG_RUNTIME_DIR: runtime,
      DBUS_SESSION_BUS_ADDRESS: 'unix:path=' + work + '/disabled',
      DBUS_SYSTEM_BUS_ADDRESS: 'unix:path=' + work + '/disabled',
      XAUTHORITY: join(work, 'auth'), LIBGL_ALWAYS_SOFTWARE: '1'
    };
    function spawnPrivate(command, args) {
      const child = spawn(command, args, { cwd: root, env, stdio: ['ignore', 'pipe', 'pipe'] });
      children.unshift(child);
      child.stderr.on('data', bytes => { logs = (logs + bytes).slice(-12000); });
      child.on('error', err => { logs += err.message; });
      return child;
    }
    let display;
    do { display = randomInt(300, 3000); } while (existsSync('/tmp/.X11-unix/X' + display));
    writeFileSync(env.XAUTHORITY, '', { mode: 0o600 });
    execFileSync('xauth', ['add', ':' + display, '.', randomBytes(16).toString('hex')], { env });
    const x = spawnPrivate('Xvfb', [':' + display, '-screen', '0', '1280x720x24', '-nolisten', 'tcp',
      '-auth', env.XAUTHORITY, '-noreset', '-displayfd', '1', '-extension', 'GLX']);
    let number = '';
    x.stdout.on('data', data => { number += data; });
    await ready(() => +number === display, 'private X11');
    spawnPrivate('pipewire', []);
    await ready(() => existsSync(join(audio, 'pipewire-0')), 'private PipeWire');
    spawnPrivate('wireplumber', ['--profile=policy']); // No device discovery
    // WebKit needs a running output clock. Keep its sink separate from
    // desktop.monitor, the synthetic source captured by Shadow.
    spawnPrivate('pulseaudio', ['-n', '--daemonize=no', '--disable-shm', '--use-pid-file=no',
      '--exit-idle-time=-1', '--load=module-native-protocol-unix socket=' + pulse,
      '--load=module-null-sink sink_name=desktop rate=48000 channels=2',
      '--load=module-sine sink=desktop frequency=440',
      '--load=module-null-sink sink_name=browser rate=48000 channels=2']);
    await ready(() => existsSync(pulse), 'null sink');
    const relay = spawnPrivate('./run_web', ['--no-build', '--local', '--display', ':' + display,
      '--port', '0', '--mode', mode, '--log-level', 'debug']);
    let url;
    relay.stdout.on('data', data => { url ||= String(data).match(/URL (http:\/\/127\.0\.0\.1:\d+\/\S+)/)?.[1]; });
    await ready(() => url, 'loopback relay', 30000);
    const browserEnv = { ...env, PIPEWIRE_RUNTIME_DIR: runtime, PULSE_SINK: 'browser', PULSE_SOURCE: 'browser.monitor' };
    if (engine === 'chromium') browserEnv.PULSE_SERVER = 'unix:' + work + '/disabled';
    if (process.env.LD_LIBRARY_PATH) browserEnv.LD_LIBRARY_PATH = process.env.LD_LIBRARY_PATH;
    browser = await playwright[engine].launch({ executablePath: process.env['WEB_' + engine.toUpperCase()],
      env: browserEnv, args: engine === 'chromium' ?
        ['--mute-audio', '--use-fake-device-for-media-stream', '--disable-audio-output'] : [] });
    page = await browser.newPage({ viewport: { width: 1280, height: 720 } });
    page.setDefaultTimeout(15000);
    page.on('pageerror', err => { logs += err.message; });
    await page.addInitScript(installTones, process.env.WEB_FORCE_OPUS_WASM === '1');
    await page.goto(url);
    await page.waitForFunction(() => document.body.dataset.state === 'connected');
    await page.locator('#screen').click();
    const tone = await page.waitForFunction(() => window.heard());
    assert.equal(await page.evaluate(() => window.captures), 0);
    assert.equal(await page.locator('#mic-approve').count(), 0);
    const reader = spawnPrivate('gst-launch-1.0', ['-q', 'pipewiresrc',
      'target-object=freerdp.microphone', '!', 'audio/x-raw,format=S16LE,channels=1,rate=48000',
      '!', 'fdsink', 'fd=1', 'sync=false']);
    let crossings = 0, previous = 0, samples = 0, matched = 0;
    reader.stdout.on('data', data => {
      for (let i = 0; i + 1 < data.length; i += 2) {
        const value = data.readInt16LE(i);
        if (previous < 0 && value >= 0) crossings++;
        previous = value;
        if (++samples === 4800) {
          if (Math.abs(crossings - 66) < 5) matched++;
          samples = crossings = 0;
        }
      }
    });
    await page.locator('#mic-approve').waitFor();
    assert.equal(await page.evaluate(() => window.captures), 0);
    await page.locator('#mic-approve').click();
    await ready(() => matched >= 3, '660 Hz at the desktop reader');
    await page.waitForFunction(() => consoleRDPStats.mic_kbps > 12 && consoleRDPStats.speaker_kbps > 20);
    const observed = await page.evaluate(() => {
      const { speaker_kbps, mic_kbps, speaker_codec, mic_codec, transport, viewer, udp_ready, udp_speaker, udp_mic } = consoleRDPStats;
      return { speaker_kbps, mic_kbps, speaker_codec, mic_codec, transport, viewer, udp_ready, udp_speaker, udp_mic };
    });
    assert.equal(observed.viewer, mode.startsWith('viewer'));
    if (process.env.WEB_FORCE_OPUS_WASM === '1') {
      assert.equal(observed.speaker_codec, 'Opus WASM');
      assert.equal(observed.mic_codec, 'Opus WASM');
    }
    // A tab change must destroy the active audio graph. The reader remains
    // open. Returning to the page must require a new explicit approval.
    await page.evaluate(() => {
      Object.defineProperty(document, 'hidden', { configurable: true, value: true });
      document.dispatchEvent(new Event('visibilitychange'));
      if (!window.released()) throw new Error('Microphone survived hide');
      delete document.hidden;
      document.dispatchEvent(new Event('visibilitychange'));
    });
    await page.click('#toggle');
    await page.click('#mic-resume');
    await page.waitForSelector('#mic-approve');
    assert.equal(await page.evaluate(() => window.captures), 1);
    await page.click('#toggle');
    await page.click('#mic-approve');
    const before = matched;
    await ready(() => matched >= before + 5, 'capture after fresh approval');
    await stop(reader);
    await page.waitForFunction(() => window.released());
    assert.equal(await page.evaluate(() => window.captures), 2);
    await page.locator('#sound').click();
    await page.waitForFunction(() => consoleRDPStats.speaker_state === 'muted');
    await page.waitForFunction(() => consoleRDPStats.speaker_kbps === 0);
    console.log(engine, mode, { ...observed, ...await tone.jsonValue() },
      '440 Hz playback, 660 Hz capture, mute and release passed');
  } catch (error) {
    if (page && !page.isClosed()) console.error(await page.evaluate(() => {
      const { state, speaker_state, mic_state, mic_kbps, speaker_kbps, paints } = window.consoleRDPStats || {};
      return { state, speaker_state, mic_state, mic_kbps, speaker_kbps, paints };
    }).catch(() => null));
    // Do not print connection tokens, SDP, window contents or audio data.
    console.error(logs.split('\n').filter(line => /pulseaudio|audin|rdpsnd|pipewire|[Ee]rror|[Ff]ailed|[Ss]peaker|microphone/.test(line) &&
      !/[#@]|URL|password|token/i.test(line)).slice(-10).join('\n'));
    throw error;
  } finally {
    await browser?.close();
    for (const child of children) await stop(child);
    rmSync(work, { recursive: true, force: true });
  }
}

(async () => {
  for (const mode of process.argv.length > 2 ? process.argv.slice(2) : ['viewer-ws', 'websocket'])
    await run(mode);
})().catch(err => { console.error(err.message.split('\n')[0].split('#')[0]); process.exitCode = 1; });
