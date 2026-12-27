// SPDX-License-Identifier: Apache-2.0
// No build, relay or dependencies. Run node client/Web/bench/webcodecs.cjs
// with Node 18+ to exercise the Emscripten library against synthetic VideoFrames.
const assert = require('node:assert/strict');
const { readFileSync } = require('node:fs');
const { join } = require('node:path');
const { test } = require('node:test');
const { runInNewContext } = require('node:vm');

const code = readFileSync(join(__dirname, '../../../libfreerdp/codec/h264_webcodecs.js'), 'utf8');
const codec = 'hvc1.1.6.L150.B0';

function fixture() {
  const { buffer } = new WebAssembly.Memory({ initial: 1, maximum: 2, shared: true });
  const errors = [], finished = [];
  const slot = { ts: 0 };
  const env = {
    HEAPU8: new Uint8Array(buffer), HEAP32: new Int32Array(buffer), Uint8Array,
    Module: {
      freerdpH264: { decoders: new Map([[1, slot]]) },
      webDecoderError: (...args) => errors.push(args)
    },
    addToLibrary() {},
    UTF8ToString: () => codec,
    _freerdp_h264_wc_finish: ctx => finished.push(ctx),
    setTimeout: callback => callback,
    clearTimeout() {},
    EncodedVideoChunk: class {},
    VideoDecoder: class {
      constructor(callbacks) { this.callbacks = callbacks; }
      configure() {}
      decode() {}
      close() { this.state = 'closed'; }
    }
  };
  runInNewContext(code, env);
  function decode() {
    env.h264_wc_js_decode(123, 1, 0, 4, true, 0, 64, 448, 832, 16, 17, 0, 11, 9, 8, 16);
  }
  return { env, slot, decode, errors, finished };
}

// Odd dimensions and extra padding make under- and over-copy visible in all
// three formats. The decoder's default layout has its own strides and gaps.
for (const [format, result, sizes] of [
  ['NV12', 4, [[11, 9], [12, 5]]],
  ['I420', 1, [[11, 9], [6, 5], [6, 5]]],
  ['I444', 3, [[11, 9], [11, 9], [11, 9]]]
]) {
  for (const mode of ['direct', 'throw', 'reject']) {
    test(format + ' ' + mode, async () => {
      const { env, slot } = fixture();
      const job = { y: 64, u: 448, v: 832, ys: 16, cs: 17, slot };
      const backing = [];
      let direct = 0, sequence = 0;
      const frame = {
        format, visibleRect: { width: 11, height: 9 },
        allocationSize() { return 600; },
        copyTo(dst, options) {
          if (dst.buffer instanceof SharedArrayBuffer) {
            direct++;
            if (mode === 'throw') throw new TypeError('Shared buffer');
            if (mode === 'reject') return Promise.reject(new TypeError('Shared buffer'));
          } else {
            backing.push(dst);
            dst.fill(0x5a);
          }
          const planes = options?.layout ?? sizes.map((_, i) => ({ offset: i * 190 + 3, stride: 18 }));
          for (const [i, [width, rows]] of sizes.entries()) {
            for (let y = 0; y < rows; y++) {
              const start = planes[i].offset + y * planes[i].stride;
              for (let x = 0; x < width; x++) dst[start + x] = sequence + 64 * i + y * 11 + x;
            }
          }
          return Promise.resolve(planes);
        }
      };
      for (sequence = 1; sequence <= 2; sequence++) {
        const expected = new Uint8Array(env.HEAPU8.length).fill(0xcd);
        env.HEAPU8.fill(0xcd);
        for (const [i, [width, rows]] of sizes.entries()) {
          for (let y = 0; y < rows; y++) {
            const start = [64, 448, 832][i] + y * (i ? 17 : 16);
            for (let x = 0; x < width; x++) expected[start + x] = sequence + 64 * i + y * 11 + x;
          }
        }
        assert.equal(await env.h264_wc_copy(frame, job), result);
        assert.deepEqual(env.HEAPU8, expected);
      }
      assert.equal(direct, mode === 'direct' ? 2 : 1);
      assert.equal(backing.length, mode === 'direct' ? 0 : 2);
      if (backing.length) assert.equal(backing[0], backing[1]);
    });
  }
}

test('timeout resumes the waiting worker once and closes late output', () => {
  const { slot, decode, finished, errors } = fixture();
  decode();
  const decoder = slot.decoder;
  slot.pending.timer();
  assert.equal(decoder.state, 'closed');
  let closed = 0;
  decoder.callbacks.output({ close() { closed++; } });
  assert.equal(closed, 1);
  assert.deepEqual(finished, [123]);
  assert.deepEqual(errors, [[codec, 'decoder-timeout']]);
});

test('decoder error is distinct from timeout and copy failures', () => {
  const { env, slot, decode, finished, errors } = fixture();
  decode();
  slot.decoder.callbacks.error(new Error('decoder failed'));
  assert.equal(env.HEAP32[4], -2);
  assert.deepEqual(finished, [123]);
  assert.deepEqual(errors, [[codec, 'decoder-error']]);
});

test('oversized frame is retained for a second copy job with the new planes', async () => {
  const { env, slot, decode, finished, errors } = fixture();
  decode();
  let closed = 0;
  slot.decoder.callbacks.output({
    format: 'NV12', visibleRect: { width: 14, height: 12 },
    close() { closed++; }, allocationSize() { return 14 * 18; },
    async copyTo(dst) {
      if (dst.buffer instanceof SharedArrayBuffer) throw new TypeError('Shared buffer');
      dst.fill(1, 0, 14 * 12);
      dst.fill(2, 14 * 12);
      return [{ offset: 0, stride: 14 }, { offset: 14 * 12, stride: 14 }];
    }
  });
  assert.equal(closed, 0);
  assert.equal(env.HEAP32[4], 2);
  env.h264_wc_js_copy(456, 1, 2048, 3072, 4096, 32, 32, 0, 16);
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(closed, 1);
  assert.equal(env.HEAP32[4], 4);
  assert.equal(env.HEAPU8[2048 + 11 * 32 + 13], 1);
  assert.equal(env.HEAPU8[3072 + 5 * 32 + 13], 2);
  assert.equal(env.HEAPU8[4096], 0);
  assert.deepEqual(finished, [123, 456]);
  assert.deepEqual(errors, []);
});

test('both copies fail, the worker is released and the fallback is not cached', async () => {
  const { env, slot, decode, finished, errors } = fixture();
  decode();
  let closed = 0, attempts = 0;
  slot.decoder.callbacks.output({
    format: 'NV12', visibleRect: { width: 11, height: 9 },
    close() { closed++; }, allocationSize() { return 256; },
    copyTo() { attempts++; return Promise.reject(new TypeError('No copy')); }
  });
  await new Promise(resolve => setImmediate(resolve));
  assert.equal(attempts, 2);
  assert.equal(closed, 1);
  assert.equal(slot.packed, undefined);
  assert.equal(env.HEAP32[4], -3);
  assert.deepEqual(finished, [123]);
  assert.deepEqual(errors, [[codec, 'decoder-copy']]);
});
