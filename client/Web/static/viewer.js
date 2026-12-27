// SPDX-License-Identifier: Apache-2.0
// Gateway v1. Native FreeRDP owns the RDP session. The browser composites
// its ordered drawing commands, decoding the server's original Annex B video.
import { fullRange } from './color.js';

const MAX_PIXELS = 16777216;
const MAX_PACKET = 65 * 1024 * 1024;
const MAX_PENDING = 96 * 1024 * 1024;
const hex = n => n.toString(16).padStart(2, '0');

function requireValid(ok) {
  if (!ok) throw new Error('Invalid viewer command');
}

// Extract the HEVC profile_tier_level from the SPS, skipping emulation
// prevention bytes. Compatibility flags are reversed in the codec string.
function hevcName(bytes, offset) {
  const p = [];
  for (let zeros = 0; p.length < 13 && offset < bytes.length; offset++) {
    const b = bytes[offset];
    if (zeros < 2 || b !== 3) p.push(b);
    zeros = b ? 0 : zeros + 1;
  }
  if (p.length !== 13) return null;
  let flags = 0;
  for (let n = 0; n < 32; n++) flags |= ((p[2 + (n >> 3)] >> (7 - n % 8)) & 1) << n;
  const constraints = p.slice(6, 12);
  while (constraints.length && !constraints.at(-1)) constraints.pop();
  return 'hvc1.' + ['', 'A', 'B', 'C'][p[1] >> 6] + (p[1] & 31) + '.' +
    (flags >>> 0).toString(16).toUpperCase() + '.' + (p[1] & 32 ? 'H' : 'L') + p[12] +
    constraints.map(value => '.' + hex(value).toUpperCase()).join('');
}

// Stop at the first coded slice. Delta frames reuse the configured decoder.
function videoInfo(bytes, hevc) {
  let name;
  for (let i = 2; i + 1 < bytes.length; i++) {
    if (bytes[i] !== 1 || bytes[i - 1] || bytes[i - 2]) continue;
    const type = hevc ? (bytes[i + 1] >> 1) & 63 : bytes[i + 1] & 31;
    if (hevc) {
      if (type === 33) name = hevcName(bytes, i + 3);
      if (type < 32) return { name, key: type >= 16 && type <= 23 };
    } else {
      if (type === 7 && i + 4 < bytes.length)
        name = 'avc1.' + hex(bytes[i + 2]) + hex(bytes[i + 3]) + hex(bytes[i + 4]);
      if (type > 0 && type <= 5) return { name, key: type === 5 };
    }
  }
  throw new Error('Missing video slice');
}

async function inflate(data, size) {
  // Bound the decompressed output to the announced rectangle.
  const pixels = new Uint8ClampedArray(size);
  const reader = new Blob([data]).stream().pipeThrough(new DecompressionStream('deflate')).getReader();
  let offset = 0;
  for (;;) {
    const { done, value } = await reader.read();
    if (done) break;
    if (offset + value.length > size) {
      await reader.cancel();
      throw new Error('Oversized pixel block');
    }
    pixels.set(value, offset);
    offset += value.length;
  }
  requireValid(offset === size);
  return pixels;
}

export class Viewer {
  constructor(callbacks) {
    this.ui = callbacks;
    this.ctx = callbacks.context;
    if (callbacks.tiles) this.warm = this.warmTiles().catch(() => {});
    this.header = new Uint8Array(4);
    this.pending = Promise.resolve();
    this.offset = this.queued = this.count = this.timestamp = 0;
    this.pendingGraphics = 0;
    this.frameDelays = [];
    this.lastResume = 0;
    this.draws = [];
    this.surfaces = [];
    this.retained = 0;
  }

  // Only complete drawing commands waiting for the decoder. The allocation
  // guard also reserves missing bytes of a split record and decoded surfaces.
  get decodeQueue() { return this.closed ? 0 : this.pendingGraphics; }

  // Time from a complete end-frame command reaching this page until its
  // post-animation-frame ACK. Includes decode backlog and drawing, but
  // cannot establish when the physical display scanned out the pixels.
  takePresentation() {
    const count = this.frameDelays.length;
    if (!count) return;
    this.frameDelays.sort((a, b) => a - b);
    const p90 = this.frameDelays[Math.ceil(count * 0.9) - 1];
    this.frameDelays.length = 0;
    return { count, p90 };
  }

  resetPresentation() {
    this.frameDelays.length = 0;
    this.lastResume = performance.now();
  }

  // The first text update often follows video. Fetch and compile in parallel
  // with the handshake so that a keystroke never starts a cold download.
  async warmTiles() {
    await this.ui.loadScript('tiles.js');
    if (this.closed) return;
    this.tiles = await createTiles({
      webTile: (x, y, width, height, ptr, stride) =>
        this.ui.webPaint(x, y, width, height, stride, ptr, this.tiles.HEAPU8)
    });
  }

  // A transport chunk may end in the middle of a length prefix or contain
  // several commands. Only allocate a reassembly buffer for split commands.
  receive(bytes) {
    try {
      let i = 0;
      while (i < bytes.length && !this.closed) {
        if (!this.length) {
          while (this.offset < 4 && i < bytes.length) this.header[this.offset++] = bytes[i++];
          if (this.offset < 4) return;
          this.length = new DataView(this.header.buffer).getUint32(0, true);
          this.offset = 0;
          requireValid(this.length && this.length <= MAX_PACKET);
          this.queued += this.length;
          requireValid(this.queued + this.retained <= MAX_PENDING && ++this.count <= 65536);
          if (i + this.length > bytes.length) this.payload = new Uint8Array(this.length);
        }
        const n = Math.min(bytes.length - i, this.length - this.offset);
        const part = bytes.subarray(i, i + n);
        if (this.payload) this.payload.set(part, this.offset);
        i += n;
        this.offset += n;
        if (this.offset < this.length) return;
        const packet = this.payload || part;
        this.payload = null;
        this.length = this.offset = 0;
        const op = packet[0];
        const arrived = op === 8 ? performance.now() : undefined;
        const graphics = ((op >= 2 && op <= 6) || op === 11) ? packet.length : 0;
        this.pendingGraphics += graphics;
        this.pending = this.pending.then(() => {
          this.pendingGraphics -= graphics;
          this.queued -= packet.length;
          this.count--;
          if (!this.closed) return this.command(packet, arrived);
        }).catch(() => this.fail());
      }
    } catch { this.fail(); }
  }

  fail() {
    if (!this.closed) this.ui.webStatus('error', 'The viewer could not render this desktop.');
  }

  // A scroll copy can temporarily erase a line that a later tile replaces.
  // Prepare asynchronous decodes as bytes arrive, then draw the entire frame
  // in order without yielding to the compositor or copying a second canvas.
  defer(draw, size, frame) {
    if (frame) this.surfaces.push(frame);
    this.retained += size;
    requireValid(this.retained + this.queued <= MAX_PENDING && this.draws.length < 65536);
    this.draws.push(draw);
  }

  discard() {
    for (const frame of this.surfaces) frame.close();
    this.draws.length = this.surfaces.length = this.retained = 0;
  }

  present(id, arrived) {
    try {
      for (const draw of this.draws) {
        if (this.closed) return;
        draw();
      }
    } finally { this.discard(); }
    if (this.closed) return;
    this.ui.frame();
    // ACK after the presentation opportunity, never on receiving bytes.
    requestAnimationFrame(() => setTimeout(() => {
      if (arrived >= this.lastResume && !this.closed && !document.hidden && this.frameDelays.length < 256) {
        const ms = Math.round(performance.now() - arrived);
        if (ms <= 60000) this.frameDelays.push(Math.max(1, ms));
      }
      // Sample at ACK time, after any subsequent decodes have drained.
      const blocks = Math.min(0xffff, Math.floor(this.decodeQueue / 64));
      this.send(5, blocks, id, id >>> 16);
    }, 0));
  }

  send(type, flags = 0, x = 0, y = 0) {
    if (this.closed || this.stopping) return;
    const msg = new DataView(new ArrayBuffer(8));
    msg.setUint16(0, type, true);
    msg.setUint16(2, flags, true);
    msg.setUint16(4, x, true);
    msg.setUint16(6, y, true);
    this.ui.webSend(false, new Uint8Array(msg.buffer));
  }

  _web_pointer(x, y, flags) { this.send(1, flags, x, y); }
  _web_key(code, down, extended) { this.send(2, (down ? 0 : 0x8000) | (extended ? 0x100 : 0), code); }
  _web_unicode(unit, down) { this.send(3, down ? 0 : 0x8000, unit); }
  _web_display(w, h) { this.send(4, 0, w, h); }
  _web_stop() {
    this.send(6);
    this.stopping = true;
  }
  _web_eof() {
    this.closed = true;
    this.discard();
    if (this.decoder?.state === 'configured') this.decoder.close();
    this.reject?.();
    this.tiles?._tiles_reset();
  }

  async progressive(packet, surface, w, h, frameId) {
    requireValid(this.ui.tiles && packet.length > 11 && w === this.ctx.canvas.width && h === this.ctx.canvas.height);
    try {
      await this.warm;
      if (this.closed) return;
      if (!this.tiles) return this.ui.tileFailed();
      this.defer(() => {
        const mod = this.tiles;
        const bytes = packet.subarray(11);
        const ptr = mod._malloc(bytes.length);
        if (!ptr) return this.ui.tileFailed();
        try {
          mod.HEAPU8.set(bytes, ptr);
          requireValid(mod._tiles_decode(surface, w, h, frameId, ptr, bytes.length) === 1);
        } catch { this.ui.tileFailed(); }
        finally { mod._free(ptr); }
      }, packet.length);
    } catch {
      this.ui.tileFailed();
    }
  }

  async decode(bytes, hevc) {
    const { name, key } = videoInfo(bytes, hevc);
    const prefix = hevc ? 'hvc1' : 'avc1';
    if (!this.decoder || !this.codec.startsWith(prefix) || (name && name !== this.codec)) {
      if (this.decoder?.state === 'configured') this.decoder.close();
      requireValid(key);
      this.codec = name || (hevc ? 'hvc1.1.6.L93.B0' : 'avc1.42e01f');
      const decoder = new VideoDecoder({
        output: frame => {
          if (decoder === this.decoder && this.resolve) this.resolve(frame);
          else frame.close();
        },
        error: error => { if (decoder === this.decoder) this.reject?.(error); }
      });
      this.decoder = decoder;
      this.preference = this.ui.webHardware[prefix] ? 'prefer-hardware' : 'no-preference';
      decoder.configure({ codec: this.codec, optimizeForLatency: true, hardwareAcceleration: this.preference });
    }
    let timer;
    try {
      // One outstanding decode preserves ordering with overlapping copy and
      // fill commands and bounds the number of GPU surfaces held by the page.
      return await new Promise((resolve, reject) => {
        this.resolve = resolve;
        this.reject = reject;
        timer = setTimeout(reject, 2000);
        this.decoder.decode(new EncodedVideoChunk({
          type: key ? 'key' : 'delta', timestamp: this.timestamp++,
          data: key ? fullRange(bytes, hevc) : bytes
        }));
      });
    } finally {
      clearTimeout(timer);
      this.resolve = this.reject = null;
    }
  }

  async command(packet, arrived) {
    const view = new DataView(packet.buffer, packet.byteOffset, packet.byteLength);
    const u16 = index => view.getUint16(1 + 2 * index, true);
    const ctx = this.ctx;
    const op = packet[0];
    switch (op) {
      case 1: {
        const w = u16(0), h = u16(1);
        requireValid(w && h && w <= 8192 && h <= 8192 && w * h <= MAX_PIXELS);
        this.discard();
        this.tiles?._tiles_reset();
        this.ui.webResize(w, h);
        return;
      }
      case 7: {
        const w = u16(0), h = u16(1);
        if (w > 0 && w !== 65535) requireValid(9 + w * h * 4 === packet.length);
        this.ui.webCursor(w === 65535 ? -1 : w, h, u16(2), u16(3), packet.subarray(9));
        return;
      }
      case 8: return this.present(view.getUint32(1, true), arrived);
      case 9: return this.ui.webStatus('connected', '');
      case 10: return this.ui.webStatus('error', new TextDecoder().decode(packet.subarray(1, 512)));
      case 11: return this.progressive(packet, u16(0), u16(1), u16(2), view.getUint32(7, true));
    }

    const x = u16(0), y = u16(1), w = u16(2), h = u16(3);
    requireValid(w && h && w * h <= MAX_PIXELS && x + w <= ctx.canvas.width && y + h <= ctx.canvas.height);
    if (op === 2 || op === 3) {
      const count = u16(4), start = 11 + count * 8;
      requireValid(start < packet.length);
      let frame;
      try {
        frame = await this.decode(packet.subarray(start), op === 3);
      } catch {
        if (!this.closed) this.ui.webDecoderError(op === 3 ? 'hvc1' : 'avc1');
        return;
      }
      if (this.closed) return frame.close();
      const codec = this.codec, preference = this.preference;
      this.defer(() => {
        // drawImage uses the browser's own conversion and scaling. Restrict
        // updates to RDP dirty regions so nearby lossless text stays intact.
        ctx.save();
        if (count) {
          ctx.beginPath();
          for (let i = 5; i < 5 + count * 4; i += 4) {
            const l = u16(i), t = u16(i + 1), r = u16(i + 2), b = u16(i + 3);
            requireValid(r >= l && b >= t);
            ctx.rect(l, t, r - l, b - t);
          }
          ctx.clip();
        }
        ctx.drawImage(frame, 0, 0, w, h, x, y, w, h);
        ctx.restore();
        this.ui.webDecoder(codec, frame.format, preference);
        this.ui.painted(op === 3 ? 'HEVC' : 'H.264');
      }, frame.codedWidth * frame.codedHeight * 4 + packet.length, frame);
      return;
    }
    if (op === 4) {
      const pixels = await inflate(packet.subarray(9), w * h * 4);
      if (this.closed) return;
      this.defer(() => {
        ctx.putImageData(new ImageData(pixels, w, h), x, y);
        this.ui.painted('Progressive');
      }, pixels.length);
    } else if (op === 5) {
      const dx = u16(4), dy = u16(5);
      this.defer(() => {
        ctx.drawImage(ctx.canvas, x, y, w, h, dx, dy, w, h);
        this.ui.painted();
      }, packet.length);
    } else if (op === 6) {
      const color = 'rgb(' + view.getUint8(9) + ',' + view.getUint8(10) + ',' + view.getUint8(11) + ')';
      this.defer(() => {
        ctx.fillStyle = color;
        ctx.fillRect(x, y, w, h);
        this.ui.painted();
      }, packet.length);
    } else throw new Error('Unknown viewer command');
  }
}
