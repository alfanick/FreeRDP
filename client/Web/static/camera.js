// SPDX-License-Identifier: Apache-2.0
// The web HAL advertises one virtual source. A desktop reader gives us a
// generation, never permission. Only the user's approve action opens a lens.
const START = 16, STOP = 17, FRAME = 18, PAUSE = 19, ACK = 20;
const AVC = 1, MJPEG = 2;
const empty = new Uint8Array();
const levels = [
  { width: 426, height: 240, fps: 8, kbps: 200, jpeg: 0.44, jpegFps: 3 },
  { width: 640, height: 360, fps: 12, kbps: 420, jpeg: 0.52, jpegFps: 5 },
  { width: 960, height: 540, fps: 18, kbps: 900, jpeg: 0.62, jpegFps: 8 },
  { width: 1280, height: 720, fps: 24, kbps: 1800, jpeg: 0.72, jpegFps: 12 },
  { width: 1920, height: 1080, fps: 30, kbps: 4000, jpeg: 0.8, jpegFps: 15 }
];

function config(width, height, level) {
  return {
    codec: 'avc1.42E028', width, height, framerate: level.fps, bitrate: level.kbps * 1000,
    latencyMode: 'realtime', avc: { format: 'annexb' }
  };
}

// A format is selected for the lifetime of an RDPECAM device. Probe without
// enumerating cameras. The default acceleration policy allows hardware codecs.
export async function cameraAvcSupported() {
  if (!globalThis.VideoFrame || !globalThis.VideoEncoder) return false;
  try {
    const result = await VideoEncoder.isConfigSupported(config(1280, 720, levels[3]));
    return result.supported && result.config.avc?.format === 'annexb';
  } catch {
    return false;
  }
}

function release(stream) {
  for (const track of stream?.getTracks() || []) track.stop();
}

export function createCamera({ send, state, stats }) {
  let id = 0, format, sequence = 0, closed = false, run, opening;
  let facing = 'user';
  let report = {};

  function halt(status, reason) {
    const old = run;
    run = null;
    if (old) {
      clearInterval(old.timer);
      clearTimeout(old.startup);
      clearTimeout(old.fallback);
      old.video.cancelVideoFrameCallback?.(old.callback);
      old.video.pause();
      old.video.srcObject = null;
      old.video.remove();
      release(old.stream);
      if (old.encoder?.state !== 'closed') old.encoder?.close();
      old.canvas.width = old.canvas.height = 0;
      if (id) send(PAUSE, id, empty);
    }
    stats({ camera_fps: 0, camera_kbps: 0, camera_codec: '', camera_width: 0, camera_height: 0,
      camera_rtt_ms: 0, camera_skipped: 0 });
    state('camera', status, reason);
  }

  function stop() { halt('idle'); }
  function pause() { if (id && !closed) halt('paused'); }
  function deny() { halt('blocked', 'Camera sharing is off.'); }

  function receive(op, generation, bytes) {
    if (closed || !generation) return;
    if (op === START && bytes.length === 1 && [AVC, MJPEG].includes(bytes[0])) {
      if (id === generation) return;
      id = 0;
      if (run) stop();
      id = generation;
      sequence = 0;
      format = bytes[0];
      facing = 'user';
      if (!globalThis.isSecureContext || !navigator.mediaDevices?.getUserMedia)
        state('camera', 'unavailable', 'Camera access needs a secure browser context.');
      else state('camera', document.hidden ? 'paused' : 'pending');
    } else if (id === generation && op === STOP && !bytes.length) {
      id = 0;
      stop();
    } else if (id === generation && op === ACK && bytes.length === 5 && run) {
      const seq = new DataView(bytes.buffer, bytes.byteOffset).getUint32(0, true);
      const then = run.pending.get(seq);
      if (then != null) {
        const delay = performance.now() - then;
        run.rtt = run.rtt ? run.rtt * 0.75 + delay * 0.25 : delay;
        for (const key of run.pending.keys()) if (key <= seq) run.pending.delete(key);
      }
      if (bytes[4]) run.key = true;
    }
  }

  function adapt(r) {
    const now = performance.now();
    const age = now - (r.pending.values().next().value ?? now);
    if (age > 5000 || now - r.lastSent > 6000) {
      halt('blocked', 'Camera stream stalled. Try sharing again.');
      return;
    }
    const elapsed = now - r.reported;
    stats({ camera_fps: Math.round(1000 * r.frames / elapsed),
      camera_kbps: Math.round(8 * r.bytes / elapsed), camera_codec: format === AVC ? 'H.264' : 'MJPEG',
      camera_width: r.width, camera_height: r.height, camera_rtt_ms: Math.round(r.rtt),
      camera_skipped: r.skipped });
    r.frames = r.bytes = 0;
    r.reported = now;

    // Frame receipts reflect actual RDPECAM consumption in both modes.
    // Downlink estimates are only clues. An idle screen does not imply
    // spare uplink, and low measured camera traffic may simply be a still.
    const buffered = report.device_buffered_bytes || 0;
    const delay = Math.max(r.rtt, age);
    const network = Math.max(report.relay_rtt_ms || 0, report.forecast_ms || 0);
    const busy = report.pressure >= 2 || report.ack_ms > 350 || report.relay_queue_bytes > 512 * 1024;
    const severe = buffered > 384 * 1024 || delay > Math.max(500, network + 350);
    const constrained = busy || r.congested || buffered > 96 * 1024 || delay > Math.max(180, network + 100);
    const room = !report.pressure && delay < 130 && buffered < 16384 && !busy &&
      (!report.filter_kbps || report.filter_kbps > levels[Math.min(4, r.level + 1)].kbps * 2);
    r.congested = false;
    if (severe || constrained) {
      r.level = Math.max(0, r.level - (severe ? 2 : 1));
      r.good = 0;
    } else if (!room) r.good = 0;
    else if (++r.good >= 5) {
      r.level = Math.min(4, r.level + 1);
      r.good = 0;
    }
  }

  function transmit(r, bytes, key) {
    if (run !== r || document.hidden) return;
    if (r.pending.size >= 6 || (r.key && !key) || !bytes.length || bytes.length + 4 > 2 * 1024 * 1024) {
      r.key = true;
      r.skipped++;
      r.congested = true;
      return;
    }
    const packet = new Uint8Array(4 + bytes.length);
    new DataView(packet.buffer).setUint32(0, sequence + 1, true);
    packet.set(bytes, 4);
    if (!send(FRAME, id, packet)) {
      // Drops upstream of the encoder are cheap. After an encoded drop,
      // hold deltas until an IDR restores the receiver's references.
      r.skipped++;
      r.key = r.congested = true;
      return;
    }
    r.key = false;
    r.lastSent = performance.now();
    r.pending.set(++sequence, r.lastSent);
    r.bytes += bytes.length;
    r.frames++;
  }

  function encodingError(r) {
    if (run === r) halt('unavailable', 'The browser could not encode camera video.');
  }

  function encode(r, input, now) {
    if (!r.encoder) {
      const encoder = new VideoEncoder({
        output(chunk) {
          if (run !== r || encoder !== r.encoder) return;
          const data = new Uint8Array(chunk.byteLength);
          chunk.copyTo(data);
          transmit(r, data, chunk.type === 'key');
        },
        error() { if (encoder === r.encoder) encodingError(r); }
      });
      r.encoder = encoder;
      encoder.configure(config(r.width, r.height, levels[r.level]));
      r.key = true;
    }
    const frame = new VideoFrame(input, { timestamp: Math.round(now * 1000) });
    try {
      const keyFrame = r.key || now >= r.keyAt;
      r.encoder.encode(frame, { keyFrame });
      if (keyFrame) r.keyAt = now + 2000;
    } finally {
      frame.close();
    }
  }

  function capture(r) {
    if (r !== run) return;
    if (document.hidden) return pause();
    const now = performance.now();
    const video = r.video;
    const level = levels[r.level];
    const interval = 1000 / (format === AVC ? level.fps : level.jpegFps);
    if (video.requestVideoFrameCallback) r.callback = video.requestVideoFrameCallback(() => capture(r));
    else r.fallback = setTimeout(() => capture(r), interval);
    if (!video.videoWidth || !video.videoHeight || video.readyState < 2 || now < r.due - 2) return;
    r.due = Math.max(now, r.due + interval);
    // The native endpoint bounds the matching compressed queue to six.
    if (r.busy || r.pending.size >= 6 || r.encoder?.encodeQueueSize > 1 ||
        report.device_buffered_bytes > 256 * 1024) {
      r.skipped++;
      return;
    }

    // Preserve aspect on rotation. Shadow letterboxes into the stable
    // PipeWire output. Avoid copying native-size H.264 frames via a canvas.
    const landscape = video.videoWidth >= video.videoHeight;
    const scale = Math.min(1, (landscape ? level.width : level.height) / video.videoWidth,
      (landscape ? level.height : level.width) / video.videoHeight);
    const width = Math.floor(video.videoWidth * scale / 2) * 2;
    const height = Math.floor(video.videoHeight * scale / 2) * 2;
    if (width < 16 || height < 16) return;
    try {
      if (r.width !== width || r.height !== height || r.encodingLevel !== r.level) {
        r.encoder?.close();
        r.encoder = null;
        r.width = width;
        r.height = height;
        r.encodingLevel = r.level;
        r.canvas.width = width;
        r.canvas.height = height;
      }
      const direct = format === AVC && video.videoWidth === width && video.videoHeight === height;
      if (!direct) r.canvas.getContext('2d', { alpha: false }).drawImage(video, 0, 0, width, height);
      if (format === AVC) encode(r, direct ? video : r.canvas, now);
      else {
        r.busy = true;
        r.canvas.toBlob(async blob => {
          if (run !== r) return;
          try {
            if (blob?.type !== 'image/jpeg') throw new Error();
            transmit(r, new Uint8Array(await blob.arrayBuffer()), true);
          } catch { encodingError(r); }
          finally { r.busy = false; }
        }, 'image/jpeg', level.jpeg);
      }
    } catch { encodingError(r); }
  }

  async function open(lens) {
    if (closed || !id || run || document.hidden || !navigator.mediaDevices?.getUserMedia) return;
    const r = run = { video: document.createElement('video'), canvas: document.createElement('canvas'),
      level: 3, frames: 0, bytes: 0, skipped: 0, good: 0, due: 0, rtt: 0, width: 0, height: 0,
      pending: new Map(), key: true };
    state('camera', 'starting');
    try {
      // A permission prompt cannot be cancelled. If a previous generation
      // resolves late, its tracks are released before opening another one.
      if (opening) await opening.catch(() => {});
      if (run !== r) return;
      if (document.hidden) return pause();
      const request = opening = navigator.mediaDevices.getUserMedia({
        video: { facingMode: lens ? { exact: lens } : { ideal: facing },
          width: { ideal: 1920 }, height: { ideal: 1080 }, frameRate: { ideal: 30, max: 30 } },
        audio: false
      });
      try { r.stream = await request; }
      finally { if (opening === request) opening = null; }
      if (run !== r || document.hidden) {
        release(r.stream);
        if (run === r) pause();
        return;
      }
      const track = r.stream.getVideoTracks()[0];
      if (!track || track.readyState === 'ended') throw new Error();
      facing = track.getSettings().facingMode || lens || facing;
      track.onended = () => { if (run === r) halt('blocked', 'Camera access ended.'); };
      const video = r.video;
      video.muted = video.playsInline = video.disablePictureInPicture = video.disableRemotePlayback = true;
      video.style.cssText = 'position:fixed;top:0;left:0;width:1px;height:1px;opacity:.001;pointer-events:none';
      video.setAttribute('aria-hidden', 'true');
      document.body.append(video);
      video.srcObject = r.stream;
      r.startup = setTimeout(() => {
        if (run === r) halt('blocked', 'The camera did not produce video. Try sharing again.');
      }, 6000);
      await video.play();
      clearTimeout(r.startup);
      if (run !== r) return;
      state('camera', 'active');
      r.lastSent = r.reported = performance.now();
      r.timer = setInterval(() => adapt(r), 1000);
      capture(r);
    } catch (error) {
      if (run === r) halt('blocked', error.name === 'NotAllowedError' ?
        'Camera permission was denied.' : 'Camera unavailable. Check the selected lens.');
    }
  }

  function flip() {
    if (!run?.stream) return;
    const lens = facing === 'user' ? 'environment' : 'user';
    stop();
    return open(lens);
  }

  return {
    receive, approve: () => open(), deny, stop, pause, flip,
    feedback(value) { report = value || {}; },
    close() { closed = true; id = 0; stop(); }
  };
}
