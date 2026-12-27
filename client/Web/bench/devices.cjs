// SPDX-License-Identifier: Apache-2.0
// From the repo root after run_web --build-only. Requires Xvfb, xauth,
// Playwright and its browsers. No real coordinates, media or desktop.
const { spawn, execFileSync } = require('node:child_process');
const { mkdtempSync, writeFileSync, existsSync, rmSync } = require('node:fs');
const { randomBytes } = require('node:crypto');
const { once } = require('node:events');
const { setTimeout: sleep } = require('node:timers/promises');
const { createConnection } = require('node:net');
const assert = require('node:assert/strict');
const pw = require('playwright-core');

async function stop(child) {
  if (!child || child.exitCode !== null || child.signalCode) return;
  const done = once(child, 'exit');
  child.kill('SIGINT');
  const timer = setTimeout(() => child.kill('SIGTERM'), 12000);
  await done;
  clearTimeout(timer);
}

function request(runtime) {
  return new Promise((resolve, reject) => {
    const c = createConnection(runtime + '/freerdp-location.sock');
    let data = '';
    c.setTimeout(20000, () => c.destroy(new Error('Timeout')));
    c.on('data', b => data += b);
    c.on('error', reject);
    c.on('end', () => {
      try {
        const result = JSON.parse(data).location;
        resolve(Math.abs(result.lat - 12.345) < 0.00001 && Math.abs(result.lng + 23.456) < 0.00001);
      } catch { resolve(false); }
    });
  });
}

async function trial(browser, env, mode) {
  const server = spawn('build-web/web-relay', ['--no-build', '--local', '--display', env.DISPLAY,
    '--mode', mode, '--log-level', 'warn'], { env, stdio: ['ignore', 'pipe', 'pipe'] });
  const page = await browser.newPage({ viewport: { width: 1280, height: 720 } });
  const errors = [];
  let log = '';
  server.stderr.on('data', b => log = (log + b).slice(-10000));
  page.on('pageerror', e => errors.push(e.name));
  page.setDefaultTimeout(10000);
  try {
    const [b] = await once(server.stdout, 'data', { signal: AbortSignal.timeout(15000) });
    const url = String(b).match(/http:\/\/127[^\s]+/)[0];
    await page.addInitScript(() => {
      window.requests = 0;
      window.cancelled = 0;
      window.captures = 0;
      Object.defineProperty(navigator, 'geolocation', {value: {
        watchPosition(ok, bad, opts) {
          if (opts.maximumAge !== 0) throw new Error('stale');
          const n = ++window.requests;
          window.rejectFix = code => bad({ code });
          window.fix = () => ok({ timestamp: Date.now(), coords: {latitude: 12.345, longitude: -23.456} });
          return n;
        },
        clearWatch() { ++window.cancelled; }
      }});
      if (navigator.mediaDevices) navigator.mediaDevices.getUserMedia = () => {
        ++window.captures;
        return Promise.reject(new Error('Unexpected device request'));
      };
    });
    await page.goto(url);
    await page.waitForSelector('body[data-state=connected] #sound');
    await page.click('#screen');
    await page.waitForSelector('#sound.on');
    await sleep(700);
    assert.deepEqual(await page.evaluate(() => [requests, captures]), [0, 0]);
    // Simulate browser errors without sending a real location request.
    const messages = await page.evaluate(async () => {
      const { createLocation } = await import('/devices.js');
      let reason;
      const geo = createLocation({
        state: (_, status, message) => { if (status === 'unavailable') reason = message; },
        send: () => { throw new Error('unexpected location'); }
      });
      const messages = [1, 2, 3].map(id => {
        geo.receive(48, id);
        geo.approve();
        window.rejectFix(id);
        return reason;
      });
      geo.close();
      window.requests = window.cancelled = 0;
      return messages;
    });
    assert.match(messages[0], /denied/);
    assert.match(messages[1], /No location fix/);
    assert.match(messages[2], /timed out/);
    let cancelled;
    for (const round of [1, 2, 3]) {
      const answer = request(env.WEB_TEST_RUNTIME).catch(() => false);
      await page.waitForSelector('#tools #location-approve', { state: 'attached' });
      assert.equal(await page.isVisible('#location-approve'), false);
      assert.equal(await page.locator('#requests button').count(), 0);
      await page.click('#toggle');
      assert.equal(await page.evaluate(() => window.requests), round - 1);
      await page.click('#location-approve');
      await page.waitForFunction(n => window.requests === n, round);
      assert(await page.isVisible('#tools #location-stop'));
      await page.click('#toggle');
      if (round === 3) {
        cancelled = answer;
        await page.evaluate(() => {
          Object.defineProperty(document, 'hidden', {configurable: true, value: true});
          document.dispatchEvent(new Event('visibilitychange'));
          window.fix();
          delete document.hidden;
        });
        assert.equal(await page.evaluate(() => window.cancelled), round);
      } else {
        await page.evaluate(() => { window.fix(); window.fix(); });
        assert.equal(await answer, true);
        assert.equal(await page.evaluate(() => window.cancelled), round);
        await sleep(300);
      }
    }
    await page.click('#toggle');
    await page.click('#disconnect');
    await page.waitForSelector('body[data-state=disconnected]');
    assert.equal(await cancelled, false, 'a hidden tab sent a location');
    assert.deepEqual(errors, []);
    console.log(browser.browserType().name(), mode, 'PASS');
  } catch (e) {
    console.error(mode, await page.evaluate(() => [document.body.dataset.state, document.querySelector('#status')?.textContent, window.requests, window.captures]).catch(() => []), errors);
    console.error(log.split('\n').filter(s => /error|fail|refused|location|channel/i.test(s) && !/http|latitude|password/i.test(s)).slice(-12).join('\n'));
    throw e;
  } finally {
    await page.close();
    await stop(server);
  }
}

async function main() {
  const tmp = mkdtempSync('/tmp/crdp-device-');
  let id = 562;
  while (existsSync('/tmp/.X' + id + '-lock') || existsSync('/tmp/.X11-unix/X' + id)) id++;
  const env = { ...process.env, DISPLAY: ':' + id, XAUTHORITY: tmp + '/auth', WEB_TEST_RUNTIME: tmp,
    PULSE_SERVER: 'unix:' + tmp + '/no-pulse', PIPEWIRE_RUNTIME_DIR: tmp,
    DBUS_SESSION_BUS_ADDRESS: 'unix:path=' + tmp + '/absent' };
  delete env.WAYLAND_DISPLAY;
  writeFileSync(env.XAUTHORITY, '');
  execFileSync('xauth', ['add', env.DISPLAY, '.', randomBytes(16).toString('hex')], {env});
  const x = spawn('Xvfb', [env.DISPLAY, '-auth', env.XAUTHORITY, '-nolisten', 'tcp', '-screen', '0', '1280x720x24'], {env, stdio: 'ignore'});
  try {
    for (let i=0; i<60; i++) {
      try { execFileSync('xdpyinfo', [], {env,stdio:'ignore'}); break; } catch { await sleep(100); }
    }
    execFileSync('xdpyinfo', [], {env,stdio:'ignore'});
    for (const name of process.argv.length > 2 ? process.argv.slice(2) : ['chromium']) {
      const browser = await pw[name].launch({
        executablePath: process.env['WEB_' + name.toUpperCase()],
        env: { ...env, XDG_RUNTIME_DIR: tmp },
      });
      try {
        for (const mode of (process.env.WEB_MODES || 'viewer-ws viewer websocket wasm udp').split(' '))
          await trial(browser, env, mode);
      } finally { await browser.close(); }
    }
  } finally {
    await stop(x);
    rmSync(tmp, {recursive:true,force:true});
  }
}
main().catch(e => { console.error(e.message.split('\n')[0]); process.exitCode = 1; });
