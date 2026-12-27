// SPDX-License-Identifier: Apache-2.0
// Same Playwright setup as atomic.cjs. All assets stay in this test page.
// NODE_PATH="$deps/node_modules" node client/Web/bench/keys.cjs chromium webkit
const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const playwright = require('playwright-core');
const asset = name => readFileSync(join(__dirname, '../static', name), 'utf8');

async function check(browser, touch) {
  const page = await browser.newPage({
    viewport: { width: 1024, height: 768 }, hasTouch: touch, isMobile: touch
  });
  try {
    await page.setContent(`<meta name="viewport" content="width=device-width,initial-scale=1">
      <style>${asset('style.css')}\n${asset('keys.css')}</style>
      <input id="field" inputmode="none"><div id="keys"></div>`);
    await page.addScriptTag({ content: asset('keys.js').replace('export function', 'function') });
    await page.evaluate(() => {
      const keys = document.getElementById('keys');
      window.sent = [];
      window.reset = createKeys(keys, (...args) => window.sent.push(args), () => { keys.hidden = true; });
      document.getElementById('field').focus();
    });
    const button = code => page.locator('[data-code="' + code + '"]:visible');
    const tap = code => touch ? button(code).tap() : button(code).click();
    const drain = () => page.evaluate(() => window.sent.splice(0));
    for (const [width, height] of [[1024, 768], [390, 844], [844, 390]]) {
      await page.setViewportSize({ width, height });
      const layout = await page.evaluate(() => {
        const buttons = Array.from(document.querySelectorAll('#keys button')).filter(b => b.offsetWidth);
        return {
          unique: new Set(buttons.map(b => b.dataset.code)).size === buttons.length,
          count: buttons.length,
          fits: buttons.every(b => {
            const r = b.getBoundingClientRect();
            return r.left >= 0 && r.right <= innerWidth && r.bottom <= innerHeight && r.width >= 24;
          })
        };
      });
      assert(layout.unique && layout.fits && layout.count >= 60, JSON.stringify(layout));
      await tap('ControlLeft');
      await tap('ShiftLeft');
      assert.equal(await button('BracketLeft').textContent(), '{');
      await tap('KeyC');
      assert.equal(await button('BracketLeft').textContent(), '[');
      await tap('BracketLeft');
      await tap('AltLeft');
      await tap('AltLeft');
      await tap('Enter');
      assert.deepEqual(await drain(), [
        ['KeyC', ['ControlLeft', 'ShiftLeft']], ['BracketLeft', []], ['Enter', []]
      ]);
      assert.equal(await page.evaluate(() => document.activeElement.id), 'field');
    }
    await tap('ControlLeft');
    await page.evaluate(() => window.reset());
    await tap('ArrowLeft');
    await tap('ShiftLeft');
    await tap('Close');
    assert.deepEqual(await drain(), [['ArrowLeft', []]]);
    assert(await page.locator('#keys').isHidden());
    assert.equal(await button('ShiftLeft').count(), 0);
    assert.equal(await page.locator('[aria-pressed=true]').count(), 0);
  } finally { await page.close(); }
}

async function main() {
  const names = process.argv.slice(2);
  for (const name of names.length ? names : ['chromium']) {
    const browser = await playwright[name].launch({ executablePath: process.env['WEB_' + name.toUpperCase()] });
    try {
      await check(browser, false);
      await check(browser, true);
      console.log(name + ' passed pointer and touch keyboard chords, layout and focus');
    } finally { await browser.close(); }
  }
}
main().catch(error => { console.error(error); process.exitCode = 1; });
