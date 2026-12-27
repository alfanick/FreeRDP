// SPDX-License-Identifier: Apache-2.0
// One complete raw Opus packet per data message. The RDP endpoint already
// negotiates 48 kHz stereo playback and 48 kHz mono, 20 ms microphone data.
const START = 1, MUTE = 2, SOUND = 3, REQUEST = 4, CANCEL = 5, VOICE = 6, STOP = 7;
const empty = new Uint8Array();
const maxPacket = 1275;
let opusModule;

async function software(capture, output) {
  // Instantiate separately per direction and per grant. Keep compiled code
  // only, never microphone buffers or encoder state, between grants.
  opusModule ??= fetch('/opus.wasm', { redirect: 'error' }).then(async r => {
    if (!r.ok) throw new Error('Opus unavailable');
    return WebAssembly.compile(await r.arrayBuffer());
  }).catch(error => { opusModule = null; throw error; });
  const unsupported = () => 8; // WASI EBADF. No file descriptors are available.
  const instance = await WebAssembly.instantiate(await opusModule, {
    wasi_snapshot_preview1: { fd_write: unsupported, fd_seek: unsupported, fd_close: unsupported }
  });
  const wasm = instance.exports;
  wasm._initialize();
  if (wasm.init(Number(capture))) throw new Error('Opus initialization failed');
  const pcm = new Float32Array(wasm.memory.buffer, wasm.pcm(), 5760 * 2);
  const packet = new Uint8Array(wasm.memory.buffer, wasm.encoded(), maxPacket);
  return {
    name: 'Opus WASM',
    write(input) {
      if (capture) {
        pcm.set(input);
        const bytes = wasm.encode();
        if (bytes <= 0) return false;
        output(packet.slice(0, bytes));
      } else {
        packet.set(input);
        const frames = wasm.decode(input.length);
        if (frames <= 0) return false;
        output(pcm.slice(0, frames * 2));
      }
      return true;
    },
    close() { pcm.fill(0); packet.fill(0); }
  };
}

async function codec(capture, output, failed) {
  const Codec = capture ? globalThis.AudioEncoder : globalThis.AudioDecoder;
  const config = { codec: 'opus', sampleRate: 48000, numberOfChannels: capture ? 1 : 2 };
  if (capture) Object.assign(config, { bitrate: 32000, opus: { format: 'opus', frameDuration: 20000 } });
  let native, replacement, switching = false, closed = false;
  // Some engines accept the configuration and reject the first frame or
  // sample layout. Change only this direction, preserving the current grant.
  function fallback() {
    if (switching || closed) return;
    switching = true;
    if (native?.state === 'configured') native.close();
    software(capture, output).then(codec => {
      if (closed) codec.close();
      else replacement = codec;
    }, () => { if (!closed) failed(); });
  }
  try {
    if (!(await Codec?.isConfigSupported(config))?.supported)
      return software(capture, output);
    native = new Codec({
      error: fallback,
      output(data) {
        try {
          if (closed || switching) return;
          if (capture) {
            const packet = new Uint8Array(data.byteLength);
            data.copyTo(packet);
            output(packet);
          } else {
            if (data.sampleRate !== 48000 || data.numberOfFrames > 5760 || data.numberOfChannels !== 2)
              throw new Error('Unexpected audio format');
            const pcm = new Float32Array(data.numberOfFrames * 2);
            data.copyTo(pcm, { planeIndex: 0, format: 'f32' });
            output(pcm);
          }
        } catch { fallback(); }
        finally { data.close?.(); }
      }
    });
    native.configure(config);
  } catch {
    closed = true;
    if (native?.state === 'configured') native.close();
    return software(capture, output);
  }
  let timestamp = 0;
  function submit(input) {
    if (capture) {
      if (native.encodeQueueSize >= 6) return false;
      const frame = new AudioData({ format: 'f32', sampleRate: 48000, numberOfFrames: 960,
        numberOfChannels: 1, timestamp, data: input });
      try { native.encode(frame); } finally { frame.close(); }
    } else {
      if (native.decodeQueueSize >= 8) return false;
      native.decode(new EncodedAudioChunk({ type: 'key', timestamp, data: input }));
    }
    timestamp += 20000;
    return true;
  }
  return {
    get name() { return replacement?.name || 'Opus WebCodecs'; },
    write(input) {
      if (switching) return replacement ? replacement.write(input) : false;
      try { return submit(input); }
      catch { fallback(); return false; }
    },
    close() {
      closed = true;
      if (native.state !== 'closed') native.close();
      replacement?.close();
    }
  };
}

function release(stream) {
  stream?.getTracks().forEach(track => track.stop());
}

function dispose(device) {
  if (!device) return;
  release(device.stream);
  device.source?.disconnect();
  device.codec?.close();
  device.gain?.disconnect();
  if (device.node) {
    device.node.port.onmessage = null;
    device.node.port.postMessage(null);
    device.node.disconnect();
  }
}

export function createAudio({ send, state, stats }) {
  let context, ready, closed = false, serial = 0, lastRequest = 0;
  let speaker, mic, level = 1;
  // WebKit can run the worklet normally while routing Web Audio as ambient
  // sound. Select media playback during the gesture, and give the microphone
  // a duplex route only for the duration of an approved capture.
  let previousType;
  function updateRoute() {
    try {
      const session = navigator.audioSession;
      if (!session || (!speaker && !mic?.approved && previousType === undefined)) return;
      previousType ??= session.type;
      const type = mic?.approved ? 'play-and-record' : speaker ? 'playback' : previousType;
      if (session.type !== type) session.type = type;
      if (!speaker && !mic?.approved) previousType = undefined;
    } catch { /* Audio Session is optional. Keep normal Web Audio output. */ }
  }

  function resume() {
    if (!closed && (speaker?.subscribed || mic?.stream) &&
        (context?.state === 'interrupted' || context?.state === 'suspended'))
      context.resume().catch(() => {});
  }

  let received = 0, sent = 0, queue = 0, overflow = 0, soundDrops = 0, voiceDrops = 0;
  // A nonempty queue alone does not tell us if the renderer produced sound.
  // Keep only the latest interval's peak, local to the viewer.
  let peak = null;
  let last = performance.now();
  const timer = setInterval(() => {
    const now = performance.now();
    const elapsed = Math.max(1, now - last);
    stats({ speaker_kbps: Math.round(received * 8 / elapsed), mic_kbps: Math.round(sent * 8 / elapsed),
      speaker_queue_ms: queue, speaker_drops: overflow + soundDrops, mic_drops: voiceDrops,
      speaker_peak_dbfs: peak === null ? null : Math.round(20 * Math.log10(Math.max(peak, 1e-5))),
      speaker_codec: speaker?.codec?.name, mic_codec: mic?.codec?.name });
    peak = null;
    received = sent = 0;
    last = now;
  }, 1000);

  // Call resume synchronously in the button's gesture, including on iOS.
  function unlock() {
    updateRoute();
    context ??= new AudioContext({ sampleRate: 48000, latencyHint: 'interactive' });
    if (context.sampleRate !== 48000 || !context.audioWorklet) throw new Error('Audio unavailable');
    const resumed = context.resume();
    ready ??= context.audioWorklet.addModule('/audio-worklet.js')
      .catch(error => { ready = null; throw error; });
    // Some autoplay policies leave resume() pending indefinitely.
    let timer;
    const deadline = new Promise((_, reject) => {
      timer = setTimeout(() => reject(new Error('Tap to enable audio')), 6000);
    });
    return Promise.race([Promise.all([resumed, ready]), deadline]).finally(() => clearTimeout(timer));
  }

  function mute(value = true) {
    if (closed) return;
    if (!value) return start();
    const old = speaker;
    speaker = null;
    if (old?.subscribed) send(MUTE, old.id, empty);
    dispose(old);
    updateRoute();
    soundDrops += overflow;
    overflow = queue = 0;
    peak = null;
    state('speaker', 'muted');
  }

  async function start() {
    if (closed) return;
    if (speaker) return context?.resume().catch(() => {});
    const s = speaker = { id: ++serial };
    state('speaker', 'starting');
    const fail = () => {
      if (speaker !== s) return;
      mute();
      state('speaker', 'unavailable', 'Playback failed. Tap to retry.');
    };
    try {
      await unlock();
      if (speaker !== s) return;
      const decoder = await codec(false, pcm => {
        if (speaker === s && s.node) s.node.port.postMessage(pcm, [pcm.buffer]);
      }, fail);
      if (speaker !== s) return decoder.close();
      s.codec = decoder;
      s.node = new AudioWorkletNode(context, 'console-rdp-audio', {
        numberOfInputs: 0, numberOfOutputs: 1, outputChannelCount: [2],
        processorOptions: { capture: false }
      });
      s.node.onprocessorerror = fail;
      s.node.port.onmessage = ({ data }) => {
        if (speaker !== s) return;
        overflow = data.drops;
        queue = data.queue;
        peak = Math.max(peak ?? 0, data.peak * level);
      };
      s.gain = context.createGain();
      s.gain.gain.value = level;
      s.node.connect(s.gain).connect(context.destination);
      if (!(s.subscribed = send(START, s.id, empty))) return fail();
      state('speaker', 'active');
    } catch { fail(); }
  }

  function volume(value) {
    if (!Number.isFinite(value)) return;
    level = Math.max(0, Math.min(value, 1));
    if (speaker?.gain) speaker.gain.gain.setTargetAtTime(level, context.currentTime, 0.01);
  }

  function stop(notify = true) {
    const old = mic;
    mic = null;
    if (!old) return;
    dispose(old);
    updateRoute();
    if (notify) send(STOP, old.id, empty);
    state('mic', 'idle');
  }

  // Keep a live desktop request across a tab switch, never the grant or
  // the stream. A later AUDIN Close invalidates this placeholder too.
  function pause() {
    if (!mic || closed) return;
    const id = mic.id;
    stop(false);
    mic = { id };
    state('mic', 'paused');
  }

  async function approve() {
    const m = mic;
    if (closed || !m || m.approved || document.hidden) return;
    m.approved = true;
    state('mic', 'starting');
    const fail = error => {
      if (mic !== m) return;
      stop();
      if (error?.name === 'NotAllowedError') state('mic', 'blocked', 'Microphone permission denied.');
      else state('mic', 'unavailable', 'Microphone unavailable.');
    };
    try {
      // Never request a microphone from Formats, page load or reconnect.
      // A grant may resolve after the last desktop consumer has gone away.
      const opened = unlock();
      const capture = navigator.mediaDevices.getUserMedia({ audio: { channelCount: 1 }, video: false })
        .then(stream => {
          if (mic !== m || document.hidden) {
            release(stream);
            if (mic === m) pause();
            return;
          }
          m.stream = stream;
          stream.getAudioTracks()[0].onended = fail;
        });
      await Promise.all([opened, capture]);
      if (mic !== m) return;
      const encoder = await codec(true, packet => {
        if (mic !== m || document.hidden) return;
        if (packet.length && packet.length <= maxPacket && send(VOICE, m.id, packet)) sent += packet.length;
        else voiceDrops++;
      }, fail);
      if (mic !== m) return encoder.close();
      m.codec = encoder;
      m.source = context.createMediaStreamSource(m.stream);
      m.node = new AudioWorkletNode(context, 'console-rdp-audio', {
        channelCount: 1, channelCountMode: 'explicit', outputChannelCount: [1],
        processorOptions: { capture: true }
      });
      m.node.onprocessorerror = fail;
      m.node.port.onmessage = ({ data }) => {
        if (mic !== m) return;
        m.node.port.postMessage(true);
        if (document.hidden) return pause();
        voiceDrops += data.drops;
        try {
          if (context.currentTime - data.at > 0.12 || !encoder.write(data.pcm)) voiceDrops++;
        } catch { fail(); }
      };
      m.source.connect(m.node).connect(context.destination);
      state('mic', 'active');
    } catch (error) { fail(error); }
  }

  function receive(op, id, bytes = empty) {
    if (closed || !id) return;
    if (op === SOUND && id === speaker?.id && speaker.subscribed) {
      if (!bytes.length || bytes.length > maxPacket || context.state !== 'running') {
        soundDrops++;
        return;
      }
      received += bytes.length;
      try {
        if (!speaker.codec.write(bytes)) soundDrops++;
      } catch { soundDrops++; }
    } else if (op === REQUEST && !bytes.length && lastRequest !== id) {
      lastRequest = id;
      stop(false);
      mic = { id };
      if (!navigator.mediaDevices?.getUserMedia) {
        stop();
        if (!document.hidden) state('mic', 'unavailable', 'No microphone API.');
      } else state('mic', document.hidden ? 'paused' : 'pending');
    } else if (op === CANCEL && !bytes.length && mic?.id === id) stop(false);
  }

  function close() {
    if (closed) return;
    stop();
    mute();
    closed = true;
    clearInterval(timer);
    context?.close().catch(() => {});
  }

  return { receive, start, resume, mute, volume, approve, pause, deny: () => stop(), stop: () => stop(), close };
}
