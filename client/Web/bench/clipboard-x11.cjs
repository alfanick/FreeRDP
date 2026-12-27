// SPDX-License-Identifier: Apache-2.0
// Invoked only by clipboard-x11.py. Chromium uses its real clipboard on a
// second synthetic X display. Other engines use in-memory clipboard fixtures.
// The temporary loopback token is never logged or put in argv.
const { execFileSync, spawn } = require('node:child_process');
const fs = require('node:fs');
const assert = require('node:assert/strict');
const playwright = require('playwright-core');

async function setup(real) {
  const canvas = document.createElement('canvas');
  canvas.width = 384;
  canvas.height = 300;
  const ctx = canvas.getContext('2d');
  const frame = ctx.createImageData(384, 300);
  let seed = 42;
  for (let i = 0; i < frame.data.length; i++) {
    seed = (Math.imul(seed, 1664525) + 1013904223) >>> 0;
    frame.data[i] = i % 4 === 3 ? 255 : seed >>> 24;
  }
  ctx.putImageData(frame, 0, 0);
  window.png = canvas.toDataURL().split(',')[1];
  window.pixels = async base64 => {
    const blob = new Blob([Uint8Array.from(atob(base64), c => c.charCodeAt(0))], { type: 'image/png' });
    const image = await createImageBitmap(blob);
    ctx.drawImage(image, 0, 0);
    image.close();
    return ctx.getImageData(0, 0, 384, 300).data.every((n, i) => n === frame.data[i]);
  };
  const contents = {
    'text/plain': 'Hello 🌍\nMünchen 你好',
    'text/html': '<b style="color:red">Rich</b> <i>text</i>',
    'image/png': Uint8Array.from(atob(window.png), c => c.charCodeAt(0))
  };
  window.writes = 0;
  if (real) {
    const item = Object.fromEntries(Object.entries(contents).map(([type, data]) => [type, new Blob([data], { type })]));
    await navigator.clipboard.write([new ClipboardItem(item)]);
    return;
  }
  Object.defineProperty(window, 'ClipboardItem', { value: class {
    constructor(values) { this.values = values; }
  } });
  Object.defineProperty(navigator, 'clipboard', { value: {
    async read() {
      return [{ types: Object.keys(contents),
        getType: async type => new Blob([contents[type]], { type }) }];
    },
    async write([item]) {
      const [blob] = await Promise.all(Object.values(item.values));
      if (blob.type === 'image/png') {
        const bytes = new Uint8Array(await blob.arrayBuffer());
        const image = await createImageBitmap(blob);
        ctx.drawImage(image, 0, 0);
        image.close();
        window.result = bytes.length > 65536 &&
          ctx.getImageData(0, 0, 384, 300).data.every((n, i) => n === frame.data[i]);
      } else window.result = await blob.text();
      window.writes++;
    }
  } });
}

async function main() {
  const url = fs.readFileSync(0, 'utf8').trim();
  assert(process.env.CLIP_PARENT_NET && process.env.CLIP_PARENT_NET !== fs.readlinkSync('/proc/self/ns/net'));
  assert(/^:\d{3,4}$/.test(process.env.DISPLAY) && url.startsWith('http://127.0.0.1:'));
  const name = process.argv[2];
  const real = name === 'chromium';
  if (real) assert(process.env.CLIP_BROWSER_DISPLAY && process.env.CLIP_BROWSER_DISPLAY !== process.env.DISPLAY);
  const browser = await playwright[name].launch({
    env: { ...process.env, DISPLAY: process.env.CLIP_BROWSER_DISPLAY || process.env.DISPLAY },
    executablePath: process.env['WEB_' + name.toUpperCase()],
    args: name === 'chromium' ? ['--allow-loopback-in-peer-connection', '--disable-features=WebRtcHideLocalIpsWithMdns'] : []
  });
  const page = await browser.newPage({ viewport: { width: 1280, height: 720 } });
  page.setDefaultTimeout(12000);
  const xclip = ['-selection', 'clipboard', '-display', process.env.DISPLAY];
  let owner;
  try {
    if (real) await page.context().grantPermissions(['clipboard-read', 'clipboard-write'], {origin: new URL(url).origin});
    else await page.addInitScript(setup, false);
    await page.goto(url);
    await page.click('#toggle');
    await page.waitForSelector('#to-desktop');
    const click = async id => {
      if (!await page.isVisible('#tools')) await page.click('#toggle');
      await page.click(id);
    };
    await page.waitForFunction(() => window.consoleRDPStats?.clipboard_state === 'idle');
    if (real) await page.evaluate(setup, true);
    await click('#to-desktop');
    await page.waitForFunction(() => document.querySelector('#copy-result').textContent.includes('Copied to the desktop'));
    const read = target => execFileSync('xclip', [...xclip, '-out', '-target', target],
      { timeout: 6000, maxBuffer: 2 << 20 });
    assert.equal(read('UTF8_STRING').toString(), 'Hello 🌍\nMünchen 你好');
    assert.match(read('text/html').toString(), /<b>Rich<\/b> <i>text<\/i>/);
    const png = read('image/png');
    assert(png.length > 65536 && await page.evaluate(p => window.pixels(p), png.toString('base64')));
    console.log(name, 'passed browser to desktop text, HTML and large PNG');
    const upload = [
      ['UTF8_STRING', 'Éléphant\n😀', 'Éléphant\n😀'],
      ['text/html', '<b onclick="bad()">Title</b><script>bad()</script>', '<b>Title</b>'],
      ['image/png', Buffer.from(await page.evaluate(() => window.png), 'base64'), true]
    ];
    for (const [index, [type, value, expected]] of upload.entries()) {
      owner = spawn('xclip', [...xclip, '-in', '-quiet', '-target', type], { stdio: ['pipe', 'ignore', 'ignore'] });
      owner.stdin.end(value);
      // The new CLIPRDR offer changes the previous success message back to idle.
      await page.waitForFunction(() => document.querySelector('#copy-result').textContent.startsWith('Copy the clipboard'));
      if (!real) assert.equal(await page.evaluate(() => window.writes), index);
      await click('#from-desktop');
      if (!real) await page.waitForFunction(n => window.writes === n, index + 1);
      await page.waitForFunction(() => document.querySelector('#copy-result').textContent.startsWith('Copied to this device'));
      if (real) {
        const result = await page.evaluate(async target => {
          const [item] = await navigator.clipboard.read();
          const blob = await item.getType(target === 'UTF8_STRING' ? 'text/plain' : target);
          if (target === 'image/png') {
            const url = await new Promise(resolve => {
              const reader = new FileReader();
              reader.onload = () => resolve(reader.result);
              reader.readAsDataURL(blob);
            });
            return window.pixels(url.split(',')[1]);
          }
          return await blob.text();
        }, type);
        if (type === 'text/html') {
          assert(result.includes(expected));
          assert(!/onclick|<script/i.test(result));
        } else assert.equal(result, expected);
      } else assert.equal(await page.evaluate(() => window.result), expected);
      console.log(name, 'passed desktop to browser', type);
    }
    const mode = new URL(url).searchParams.get('mode');
    const rtc = mode !== 'viewer-ws' && mode !== 'websocket';
    const transport = await page.evaluate(() => window.consoleRDPStats.transport);
    assert.equal(transport, rtc ? 'webrtc' : 'websocket');
    if (mode === 'udp') await page.waitForFunction(() => window.consoleRDPStats.udp);
    await click('#disconnect');
    await page.waitForFunction(() => document.body.dataset.state === 'disconnected');
  } catch (err) {
    const detail = await page.evaluate(() => [document.body.dataset.state,
      document.querySelector('#copy-result')?.textContent, document.querySelector('#sharing')?.hidden]);
    console.error('Clipboard test failed', detail, err.name, err.stack?.match(/clipboard-x11.cjs:\d+/)?.[0]);
    process.exitCode = 1;
  } finally {
    owner?.kill();
    await browser.close();
  }
}
main().catch(err => { console.error('Clipboard setup failed', err.name); process.exitCode = 1; });
