// SPDX-License-Identifier: Apache-2.0
// Same Playwright setup as atomic.cjs. All clipboard calls use in-page
// fakes. No keyboard shortcuts, personal clipboards or servers are used.
const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const playwright = require('playwright-core');

async function exercise() {
  const check = (v, msg) => { if (!v) throw new Error(msg); };
  const { createClipboard } = await import('/clipboard.js');
  const types = ['text/plain', 'text/html', 'image/png'];
  const text = 'Zażółć 😀\nsecond line';
  const html = '<b onclick="alert(1)">bold</b><script>window.bad = true</script>' +
    '<iframe src="/secret"></iframe><img src="/secret"><svg><script>x</script></svg>' +
    '<a href="javascript:alert(1)">safe</a><em> &lt;ok&gt;</em>';
  const clean = '<b>bold</b>safe<em> &lt;ok&gt;</em>';
  const png = Uint8Array.from(atob('iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mNk+A8AAQUBAScY42YAAAAASUVORK5CYII='), c => c.charCodeAt(0));
  const encoder = new TextEncoder();
  function bundle(...values) {
    const parts = values.map(part => typeof part === 'string' ? encoder.encode(part) : part);
    const bytes = new Uint8Array(12 + parts.reduce((n, p) => n + p.length, 0));
    let pos = 12;
    parts.forEach((part, i) => {
      new DataView(bytes.buffer).setUint32(i * 4, part.length, true);
      bytes.set(part, pos);
      pos += part.length;
    });
    return bytes;
  }

  let reads = 0, writes = 0, result, state, stats, packets = [];
  const api = {
    async read() {
      reads++;
      return [{ types, getType: async type => new Blob([[text, html, png][types.indexOf(type)]], { type }) }];
    },
    async write([item]) {
      writes++;
      const parts = await Promise.all(types.map(type => item.values[type]));
      result = await Promise.all(parts.map(async b => b?.type === 'image/png' ?
        new Uint8Array(await b.arrayBuffer()) : b?.text()));
    }
  };
  Object.defineProperty(navigator, 'clipboard', { value: api });
  Object.defineProperty(window, 'ClipboardItem', { value: class {
    constructor(values) { this.values = values; }
  } });
  const clip = createClipboard({
    send(op, id, bytes) { packets.push({ op, id, bytes }); return true; },
    state(name, code) { state = code; }, stats(data) { stats = data; }
  });
  const offer = (generation, mask) => clip.receive(32, generation, new Uint8Array([mask]));
  const last = () => packets[packets.length - 1];
  const equal = (a, b) => a.length === b.length && a.every((v, i) => v === b[i]);
  offer(1, 0);
  await clip.fromDesktop();
  check(!reads && !writes && !packets.length, 'reading without an offer');
  await clip.toDesktop();
  check(last().op === 33 && equal(last().bytes, bundle(text, clean, png)), 'sanitized upload');
  clip.receive(36, last().id, new Uint8Array());
  check(stats.clipboard_sent === 1 && reads === 1 && !window.bad, 'acknowledged upload');

  offer(2, 7);
  check(!writes, 'automatic clipboard write');
  const copy = clip.fromDesktop();
  check(writes === 1 && last().op === 34 && equal(last().bytes, [2, 0, 0, 0, 7]), 'write in gesture');
  clip.receive(35, last().id, bundle(text, html, png));
  await copy;
  check(result[0] === text && result[1] === clean && equal(png, result[2]), 'sanitized download');
  check(stats.clipboard_received === 1 && !window.bad, 'completed clipboard write');

  const old = result;
  const stale = clip.fromDesktop();
  const staleId = last().id;
  offer(3, 1);
  clip.receive(35, staleId, bundle('stale'));
  await stale;
  check(result === old, 'stale reply replaced current clipboard');
  const hidden = clip.fromDesktop();
  const hiddenId = last().id;
  clip.stop();
  check(last().op === 37 && !last().id, 'hide cancels transfers');
  clip.receive(35, hiddenId, bundle('hidden'));
  await hidden;
  check(result === old, 'write after hide');
  const malformed = clip.fromDesktop();
  clip.receive(35, last().id, new Uint8Array([3, 2, 1]));
  await malformed;
  check(result === old && state === 'blocked', 'malformed data accepted');

  api.read = async () => [{ types: ['image/png'], getType: async () => new Blob(['invalid PNG']) }];
  const before = packets.length;
  await clip.toDesktop();
  check(state === 'blocked' && packets.length === before, 'invalid PNG sent');
  api.read = async () => [{ types: ['text/plain'], getType: async () => new Blob(['z'.repeat(65537)]) }];
  await clip.toDesktop();
  check(state === 'blocked' && packets.length === before, 'oversize text sent');

  api.read = async () => { throw new Error('denied'); };
  await clip.toDesktop();
  const panel = () => document.querySelector('dialog[open]');
  check(panel() && !panel().querySelector('textarea').readOnly, 'missing manual paste field');
  panel().querySelector('textarea').value = text;
  check(packets.length === before, 'manual paste auto-sent');
  panel().querySelector('button:last-child').click();
  check(!panel() && last().op === 33 && equal(last().bytes, bundle(text)), 'manual paste');
  clip.receive(36, last().id, new Uint8Array());
  api.write = async () => { throw new Error('denied'); };
  offer(4, 1);
  const denied = clip.fromDesktop();
  clip.receive(35, last().id, bundle(text));
  await denied;
  const field = panel().querySelector('textarea');
  check(field.readOnly && field.value === text, 'manual selection unavailable');
  clip.close();
  check(!panel() && !field.value, 'stale manual clipboard');
}

async function main() {
  for (const name of process.argv.length > 2 ? process.argv.slice(2) : ['chromium']) {
    const browser = await playwright[name].launch({ executablePath: process.env['WEB_' + name.toUpperCase()] });
    try {
      const page = await browser.newPage();
      const errors = [];
      page.on('pageerror', err => errors.push(err.message));
      await page.route('**/*', route => {
        const path = new URL(route.request().url()).pathname;
        if (path === '/') return route.fulfill({ contentType: 'text/html', body: '<body></body>' });
        if (path === '/clipboard.js') return route.fulfill({
          contentType: 'text/javascript', body: readFileSync(join(__dirname, '../static/clipboard.js'))
        });
        errors.push('External HTML resource requested');
        return route.abort();
      });
      await page.goto('http://127.0.0.1/');
      await page.evaluate(exercise);
      await page.evaluate(() => new Promise(resolve => requestAnimationFrame(() => setTimeout(resolve, 0))));
      assert.deepEqual(errors, []);
      console.log(name, 'passed clipboard gestures, rich data, cancellation, limits and manual fallback');
    } finally {
      await browser.close();
    }
  }
}
main().catch(error => { console.error(error); process.exitCode = 1; });
