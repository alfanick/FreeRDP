// SPDX-License-Identifier: Apache-2.0
// Console RDP's RGB2Y/U/V primitives encode full-range BT.709 samples of
// sRGB desktop pixels. Some encoders omit the range or signal TV levels.
// VideoDecoderConfig.colorSpace cannot reliably override in-band metadata
// (especially with hardware decoding). Repair just the SPS, never the slices.

// Bounded RBSP reader. An unsupported profile or optional syntax leaves the
// original header untouched. The desktop only advertises 8-bit 4:2:0.
class Bits {
  constructor(data) {
    let zeros = 0;
    this.bits = '';
    this.pos = 0;
    for (const b of data) {
      if (zeros === 2 && b === 3) {
        zeros = 0;
        continue;
      }
      this.bits += b.toString(2).padStart(8, '0');
      zeros = b ? 0 : zeros + 1;
    }
  }
  skip(n) {
    this.pos += n;
    if (this.pos > this.bits.length) throw new RangeError();
  }
  read(n = 1) {
    this.skip(n);
    return parseInt(this.bits.slice(this.pos - n, this.pos), 2);
  }
  ue(limit = 65535) {
    const zeros = this.bits.indexOf('1', this.pos) - this.pos;
    if (zeros < 0 || zeros > 16) throw new RangeError();
    this.skip(zeros);
    const result = this.read(zeros + 1) - 1;
    if (result > limit) throw new RangeError();
    return result;
  }
  fields(n) {
    for (let i = 0; i < n; i++) this.ue();
  }
}

// H.264 7.3.2.1.1 seq_parameter_set_data, through frame cropping.
function avc(r) {
  const profile = r.read(8);
  r.skip(16);
  r.ue(31);
  if (profile === 100) {
    if (r.ue() !== 1 || r.ue() || r.ue()) return false;
    r.skip(1);
    if (r.read()) return false; // Custom scaling lists.
  } else if (![66, 77, 88].includes(profile)) return false;
  r.ue();
  const poc = r.ue(2);
  if (poc === 0) r.ue();
  else if (poc === 1) {
    r.skip(1);
    r.fields(2);
    r.fields(r.ue(255));
  }
  r.ue();
  r.skip(1);
  r.fields(2);
  if (!r.read()) r.skip(1);
  r.skip(1);
  if (r.read()) r.fields(4);
  return true;
}

// H.265 7.3.2.2.1 seq_parameter_set_rbsp. Skip profile_tier_level,
// dimensions, ordering, coding/transform sizes and reference picture sets.
function hevc(r) {
  r.skip(4);
  const layers = r.read(3);
  r.skip(1 + 96);
  if (layers) {
    let extra = 0;
    for (let i = 0; i < layers; i++) extra += r.read() * 88 + r.read() * 8;
    r.skip(2 * (8 - layers) + extra);
  }
  r.ue(15);
  if (r.ue() !== 1) return false;
  r.fields(2);
  if (r.read()) r.fields(4);
  if (r.ue() || r.ue()) return false;
  const pocBits = r.ue(12) + 4;
  r.fields(3 * (r.read() ? layers + 1 : 1) + 6);
  if (r.read() && r.read()) return false; // Custom scaling lists.
  r.skip(2);
  if (r.read()) { // PCM
    r.skip(8);
    r.fields(2);
    r.skip(1);
  }
  const sets = r.ue(64);
  let refs = 0;
  for (let i = 0; i < sets; i++) {
    if (i && r.read()) {
      r.skip(1);
      r.ue();
      let next = 0;
      for (let j = 0; j <= refs; j++) next += r.read() || r.read();
      refs = next;
    } else {
      refs = r.ue(16) + r.ue(16);
      for (let j = 0; j < refs; j++) {
        r.ue();
        r.skip(1);
      }
    }
  }
  if (r.read()) r.skip(r.ue(32) * (pocBits + 1));
  r.skip(2);
  return true;
}

function signal(data, isHEVC) {
  const r = new Bits(data);
  if (!(isHEVC ? hevc(r) : avc(r))) return;
  let start = r.pos, prefix = '', format = '101', suffix = '';
  if (r.read()) {
    if (r.read() && r.read(8) === 255) r.skip(32); // Extended aspect ratio.
    if (r.read()) r.skip(1); // Overscan.
    start = r.pos;
    if (r.read()) {
      format = r.bits.slice(r.pos, r.pos + 3);
      r.skip(4);
      if (r.read()) r.skip(24);
    }
  } else {
    prefix = '100'; // New VUI without aspect ratio or overscan.
    suffix = '0'.repeat(isHEVC ? 7 : 6); // All remaining optional fields absent.
  }
  // video_signal_type_present, format, full_range, colour_description_present,
  // BT.709 primaries (1), sRGB transfer (13), BT.709 matrix coefficients (1).
  const color = '1' + format + '11' + '00000001' + '00001101' + '00000001';
  const stop = r.bits.lastIndexOf('1');
  if (stop < r.pos) return;
  const bits = r.bits.slice(0, start) + prefix + color + suffix + r.bits.slice(r.pos, stop + 1);
  const result = [];
  for (let i = 0, zeros = 0; i < bits.length; i += 8) {
    const b = parseInt(bits.slice(i, i + 8).padEnd(8, '0'), 2);
    if (zeros === 2 && b <= 3) {
      result.push(3); // Reinsert Annex B emulation prevention.
      zeros = 0;
    }
    result.push(b);
    zeros = b ? 0 : zeros + 1;
  }
  return result;
}

// The encoder sends a single SPS before the first slice of an IDR. Return
// the same array on ordinary frames and cap the parameter set at 4 KiB.
export function fullRange(bytes, isHEVC) {
  for (let i = 2; i + 1 < bytes.length; i++) {
    if (bytes[i] !== 1 || bytes[i - 1] || bytes[i - 2]) continue;
    const type = isHEVC ? (bytes[i + 1] >> 1) & 63 : bytes[i + 1] & 31;
    if (isHEVC ? type < 32 : type > 0 && type <= 5) break;
    if (type !== (isHEVC ? 33 : 7)) continue;
    const start = i + (isHEVC ? 3 : 2);
    let end = start;
    while (end < bytes.length && end - start <= 4096 &&
           (bytes[end] || bytes[end + 1] || bytes[end + 2] !== 1)) end++;
    if (end - start > 4096) break;
    while (end > start && !bytes[end - 1]) end--;
    let sps;
    try { sps = signal(bytes.subarray(start, end), isHEVC); }
    catch { break; }
    if (!sps) break;
    const result = new Uint8Array(bytes.length + sps.length - (end - start));
    result.set(bytes.subarray(0, start));
    result.set(sps, start);
    result.set(bytes.subarray(end), start + sps.length);
    return result;
  }
  return bytes;
}
