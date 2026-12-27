// SPDX-License-Identifier: Apache-2.0
// Node.js 20+ and Playwright. Use the dependency setup in atomic.cjs, then
// NODE_PATH="$deps/node_modules" node client/Web/bench/keyboard.cjs chromium webkit firefox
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
  window.buttons = [];
  window.wheels = [];
  window.clickTargets = [];
  byId('surface').addEventListener('click', event => { if (event.isTrusted) window.clickTargets.push(event.target.id); });
  const viewer = new Viewer({
    context: byId('screen').getContext('2d'),
    webSend(udp, bytes) {
      const packet = new DataView(bytes.buffer, bytes.byteOffset, bytes.length);
      if (udp || bytes.length !== 8) throw new Error('Invalid viewer input packet');
      const type = packet.getUint16(0, true);
      if (type === 1 && (packet.getUint16(2, true) & 0x1000)) window.buttons.push(packet.getUint16(2, true));
      if (type === 1 && (packet.getUint16(2, true) & 0x0600)) window.wheels.push(packet.getUint16(2, true));
      if (type === 2 || type === 3) messages.push([type, packet.getUint16(2, true), packet.getUint16(4, true)]);
    }
  });
  window.drain = () => messages.splice(0);
  window.counts = { events: 0, sent: 0 };
  enableInput(viewer, byId('screen'), byId('typing'), byId('keyboard'), () => {
    byId('tools').hidden = true;
  }, window.counts);
}

async function check(browser, touch, ipad) {
  const engine = browser.browserType().name();
  const page = await browser.newPage({
    viewport: { width: 1024, height: 768 }, hasTouch: touch,
    // Firefox has no mobile emulation. Playwright can deliver native
    // WebKit wheel events only in desktop mode, even with a touch screen.
    isMobile: touch && engine !== 'firefox' && !(engine === 'webkit' && ipad === 'drag')
  });
  try {
    await page.route('**/*', route => {
      switch (route.request().url()) {
        case origin: return route.fulfill({ contentType: 'text/html', body: html });
        case origin + 'style.css': return route.fulfill({ contentType: 'text/css', body: asset('style.css') });
        case origin + 'keys.css': return route.fulfill({ contentType: 'text/css', body: asset('keys.css') });
        case origin + 'keys.js': return route.fulfill({ contentType: 'text/javascript', body: asset('keys.js') });
        case origin + 'input.js': return route.fulfill({ contentType: 'text/javascript', body: asset('input.js') });
        case origin + 'viewer.js': return route.fulfill({ contentType: 'text/javascript', body: asset('viewer.js') });
        case origin + 'color.js': return route.fulfill({ contentType: 'text/javascript', body: asset('color.js') });
        default: return route.abort();
      }
    });
    await page.goto(origin);
    await page.evaluate(profile => {
      if (profile) {
        // iPadOS can identify the same device as either a tablet or a Mac.
        Object.defineProperties(navigator, {
          platform: { value: profile === 'trackpad' ? 'MacIntel' : 'iPad' },
          maxTouchPoints: { value: 5 },
          userAgent: { value: profile === 'trackpad' ? 'Macintosh AppleWebKit' : 'iPad AppleWebKit FxiOS' }
        });
      }
      window.handoffs = [];
      document.addEventListener('focusin', ({ target }) => {
        if (target.matches('textarea')) window.handoffs.push([
          target.id, target.inputMode, document.querySelector('#key-panel').classList.contains('open')
        ]);
      });
    }, ipad);
    await page.evaluate(setup);
    const activate = selector => touch ? page.tap(selector) : page.click(selector);
    const drain = () => page.evaluate(() => window.drain());
    const focus = () => page.evaluate(() => document.activeElement.id);
    // Touch-capable tablets can already have a physical keyboard attached.
    // A hidden editable target should never receive those initial keys.
    assert.equal(await focus(), 'screen');
    assert.equal(await page.isVisible('#typing'), false);
    if (ipad) {
      const tap = async () => {
        if (ipad === 'touch') return page.tap('#screen');
        await page.mouse.move(496, 380);
        await page.mouse.click(496, 380);
      };
      await page.evaluate(() => document.querySelector('#screen').click());
      if (ipad === 'working') {
        // Safari already delivering keys after hover must keep the canvas.
        await page.mouse.move(496, 380);
        assert.equal(await page.isVisible('#typing'), true);
        await page.keyboard.down('Shift');
        assert.equal(await page.isVisible('#typing'), false);
        await tap();
        await page.keyboard.up('Shift');
        await tap();
        assert.deepEqual(await drain(), stroke(0x2a));
        assert.deepEqual(await page.evaluate(() => window.handoffs), []);
        return;
      }
      if (ipad === 'switch') {
        // Touch can take over a previously hovered field before the first click.
        await page.mouse.move(496, 380);
        assert.equal(await page.isVisible('#typing'), true);
        await page.touchscreen.tap(496, 380);
        assert.equal(await focus(), 'screen');
        assert.deepEqual(await page.evaluate(() => window.handoffs), []);
        assert.deepEqual(await page.evaluate(() => window.buttons), [0x9000, 0x1000]);
        // A trackpad can resume inside the desktop without a new pointerover.
        await page.mouse.move(500, 385);
        assert.equal(await page.isVisible('#typing'), true);
        await page.mouse.click(500, 385);
        assert.equal(await focus(), 'typing');
        await page.touchscreen.tap(496, 380);
        await page.mouse.move(500, 386);
        assert.equal(await focus(), 'screen');
        assert.equal(await page.isVisible('#typing'), false);
        assert.deepEqual(await page.evaluate(() => window.buttons), [0x9000, 0x1000, 0x9000, 0x1000, 0x9000, 0x1000]);
        return;
      }
      if (ipad === 'drag') {
        const wheel = async () => {
          await page.mouse.wheel(10, -20);
          await page.waitForFunction(() => window.wheels.length >= 2, null, { timeout: 2500 });
          assert.deepEqual(await page.evaluate(() => window.wheels.splice(0)), [0x0200 | 24, 0x0400 | 12]);
        };
        await page.mouse.move(496, 380);
        await wheel();
        assert.equal(await focus(), 'screen');
        await page.mouse.down();
        await page.mouse.move(760, 420, { steps: 5 }); // Outside the 300 × 150 canvas.
        assert.deepEqual(await page.evaluate(() => window.buttons), [0x9000]);
        await page.mouse.up();
        assert.deepEqual(await page.evaluate(() => window.buttons), [0x9000, 0x1000]);
        assert.equal(await focus(), 'typing');
        await page.mouse.move(496, 380);
        await wheel();
        assert.equal(await focus(), 'typing');
        return;
      }
      assert.deepEqual(await page.evaluate(() => window.handoffs), []);
      await tap();
      if (ipad === 'touch') {
        assert.equal(await focus(), 'screen');
        assert.deepEqual(await page.evaluate(() => window.handoffs), []);
        return;
      }
      const handoff = [['typing', 'text', false]];
      assert.deepEqual(await page.evaluate(() => window.handoffs), handoff);
      assert.equal(await page.locator('textarea').count(), 1);
      assert.equal(await page.evaluate(() => document.querySelector('#typing').offsetWidth > 0), true);
      assert.deepEqual(await page.evaluate(() => window.clickTargets), ['typing']);
      assert.deepEqual(await page.evaluate(() => window.buttons), [0x9000, 0x1000]);
      assert.equal(await page.evaluate(() => document.getElementById('typing').parentElement.id), 'surface');
      if (ipad === 'interrupted') {
        await page.evaluate(() => document.getElementById('toggle').focus());
        await page.waitForTimeout(400);
        assert.equal(await focus(), 'toggle');
        assert.equal(await page.isVisible('#typing'), false);
        return;
      }
      assert.equal(await focus(), 'typing');
      if (ipad === 'firefox') {
        await page.keyboard.down('Control');
        await page.keyboard.press('c');
        await page.waitForTimeout(400);
        assert.equal(await focus(), 'typing');
        await page.keyboard.up('Control');
        assert.deepEqual(await drain(), [[2, 0, 0x1d], ...stroke(0x2e), [2, 0x8000, 0x1d]]);
      } else {
        await page.keyboard.press('a');
        assert.deepEqual(await drain(), stroke(0x1e));
      }
      assert.equal(await focus(), 'screen');
      assert.equal(await page.isVisible('#typing'), false);
      await page.keyboard.press('f');
      await tap();
      assert.equal(await focus(), 'screen');
      await page.keyboard.press('Backspace');
      assert.deepEqual(await drain(), [...stroke(0x21), ...stroke(0x0e)]);
      assert.deepEqual(await page.evaluate(() => window.handoffs), handoff);
      await page.click('#toggle');
      await page.click('#keyboard');
      assert.equal(await focus(), 'typing');
      assert.equal(await page.evaluate(() => document.getElementById('typing').parentElement.id), 'key-panel');
      await page.keyboard.press('x');
      assert.equal(await focus(), 'typing');
      assert.deepEqual(await drain(), stroke(0x2d));
      await page.click('#hide-keys');
      assert.equal(await focus(), 'screen');
      return;
    }
    await page.keyboard.press('f');
    assert.deepEqual(await drain(), stroke(0x21));
    await activate('#screen');
    assert.equal(await focus(), 'screen');
    assert.deepEqual(await page.evaluate(() => window.handoffs), []);
    await page.keyboard.press('a');
    await page.keyboard.press('Control+c');
    await page.keyboard.press('ArrowLeft');
    assert.deepEqual(await drain(), [
      ...stroke(0x1e), [2, 0, 0x1d], ...stroke(0x2e), [2, 0x8000, 0x1d], ...stroke(0x4b, 0x100)
    ]);

    // Missing physical code and document-targeted events from an external keyboard.
    await page.evaluate(() => {
      for (const [target, key] of [[document.body, 'q'], [document, 'Enter'],
        [document.getElementById('viewport'), 'ArrowRight'], [document.getElementById('surface'), 'ArrowLeft']]) {
        for (const name of ['keydown', 'keyup'])
          target.dispatchEvent(new KeyboardEvent(name, { key, bubbles: true, cancelable: true }));
      }
    });
    assert.deepEqual(await drain(), [...stroke(0x10), ...stroke(0x1c), ...stroke(0x4d, 0x100), ...stroke(0x4b, 0x100)]);
    await page.keyboard.down('Shift');
    await page.evaluate(() => document.getElementById('toggle').focus());
    await page.keyboard.up('Shift');
    await page.keyboard.press('x'); // The toolbar owns focus.
    assert.deepEqual(await drain(), stroke(0x2a));

    await activate('#toggle');
    await activate('#keyboard');
    assert.equal(await focus(), 'typing');
    assert.equal(await page.getAttribute('#typing', 'inputmode'), 'text');
    await activate('#screen');
    assert.equal(await focus(), 'typing');
    await activate('#typing');
    assert.equal(await focus(), 'typing');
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
    const old = await page.evaluate(() => ({ ...window.counts }));
    await page.evaluate(() => {
      const field = document.getElementById('typing');
      const processed = (code, key, edit, isComposing = false) => {
        for (const name of ['keydown', 'keyup']) {
          const event = new KeyboardEvent(name, { code, key, isComposing, bubbles: true, cancelable: true });
          Object.defineProperty(event, 'keyCode', { value: 229 });
          field.dispatchEvent(event);
          if (edit && name === 'keydown') {
            for (const kind of ['beforeinput', 'input'])
              field.dispatchEvent(new InputEvent(kind, { inputType: 'insertText', data: edit, cancelable: true }));
          }
        }
      };
      processed('KeyA', 'Process'); // Physical code, no edit follows.
      processed('KeyB', 'Process', 'b');
      processed('KeyC', 'c', 'c');
      processed('ArrowLeft', 'Unidentified');
      processed('', 'Process', 'ó');
      processed('KeyD', 'Process', null, true);
      processed('Quote', 'Dead');
    });
    assert.deepEqual(await drain(), [
      ...stroke(0x1e), ...stroke(0x30), ...stroke(0x2e), ...stroke(0x4b, 0x100), ...text('ó')
    ]);
    await activate('#keys [data-code=ControlLeft]');
    await activate('#keys [data-code=KeyC]');
    await activate('#keys [data-code=KeyA]');
    assert.deepEqual(await drain(), [[2, 0, 0x1d], ...stroke(0x2e), [2, 0x8000, 0x1d], ...stroke(0x1e)]);
    const totals = await page.evaluate(() => window.counts);
    assert.equal(totals.sent - old.sent, 8);
    assert.equal(totals.events - old.events, 10);
    await activate('#typing');
    await page.evaluate(() => {
      const field = document.getElementById('typing');
      function press(charCode) {
        const e = new KeyboardEvent('keypress', { bubbles: true, cancelable: true });
        Object.defineProperty(e, 'charCode', { value: charCode });
        field.dispatchEvent(e);
      }
      function edit(name, data) {
        field.dispatchEvent(new InputEvent(name, { data, inputType: 'insertText', cancelable: true }));
      }
      press(97);
      edit('textInput', 'a');
      edit('input', 'a');
      edit('textInput', 'ę');
      edit('beforeinput', 'ę');
      edit('input', 'ę');
      field.dispatchEvent(new KeyboardEvent('keydown', { key: 'z', code: 'KeyZ', bubbles: true }));
      press(122);
      field.dispatchEvent(new KeyboardEvent('keyup', { key: 'z', code: 'KeyZ', bubbles: true }));
    });
    assert.deepEqual(await drain(), [...stroke(0x1e), ...text('ę'), ...stroke(0x2c)]);
    await activate('#hide-keys');
    assert.equal(await focus(), 'screen');
    assert.equal(await page.isVisible('#typing'), false);
    assert.equal(await page.isVisible('#keys'), false);
    await page.keyboard.press('x');
    assert.deepEqual(await drain(), stroke(0x2d));
    await activate('#screen');
    assert.equal(await focus(), 'screen');
    await page.keyboard.press('a');
    assert.deepEqual(await drain(), stroke(0x1e));
    if (touch) {
      await page.click('#screen'); // A trackpad on a touch device.
      assert.equal(await focus(), 'screen');
      await page.keyboard.press('y');
      assert.deepEqual(await drain(), stroke(0x15));
    }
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
    assert(['chromium', 'webkit', 'firefox'].includes(name));
    const browser = await playwright[name].launch({ executablePath: process.env['WEB_' + name.toUpperCase()] });
    try {
      await check(browser, false);
      await check(browser, true);
      await check(browser, true, 'touch');
      await check(browser, true, 'trackpad');
      await check(browser, true, 'firefox');
      await check(browser, true, 'interrupted');
      await check(browser, true, 'working');
      await check(browser, true, 'drag');
      await check(browser, true, 'switch');
      console.log(name + ' passed desktop, touch and iPad keyboard handoff checks');
    } finally { await browser.close(); }
  }
}
main().catch(error => { console.error(error); process.exitCode = 1; });
