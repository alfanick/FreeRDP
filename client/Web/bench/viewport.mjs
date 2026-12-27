// SPDX-License-Identifier: Apache-2.0
// Run with node client/Web/bench/viewport.mjs. Use a deterministic clock to
// replay viewport changes without moving a physical desktop.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import vm from 'node:vm';

const source = fs.readFileSync(new URL('../static/viewport.js', import.meta.url), 'utf8');
let now = 0;
let id = 0;
const timers = new Map();
function advance(ms) {
  const end = now + ms;
  while (timers.size) {
    const [next, { due, fn }] = [...timers].sort((a, b) => a[1].due - b[1].due)[0];
    if (due > end) break;
    timers.delete(next);
    now = due;
    fn();
  }
  now = end;
}

const keyboard = Object.assign(new EventTarget(), { inputMode: 'none' });
const document = Object.assign(new EventTarget(), { hidden: false, activeElement: keyboard });
const classes = new Set();
const panel = {
  style: {},
  classList: {
    contains: name => classes.has(name),
    toggle: (name, active) => active ? classes.add(name) : classes.delete(name)
  },
  getBoundingClientRect: () => ({ height: classes.has('native') ? 54 : 336 })
};
document.getElementById = id => id === 'key-panel' ? panel : null;
const visualViewport = Object.assign(new EventTarget(), {
  scale: 1, offsetLeft: 0, offsetTop: 0, width: 1376, height: 876
});
const window = Object.assign(new EventTarget(), { visualViewport, innerWidth: 1376, innerHeight: 896 });
const sandbox = {
  window, document, devicePixelRatio: 2, navigator: { maxTouchPoints: 5 },
  performance: { now: () => now },
  setTimeout(fn, ms) { timers.set(++id, { due: now + ms, fn }); return id; },
  clearTimeout(key) { timers.delete(key); }
};
const create = vm.runInNewContext(source.replace('export function', 'function') + '\nviewportController;', sandbox);
const desktop = { width: 2752, height: 1792, style: {} };
const sent = [];
const controller = create({ style: {} }, desktop, keyboard, (...size) => sent.push(size));

function change(width, height) {
  Object.assign(visualViewport, { width, height });
  visualViewport.dispatchEvent(new Event('resize'));
}

const starting = controller.initialSize();
advance(850);
change(1376, 896);
advance(400);
assert.deepEqual(Array.from(await starting), [2752, 1792]);
controller.connected();
change(1376, 876);
advance(800);
change(1376, 896);
advance(3000);
assert.deepEqual(sent, []);

// A genuine same-width resize must work even while the hardware keyboard
// has an editable target. A software keyboard only adjusts local fitting.
change(1376, 876);
advance(1500);
assert.deepEqual(sent.shift(), [2752, 1752]);
keyboard.inputMode = 'text';
classes.add('open');
change(1376, 876);
advance(1600);
assert.equal(desktop.style.height, '540px');
assert.deepEqual(sent, []);
change(1376, 504);
advance(2200);
assert.ok(Math.abs(parseFloat(desktop.style.height) - 450) < 0.001);
assert.equal(panel.style.bottom, '392px');
assert.deepEqual(sent, []);
change(1376, 876);
advance(1500);
assert.deepEqual(sent, []);
keyboard.inputMode = 'none';
classes.delete('open');
change(1376, 610);
advance(450);
assert.deepEqual(sent.shift(), [2752, 1220]);
change(1032, 1000);
advance(200);
change(896, 1376);
advance(450);
assert.deepEqual(sent.shift(), [1792, 2752]);
change(1376, 896);
advance(450);
assert.deepEqual(sent.shift(), [2752, 1792]);
change(1024, 768);
controller.close();
advance(3500);
assert.deepEqual(sent, []);
console.log('Viewport startup, chrome, keyboards, live resizing, rotation and shutdown passed');
