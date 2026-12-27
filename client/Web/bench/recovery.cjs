// SPDX-License-Identifier: Apache-2.0
// Exercise the page and transport with a fake worker and no real desktop.
// Use the Playwright environment from atomic.cjs.
const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const playwright = require('playwright-core');

async function check(browser) {
  const page = await browser.newPage();
  let visits = 0;
  const codes = [], failures = [];
  page.on('pageerror', e => failures.push(e.message));
  await page.addInitScript(() => {
    // A missing URLSearchParams.size used to discard the codec and mode.
    delete URLSearchParams.prototype.size;
    Object.defineProperty(window, 'crossOriginIsolated', { value: true });
    if (!window.SharedArrayBuffer) window.SharedArrayBuffer = ArrayBuffer;
    window.WebSocket = class extends EventTarget {
      static OPEN = 1;
      readyState = 1;
      send() {}
      close() {}
    };
    window.RTCPeerConnection = undefined;
  });
  await page.route('**/*', route => {
    const req = route.request(), path = new URL(req.url()).pathname;
    if (path === '/api/offer') return route.fulfill({ json: { session: 'example' } });
    if (path === '/api/diagnostic') {
      assert.equal(req.headers()['x-rdp-session'], 'example');
      codes.push(req.postData());
      return route.fulfill({ status: 204 });
    }
    if (path === '/api/close') return route.fulfill({ status: 204 });
    if (path === '/api/stats') return route.fulfill({ json: {} });
    if (path === '/freerdp.wasm') return route.fulfill({ body: Buffer.from([0,97,115,109,1,0,0,0]) });
    if (path === '/freerdp.js') return route.fulfill({ contentType: 'text/javascript',
      body: `window.createFreeRDP = ui => ({
        _malloc: () => 1024, _free() {}, _web_stop() {}, _web_eof() {},
        ccall() {
          setTimeout(() => ui.webDecoderError('hvc1', 'decoder-copy'), 10);
          return 1;
        }
      });` });
    if (path === '/') visits++;
    if (visits > 2 || !/^\/(?:[\w-]+\.(?:js|css))?$/.test(path)) return route.abort();
    return route.fulfill({
      contentType: path === '/' ? 'text/html' : path.endsWith('.css') ? 'text/css' : 'text/javascript',
      body: readFileSync(join(__dirname, '../static', path === '/' ? 'index.html' : path))
    });
  });
  try {
    await page.goto('http://127.0.0.1/?mode=udp&tiles=off#synthetic');
    await page.waitForSelector('#fallback:visible', { timeout: 5000 });
    const link = page.locator('body[data-state=error] #message a.project');
    assert(await link.isVisible());
    assert.equal(await link.getAttribute('href'), 'https://alfanick.github.io/FreeRDP/');
    assert.equal(await page.textContent('#fallback'), 'Use lightweight viewer');
    assert.equal(await page.evaluate(() => location.hash), '');
    await page.waitForTimeout(200);
    assert.deepEqual(codes, ['decoder-copy']);
    assert.equal(visits, 1);
    await page.click('#fallback');
    await page.waitForURL('**/*mode=viewer-ws*');
    await page.waitForFunction(() => window.consoleRDPStats?.viewer && !location.hash);
    assert.equal(visits, 2);
    assert.equal(new URL(page.url()).searchParams.get('tiles'), 'off');
    assert.deepEqual(failures, []);
  } finally { await page.close(); }
}

(async () => {
  const names = process.argv.slice(2);
  for (const name of names.length ? names : ['chromium']) {
    const browser = await playwright[name].launch({ executablePath: process.env['WEB_' + name.toUpperCase()] });
    try {
      await check(browser);
      console.log(name + ' passed decoder failure, diagnostic and user-controlled fallback');
    } finally { await browser.close(); }
  }
})().catch(error => { console.error(error); process.exitCode = 1; });
