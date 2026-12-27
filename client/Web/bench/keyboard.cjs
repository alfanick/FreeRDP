// SPDX-License-Identifier: Apache-2.0
// Node.js 20+ and Playwright. Use the dependency setup in atomic.cjs, then
// NODE_PATH="$deps/node_modules" node client/Web/bench/keyboard.cjs chromium webkit
// No desktop or relay is contacted. Assert the real viewer's outgoing bytes
// on a synthetic page, including a touch-capable browser with a hardware keyboard.

const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const playwright = require('playwright-core');

const origin = 'http://127.0.0.1/';
const asset = name => readFileSync(join(__dirname, '../static', name), 'utf8');
const html = asset('index.html').replace(/<script[^>]*><\/script>/g, '');
const stroke = (code, prefix = 0) => [[2, prefix, code], [2, prefix | 0x8000, code]];
const text = value => value.split('').flatMap(unit =>
  [[3, 0, unit.charCodeAt(0)], [3, 0x8000, unit.charCodeAt(0)]]);

async function setup() {
  const { Viewer } = await import('/viewer.js');
  const { enableInput } = await import('/input.js');
  const byId = id => document.getElementById(id);
  document.body.dataset.state = 'connected';
  byId('controls').hidden = false;
  byId('toggle').onclick = () => { byId('tools').hidden = !byId('tools').hidden; };
  const messages = [];
  const viewer = new Viewer({
    context: byId('screen').getContext('2d'),
    webSend(udp, bytes) {
      const packet = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
      if (udp || bytes.length !== 8) throw new Error('Invalid viewer input packet');
      const type = packet.getUint16(0, true);
      if (type === 2 || type === 3) messages.push([type, packet.getUint16(2, true), packet.getUint16(4, true)]);
    }
  });
  window.drain = () => messages.splice(0);
  enableInput(viewer, byId('screen'), byId('typing'), byId('keyboard'), () => {
    byId('tools').hidden = true;
  });
}

async function check(browser, touch) {
  const page = await browser.newPage({
    viewport: { width: 1024, height: 768 }, hasTouch: touch, isMobile: touch
  });
  try {
    await page.route('**/*', route => {
      switch (route.request().url()) {
        case origin: return route.fulfill({ contentType: 'text/html', body: html });
        case origin + 'style.css': return route.fulfill({ contentType: 'text/css', body: asset('style.css') });
        case origin + 'input.js': return route.fulfill({ contentType: 'text/javascript', body: asset('input.js') });
        case origin + 'viewer.js': return route.fulfill({ contentType: 'text/javascript', body: asset('viewer.js') });
        case origin + 'color.js': return route.fulfill({ contentType: 'text/javascript', body: asset('color.js') });
        default: return route.abort();
      }
    });
    await page.goto(origin);
    await page.evaluate(setup);
    const activate = selector => touch ? page.tap(selector) : page.click(selector);
    const drain = () => page.evaluate(() => window.drain());
    const focus = () => page.evaluate(() => [document.activeElement.id, document.getElementById('typing').inputMode]);
    await activate('#screen');
    assert.deepEqual(await focus(), [touch ? 'typing' : 'screen', 'none']);
    await page.keyboard.press('a');
    await page.keyboard.press('Control+c');
    await page.keyboard.press('ArrowLeft');
    assert.deepEqual(await drain(), [
      ...stroke(0x1e), [2, 0, 0x1d], ...stroke(0x2e), [2, 0x8000, 0x1d], ...stroke(0x4b, 0x100)
    ]);

    // Missing physical code and document-targeted events from an external keyboard.
    await page.evaluate(() => {
      for (const key of ['q', 'Enter', 'ArrowRight']) {
        for (const name of ['keydown', 'keyup'])
          document.body.dispatchEvent(new KeyboardEvent(name, { key, bubbles: true, cancelable: true }));
      }
    });
    assert.deepEqual(await drain(), [...stroke(0x10), ...stroke(0x1c), ...stroke(0x4d, 0x100)]);
    await page.keyboard.down('Shift');
    await page.evaluate(() => document.getElementById('toggle').focus());
    await page.keyboard.up('Shift');
    await page.keyboard.press('x'); // The toolbar owns focus.
    assert.deepEqual(await drain(), stroke(0x2a));

    await activate('#toggle');
    await activate('#keyboard');
    assert.deepEqual(await focus(), ['typing', 'text']);
    await page.keyboard.insertText('ż😀');
    await page.keyboard.press('Backspace');
    assert.deepEqual(await drain(), [...text('ż😀'), ...stroke(0x0e)]);

    await page.evaluate(() => {
      const field = document.getElementById('typing');
      function input(type, inputType, data, cancelable = false) {
        field.dispatchEvent(new InputEvent(type, { inputType, data, bubbles: true, cancelable }));
      }
      function key(type) {
        field.dispatchEvent(new KeyboardEvent(type, { key: 'k', code: 'KeyK', bubbles: true, cancelable: true }));
      }
      key('keydown');
      input('beforeinput', 'insertText', 'k', true);
      input('input', 'insertText', 'k');
      key('keyup');
      input('beforeinput', 'insertText', 's', true);
      input('beforeinput', 'insertText', 's', true);
      input('beforeinput', 'insertLineBreak', null, true);
      input('input', 'insertLineBreak', null);
      input('beforeinput', 'deleteContentBackward', null);
      input('input', 'deleteContentBackward', null);
      field.value += 'ó';
      input('input', 'insertText', null);
      field.dispatchEvent(new CompositionEvent('compositionstart'));
      input('input', 'insertCompositionText', 'u');
      field.dispatchEvent(new CompositionEvent('compositionend', { data: 'ü' }));
      input('beforeinput', 'insertFromComposition', 'ü', true);
      input('input', 'insertFromComposition', 'ü');
    });
    assert.deepEqual(await drain(), [
      ...stroke(0x25), ...text('ss'), ...stroke(0x1c), ...stroke(0x0e), ...text('óü')
    ]);
    await page.evaluate(() => {
      document.body.dataset.state = 'disconnected';
      document.body.dispatchEvent(new KeyboardEvent('keydown', { key: 'q', bubbles: true }));
    });
    assert.deepEqual(await drain(), []);
  } finally { await page.close(); }
}

async function main() {
  const names = process.argv.slice(2);
  for (const name of names.length ? names : ['chromium']) {
    assert(['chromium', 'webkit'].includes(name));
    const browser = await playwright[name].launch({ executablePath: process.env['WEB_' + name.toUpperCase()] });
    try {
      await check(browser, false);
      await check(browser, true);
      console.log(name + ' passed desktop and touch keyboard injection');
    } finally { await browser.close(); }
  }
}
main().catch(error => { console.error(error); process.exitCode = 1; });
