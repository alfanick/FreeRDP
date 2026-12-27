// SPDX-License-Identifier: Apache-2.0
import { Relay } from './relay.js';
import { viewportController } from './viewport.js';
import { fullRange } from './color.js';
import { enableInput } from './input.js';

let devices;
let token = location.hash.slice(1);
history.replaceState(null, '', location.pathname + location.search);
const query = new URLSearchParams(location.search);
const requestedMode = query.get('mode');
const mode = ['viewer', 'viewer-ws', 'wasm', 'stream', 'udp', 'websocket'].includes(requestedMode)
  ? requestedMode : 'auto';
const viewer = mode === 'auto' || mode === 'viewer' || mode === 'viewer-ws';
const tiles = viewer && query.get('tiles') !== 'off' && window.crossOriginIsolated &&
  typeof SharedArrayBuffer === 'function' && typeof WebAssembly === 'object';
const codec = ['h264', 'progressive'].includes(query.get('codec')) ? query.get('codec') : 'auto';
const byId = id => document.getElementById(id);
const canvas = byId('screen'), viewport = byId('viewport');
const context = canvas.getContext('2d', { alpha: false });
const controls = byId('controls');
const keyboardStats = { events: 0, sent: 0, keydown: 0, keyup: 0 };
// Count raw delivery before filtering targets, physical codes or IME edits.
// These two counters stay in the tab. Never retain keys or text.
for (const type of ['keydown', 'keyup']) window.addEventListener(type, () => {
  if (document.body.dataset.state === 'connected' && !document.hidden) keyboardStats[type]++;
}, true);
const rates = [];
const stats = {
  mode, viewer, tiles: false, state: 'connecting', transport: '', codec: '', udp: false, frames: 0, paints: 0,
  width: 0, height: 0, fps: 0, tcpRx: 0, tcpTx: 0, udpRx: 0, udpTx: 0, uptime: 0,
  format: '', preference: '', mbps: 0, encoder: '', hardware: null,
  udp_gfx: 0, udp_ready: false, rdp_transport: '', negotiated_codec: '', rtt_ms: null, relay_rtt_ms: null
};
let client, relay, scratch, image, releaseKeys, stopStats, startupTimer, stopTimer;
let receivePtr = 0, finished = false, cleanup;

const display = viewportController(viewport, canvas, byId('typing'), (width, height) => {
  if (!finished && !stopTimer) client._web_display(width, height);
});

function bitrate(kbps) {
  if (!Number.isFinite(kbps)) return '—';
  return kbps < 1000 ? kbps + ' kbps' : (kbps / 1000).toFixed(2) + ' Mbps';
}

function backlog(bytes) {
  if (!Number.isFinite(bytes)) return '—';
  if (bytes < 1024) return bytes + ' B';
  return bytes < 1048576 ? (bytes / 1024).toFixed(1) + ' KiB' : (bytes / 1048576).toFixed(1) + ' MiB';
}

function publish() {
  stats.key_down = keyboardStats.keydown;
  stats.key_up = keyboardStats.keyup;
  stats.input_events = keyboardStats.events;
  stats.input_sent = keyboardStats.sent;
  window.consoleRDPStats = Object.freeze({ ...stats });
  byId('key-count').textContent = keyboardStats.events + ' seen · ' + keyboardStats.sent + ' sent';
  if (byId('stats').hidden) return;
  byId('endpoint').textContent = viewer ? 'Native gateway' : 'Browser · WASM';
  byId('transport').textContent = stats.transport === 'webrtc' ? 'WebRTC' : 'WebSocket';
  byId('relay-rtt').textContent = stats.relay_rtt_ms === null ? '—' : stats.relay_rtt_ms + ' ms';
  byId('rtt-label').textContent = stats.relay_live ? 'Filtered browser link' : viewer ? 'Local RDP' : 'RDP';
  byId('rdp').textContent = stats.udp ? 'TCP + UDP' :
    stats.udp_ready ? 'UDP ready' : stats.rdp_transport || (relay?.datagrams ? 'Unconfirmed' : 'TCP');
  byId('codec').textContent = stats.codec || stats.negotiated_codec || 'Negotiating…';
  byId('encoder').textContent = stats.encoder === 'hardware' ? 'Hardware' :
    stats.encoder ? stats.encoder + (stats.hardware ? ' · HW' : '') : '—';
  const rtt = stats.relay_live ? stats.filter_rtt_ms : stats.rtt_ms;
  byId('rtt').textContent = rtt ? rtt + ' ms' : '—';
  const bound = stats.delivery_kbps === 0 ? 'Last ' : stats.relay_limited ? '≥ ' : '≈ ';
  byId('link-model').textContent = stats.relay_live && stats.filter_kbps ?
    bound + bitrate(stats.filter_kbps) + ' · ' + stats.confidence_pct + '%' : '—';
  byId('forecast').textContent = stats.relay_live ? stats.forecast_ms + ' ms' : '—';
  byId('present').textContent = Number.isFinite(stats.present_ms) ? stats.present_ms + ' ms' : '—';
  byId('decoder').textContent = stats.format ? 'WebCodecs · ' + stats.format :
    stats.tiles ? 'Progressive · WASM' : viewer ? 'Canvas' : 'WASM';
  byId('resolution').textContent = stats.width + ' × ' + stats.height;
  byId('layout').textContent = stats.capture_width && stats.capture_height ?
    stats.capture_width + ' × ' + stats.capture_height + (stats.dynamic_exact ? ' · exact' :
      stats.dynamic_reason === 'resizing' ? ' · resizing' :
      stats.dynamic_reason === 'aligned' ? ' · aligned' : ' · scaled') : '—';
  const editor = byId('typing');
  const focus = document.activeElement === editor ?
    (editor.parentElement.id === 'surface' ? 'Desktop editor' : 'Keyboard') :
    document.activeElement === canvas ? 'Canvas' : 'Other';
  byId('key-focus').textContent = focus;
  byId('key-events').textContent = stats.key_down + ' · ' + stats.key_up;
  byId('input-events').textContent = String(stats.input_events);
  byId('input-delivery').textContent = stats.input_sent + ' · ' + (stats.key_presses ?? '—');
  byId('fps').textContent = stats.fps + ' fps';
  byId('rate').textContent = stats.mbps.toFixed(2) + ' Mbps';
  byId('send-target').textContent = bitrate(stats.target_kbps);
  byId('relay-backlog').textContent = backlog(stats.relay_queue_bytes);
  byId('frame-ack').textContent = Number.isFinite(stats.ack_ms) ? stats.ack_ms + ' ms' : '—';
  byId('relay-budget').textContent = stats.relay_limit_kbps === 0 ? 'Auto' : bitrate(stats.relay_limit_kbps);
}

function state(code, text) {
  if (finished) return;
  document.body.dataset.state = stats.state = code;
  if (code !== 'connecting') {
    byId('desktop-name').textContent = '';
    byId('desktop-name').hidden = true;
  }
  byId('status').textContent = text;
  controls.hidden = code !== 'connected';
  publish();
}

async function end(message, failed = false, retry = true) {
  if (finished) return cleanup;
  devices?.close();
  releaseKeys?.();
  if (stopTimer) state('disconnected', 'Disconnected from the desktop.');
  else state(failed ? 'error' : 'disconnected', message);
  finished = true;
  clearTimeout(stopTimer);
  clearTimeout(startupTimer);
  display.close();
  stopStats?.();
  client?._web_stop();
  cleanup = relay?.close();
  client?._web_eof();
  if (receivePtr) client._free(receivePtr);
  receivePtr = 0;
  canvas.width = 0;
  scratch = image = null;
  await cleanup;
  byId('reconnect').hidden = !retry;
  if (failed && retry && !stopTimer && !viewer) offerViewer();
}

function reload() {
  const url = new URL(location.href);
  url.search = query.toString();
  url.hash = token;
  history.replaceState(null, '', url);
  location.reload();
}

// A retry creates a new RDP connection and can change the physical layout.
// Never loop through codecs on a live desktop without a user gesture.
function offerFallback(label, options) {
  const button = byId('fallback');
  button.textContent = label;
  button.onclick = () => {
    for (const [name, value] of Object.entries(options)) query.set(name, value);
    reload();
  };
  button.hidden = false;
}

function offerViewer() {
  offerFallback('Use lightweight viewer', { mode: 'viewer-ws' });
}

async function decoderFailed(name, reason = 'decoder-error') {
  if (finished || stopTimer) return;
  relay.diagnostic(reason);
  const format = name?.startsWith('hvc') ? 'HEVC' : name ? 'H.264' : 'video';
  await end(reason === 'decoder-timeout' ? 'The ' + format + ' decoder timed out.' :
    'This browser could not display the ' + format + ' frame.', true);
  if (viewer && codec !== 'progressive') {
    const avc = format === 'HEVC' && codec === 'auto';
    offerFallback(avc ? 'Try H.264' : 'Try Progressive', { codec: avc ? 'h264' : 'progressive' });
  }
}

async function tileFailed() {
  if (finished || stopTimer || !tiles) return;
  relay.diagnostic('tile-error');
  await end('The browser could not decode a desktop tile.', true);
  offerFallback('Decode tiles on the host', { tiles: 'off' });
}

function toggle(show) {
  byId('tools').hidden = !show;
  byId('toggle').setAttribute('aria-expanded', String(show));
  if (!show && !finished && document.activeElement !== byId('typing')) canvas.focus({ preventScroll: true });
}

byId('toggle').onclick = () => toggle(byId('tools').hidden);
function showStats(show) {
  const panel = byId('stats');
  panel.hidden = !show;
  byId('stats-button').setAttribute('aria-expanded', String(show));
  toggle(false);
  focusSession();
  publish();
}
function focusSession() {
  if (document.activeElement === byId('typing')) return;
  const target = byId('key-panel').classList.contains('open') ? byId('typing') : canvas;
  target.focus({ preventScroll: true });
}
byId('stats-button').onclick = () => showStats(byId('stats').hidden);
byId('close-stats').onclick = () => showStats(false);
byId('more-stats').onclick = () => {
  const extra = byId('extra-stats');
  extra.hidden = !extra.hidden;
  byId('more-stats').setAttribute('aria-expanded', String(!extra.hidden));
  focusSession();
};
byId('stats').addEventListener('mousedown', event => event.preventDefault());
byId('disconnect').onclick = () => {
  // Let FreeRDP send its disconnect before closing the underlying channels.
  // Shadow can then restore the local desktop without a reconnect grace period.
  if (finished || stopTimer) return;
  relay.diagnostic('user-close');
  devices?.close();
  releaseKeys?.();
  state('disconnecting', 'Disconnecting…');
  stopTimer = setTimeout(() => end(), 1500);
  client._web_stop();
};
byId('reconnect').onclick = reload;
const root = document.documentElement;
byId('fullscreen').hidden = !(document.fullscreenEnabled || document.webkitFullscreenEnabled);
byId('fullscreen').onclick = async () => {
  toggle(false);
  try {
    if (document.fullscreenElement || document.webkitFullscreenElement)
      await (document.exitFullscreen || document.webkitExitFullscreen).call(document);
    else await (root.requestFullscreen || root.webkitRequestFullscreen).call(root);
  } catch { /* The browser can decline fullscreen without interrupting RDP. */ }
};
byId('surface').addEventListener('pointerdown', () => { if (!byId('tools').hidden) toggle(false); });
window.addEventListener('pagehide', () => {
  devices?.close();
  relay?.diagnostic('pagehide');
  end('Disconnected from the desktop.');
});
window.addEventListener('error', () => relay?.diagnostic('page-error'));
window.addEventListener('unhandledrejection', () => relay?.diagnostic('page-error'));

function webResize(w, h) {
  if (finished || w <= 0 || h <= 0 || w > 8192 || h > 8192 || w * h > 16777216) return;
  canvas.width = stats.width = w;
  canvas.height = stats.height = h;
  display.fit();
  publish();
}

function webPaint(x, y, w, h, stride, ptr, heap = client.HEAPU8) {
  if (finished || w <= 0 || h <= 0 || x < 0 || y < 0 || x + w > canvas.width || y + h > canvas.height) return;
  // ImageData does not accept shared WASM memory. Copy just the dirty rows
  // while the worker holds the GDI surface and reuse one packed backing store.
  const row = w * 4, size = row * h;
  if (ptr < 0 || stride < row || ptr + (h - 1) * stride + row > heap.length) return;
  if (image?.width !== w || image.height !== h) {
    if (!scratch || scratch.length < size) scratch = new Uint8ClampedArray(size);
    image = new ImageData(scratch.subarray(0, size), w, h);
  }
  if (stride === row) scratch.set(heap.subarray(ptr, ptr + size));
  else for (let i = 0; i < h; i++, ptr += stride) scratch.set(heap.subarray(ptr, ptr + row), i * row);
  context.putImageData(image, x, y);
  if (viewer) stats.tiles = true;
  painted(viewer ? 'Progressive' : '');
}

function painted(codec) {
  if (finished) return;
  if (codec && (codec !== 'Progressive' || !stats.format)) stats.codec = codec;
  if (++stats.paints === 1) {
    clearTimeout(startupTimer);
    state('connected', '');
    releaseKeys = enableInput(client, canvas, byId('typing'), byId('keyboard'), () => toggle(false), keyboardStats);
    display.connected();
  }
}

function webCursor(w, h, x, y, ptr) {
  if (finished) return;
  if (w <= 0 || h <= 0 || w > 128 || h > 128) {
    byId('surface').style.cursor = w === 0 ? 'none' : 'default';
    return;
  }
  const cursor = document.createElement('canvas');
  cursor.width = w;
  cursor.height = h;
  const pixels = viewer ? new Uint8ClampedArray(ptr.buffer, ptr.byteOffset, w * h * 4) :
    new Uint8ClampedArray(client.HEAPU8.slice(ptr, ptr + w * h * 4).buffer);
  cursor.getContext('2d').putImageData(new ImageData(pixels, w, h), 0, 0);
  byId('surface').style.cursor = 'url(' + cursor.toDataURL() + ') ' + x + ' ' + y + ', default';
}

function webStatus(code, text) {
  if (code === 'disconnected' || code === 'error') {
    if (!stopTimer) relay.diagnostic(code === 'error' ? (viewer ? 'viewer-error' : 'rdp-error') : 'rdp-eof');
    end(text || 'The RDP session ended.', code === 'error' || (!stopTimer && !viewer));
  } else if (!stats.paints) state('connecting', code === 'connected' ? 'Waiting for the first frame…' : text);
}

function webStats(json) {
  if (finished) return;
  const info = typeof json === 'string' ? JSON.parse(json) : json;
  stats.codec = info.codec;
  stats.frames = info.frames;
  publish();
}

function startStats() {
  let timer, polling = false, previous = 0, last = 0, rx = 0;
  let frameAt = performance.now(), frames = 0;

  function schedule(ms) {
    clearTimeout(timer);
    if (!finished && !stopTimer && !polling && !document.hidden) timer = setTimeout(poll, ms);
  }
  async function poll() {
    if (finished || stopTimer || document.hidden) return;
    polling = true;
    const sent = performance.now();
    let period = 1000;
    try {
      const { sample, report, http, total } = await relay.stats(
        viewer ? client.decodeQueue : undefined, viewer ? client.takePresentation() : undefined);
      if (finished || stopTimer) return;
      stats.relay_rtt_ms = http;
      stats.http_total_ms = total;
      for (const field of ['ice_rtt_ms', 'ice_age_ms', 'arrival_samples', 'arrival_gap_ms',
                           'arrival_jitter_ms', 'present_samples', 'present_ms'])
        stats[field] = sample[field] ?? null;
      stats.sample_ms = sample.sample_ms;
      stats.received = sample.received;
      stats.datagrams = sample.datagrams;
      stats.decode_queue = sample.decode_queue ?? null;
      for (const field of ['tcpRx', 'tcpTx', 'udpRx', 'udpTx', 'uptime', 'udp_gfx', 'udp_ready',
                           'udp_media', 'udp_camera', 'udp_mic', 'udp_speaker',
                           'rdp_transport', 'negotiated_codec', 'encoder', 'hardware', 'rtt_ms',
                           'capture_width', 'capture_height', 'requested_width', 'requested_height',
                           'dynamic_exact', 'dynamic_reason', 'resize_ms', 'key_presses', 'probe_ms',
                           'target_kbps', 'relay_queue_bytes', 'ack_ms', 'relay_limit_kbps',
                           'relay_live', 'filter_kbps', 'filter_rtt_ms', 'pressure', 'safe_kbps',
                           'forecast_ms', 'confidence_pct', 'delivery_kbps', 'relay_sctp_ms',
                           'relay_cwnd', 'relay_rwnd', 'relay_buffered', 'relay_limited']) {
        if (field in report) stats[field] = report[field];
      }
      // An open channel or a UDP handshake alone does not carry desktop frames.
      stats.udp = stats.udp_gfx > 0;
      // Use bytes delivered at the browser, including datagrams. Keep about
      // a second of observations for display even when feedback is faster.
      const delivered = sample.received + sample.datagrams;
      const elapsed = Math.max(1, sample.sample_ms - last);
      if (!last || elapsed >= 900) {
        stats.mbps = (delivered - rx) * 8 / (elapsed * 1000);
        rates.push(stats.mbps);
        if (rates.length > 23) rates.shift();
        const scale = 13 / Math.max(0.01, ...rates);
        byId('traffic').firstElementChild.setAttribute('d', rates.map((rate, i) =>
          'M' + (67 - (rates.length - 1 - i) * 3) + ' 14v-' + Math.max(1, Math.round(rate * scale))).join(''));
        last = sample.sample_ms;
        rx = delivered;
      }
      const now = performance.now();
      if (now - frameAt >= 900) {
        stats.fps = Math.round((stats.frames - frames) * 1000 / (now - frameAt));
        frameAt = now;
        frames = stats.frames;
      }
      // Feed back more often during motion over slower links or pressure.
      // Healthy LANs and idle desktops keep the normal one-second cadence.
      const busy = delivered - previous >= 8192;
      const backedUp = report.relay_queue_bytes >= 262144 || sample.decode_queue >= 131072;
      if (backedUp || (busy && (sample.ice_rtt_ms ?? http) >= 35)) period = 350;
      previous = delivered;
      devices?.feedback(report);
      publish();
    } catch { /* Telemetry is optional. */ }
    finally {
      polling = false;
      schedule(Math.max(100, period - (performance.now() - sent)));
    }
  }

  const visibility = () => {
    relay.resetTimings();
    if (viewer) client.resetPresentation();
    schedule(100);
  };
  document.addEventListener('visibilitychange', visibility);
  stopStats = () => {
    clearTimeout(timer);
    document.removeEventListener('visibilitychange', visibility);
  };
  schedule(350);
}

function receive(udp, bytes) {
  if (finished) return;
  if (viewer) return client.receive(bytes);
  if (!receivePtr) return;
  if (udp && bytes.length > 2048) return;
  for (let i = 0; i < bytes.length; i += 16384) {
    const chunk = bytes.subarray(i, i + 16384);
    client.HEAPU8.set(chunk, receivePtr);
    client._web_receive(Number(udp), receivePtr, chunk.length);
  }
}

async function probe(name, hardware) {
  if (codec === 'progressive' || typeof VideoDecoder !== 'function' ||
      typeof EncodedVideoChunk !== 'function') return false;
  const [codedWidth, codedHeight] = display.fit() || [1920, 1080];
  for (const hardwareAcceleration of ['prefer-hardware', 'no-preference']) {
    try {
      const support = await VideoDecoder.isConfigSupported({
        codec: name, codedWidth, codedHeight, hardwareAcceleration, optimizeForLatency: true
      });
      if (support.supported) {
        hardware[name.slice(0, 4)] = hardwareAcceleration === 'prefer-hardware';
        return true;
      }
    } catch { /* Try the browser default, then Progressive. */ }
  }
  return false;
}

// A failed streaming fetch can strand Emscripten's worker bootstrap. Load
// once before creating the pool and retry incomplete transfers on a lossy link.
async function fetchClient() {
  for (let attempt = 0; attempt < 3; attempt++) {
    const abort = new AbortController();
    const timer = setTimeout(() => abort.abort(), 14000);
    try {
      const response = await fetch('freerdp.wasm', { signal: abort.signal, redirect: 'error' });
      if (!response.ok) throw new Error('WASM download failed');
      const bytes = new Uint8Array(await response.arrayBuffer());
      if (bytes.length < 8 || bytes[0] || bytes[1] !== 97 || bytes[2] !== 115 || bytes[3] !== 109)
        throw new Error('Invalid WASM asset');
      return bytes;
    } catch (error) {
      if (attempt === 2 || finished) throw error;
      state('connecting', 'Retrying the client download…');
    } finally { clearTimeout(timer); }
  }
}

function loadScript(url) {
  return new Promise((resolve, reject) => {
    const script = document.createElement('script');
    script.src = url;
    script.onload = resolve;
    script.onerror = reject;
    document.head.append(script);
  });
}

// A desktop-mode iPad can send the same HTTP user agent as a Mac.
// Send only a coarse hint, never a build number or device identifier.
function browserHints() {
  const ua = navigator.userAgent;
  const ipad = /iPad/.test(ua) || (navigator.platform === 'MacIntel' && navigator.maxTouchPoints > 1);
  const os = ipad ? 'ipados' : /iPhone|iPod/.test(ua) ? 'ios' : undefined;
  const browser = /FxiOS|Firefox\//.test(ua) ? 'firefox' :
    /EdgiOS|Edg\//.test(ua) ? 'edge' : /CriOS/.test(ua) ? 'chrome' : undefined;
  return { browser, os };
}

// Keep both full-client WASM assets off the viewer's request path.
async function wasmClient(callbacks) {
  const [wasmBinary] = await Promise.all([fetchClient(), loadScript('freerdp.js')]);
  return createFreeRDP({ ...callbacks, wasmBinary,
    onAbort: () => {
      relay.diagnostic('wasm-abort');
      end('The WebAssembly client stopped.', true);
    } });
}

async function viewerClient(callbacks) {
  const { Viewer } = await import('./viewer.js');
  return new Viewer({
    ...callbacks, context, painted, loadScript, tileFailed, tiles,
    frame: () => { stats.frames++; }
  });
}

// Run alongside codec probes and the viewport settling delay. Keep
// identifying information out of the public HTML, URL and link stats.
async function identifyDesktop(link) {
  try {
    const { user, host } = await link.request('desktop', {}, AbortSignal.timeout(3500));
    if (link !== relay || finished || stats.state !== 'connecting' || !user || !host) return;
    const label = byId('desktop-name');
    label.textContent = user + '@' + host;
    label.hidden = false;
  } catch (error) {
    // An invalid phrase must consume only one attempt. The label itself
    // is optional if this is an older relay or the lookup timed out.
    if (error.access) return error;
  }
}

async function start() {
  if (!isSecureContext)
    return end('Use a trusted HTTPS link or localhost.', true, false);
  if (!viewer && (!window.crossOriginIsolated || typeof SharedArrayBuffer !== 'function')) {
    offerViewer();
    return end('This browser does not provide the shared memory needed by the full RDP client.', true, false);
  }
  if (!context || (viewer && typeof DecompressionStream !== 'function'))
    return end('This browser lacks canvas or compressed image support. Update the browser and try again.', true);
  startupTimer = setTimeout(() => {
    relay?.diagnostic('startup-timeout');
    end('Timed out waiting for the desktop.', true);
  }, 45000);
  const webHardware = {};
  relay = new Relay(token, receive, (udp, cause) => {
    if (udp) client._web_udp_eof();
    else end(({
      'rtc-failed': 'WebRTC lost the network connection.',
      'stream-closed': 'The WebRTC stream closed unexpectedly.',
      'stream-error': 'The WebRTC data channel failed.',
      'send-failed': 'The browser could no longer send desktop input.',
      'queue-full': 'The browser could not drain its send queue.'
    })[cause] || 'Lost the connection to the desktop.', true);
  });
  const identity = identifyDesktop(relay);
  const callbacks = {
    webDevice: (...args) => devices?.receive(...args),
    webFullRange: fullRange, webHardware, webPaint, webResize, webCursor, webStatus, webStats,
    webSend: (udp, bytes) => relay.send(udp, bytes),
    webDiagnostic: code => relay.diagnostic(code),
    webDecoder: (name, format, preference) => {
      stats.format = format || 'VideoFrame';
      stats.preference = preference;
    },
    webDecoderError: decoderFailed
  };
  const [module, avc, hevc, support] = await Promise.all([
    viewer ? viewerClient(callbacks) : wasmClient(callbacks),
    probe('avc1.42e01f', webHardware),
    codec === 'auto' && probe('hvc1.1.6.L93.B0', webHardware),
    import('./devices.js').then(async m => ({ ...m, avc: await m.cameraAvcSupported() })).catch(() => null)
  ]);
  if (finished) return;
  client = module;
  if (!viewer) {
    receivePtr = client._malloc(16384);
    if (!receivePtr) return end('Could not allocate the receive buffer.', true);
  }
  state('connecting', 'Opening the desktop link…');
  const [requested, denied] = await Promise.all([display.initialSize(), identity]);
  if (denied) throw denied;
  if (finished || !requested) return;
  const [width, height] = requested;
  const transport = mode === 'auto' ? 'viewer-auto' : mode === 'viewer-ws' || mode === 'websocket' ? 'websocket' :
    mode === 'udp' ? 'auto' : 'stream';
  const offer = browserHints();
  if (support) Object.assign(offer, { devices: true, camera_avc: support.avc });
  if (viewer) Object.assign(offer, { viewer, width, height, avc, hevc, tiles });
  const target = await relay.connect(transport, offer);
  if (finished) return;
  stats.transport = relay.pc ? 'webrtc' : 'websocket';
  if (support && target.devices)
    devices = support.connectDevices({ viewer, client, relay, stats, focusSession });
  if (viewer) return startStats();
  const flags = (avc ? 1 : 0) | (hevc ? 2 : 0) | (relay.datagrams ? 4 : 0) |
    (devices ? 8 : 0) | (devices && support.avc ? 16 : 0);
  const ok = client.ccall('web_start', 'number',
    ['number', 'number', 'number', 'string', 'string', 'string', 'number', 'string', 'string'],
    [...requested, flags, target.username, target.password, target.hostname, target.port, target.sha256,
      target.log_level || '']);
  if (!ok) {
    relay.diagnostic('wasm-start');
    return end('Could not start the RDP session.', true);
  }
  startStats();
}

// Opening just the host allows entry without putting the phrase in a URL.
// The field has no name and the form never performs a browser submission.
function join(message = 'Enter the four words from the sharing computer.') {
  token = '';
  state('waiting', message);
  const form = byId('join');
  const input = byId('words');
  form.hidden = false;
  form.onsubmit = event => {
    event.preventDefault();
    const words = input.value.trim().toLowerCase().split(/[\s-]+/);
    if (words.length !== 4 || !words.every(word => /^[a-z]{3,9}$/.test(word))) {
      state('waiting', 'Enter four words separated by spaces or hyphens.');
      return;
    }
    token = words.join('-');
    input.value = '';
    input.blur();
    form.hidden = true;
    // A rejected full-client offer may already have WebAssembly threads.
    // Reload on a manual retry so they finish before creating another pool.
    if (!viewer && client) return reload();
    state('connecting', 'Opening the desktop link…');
    connect();
  };
}

async function connect() {
  try {
    await start();
  } catch (error) {
    if (error.access && !finished && !relay?.session) {
      clearTimeout(startupTimer);
      await relay?.close();
      relay = null;
      if (viewer) client = null;
      return join(error.message);
    }
    await end(error.refused ? error.message : 'Connection failed. Check the launcher and try again.', true);
  }
}

if (token) connect();
else join();
