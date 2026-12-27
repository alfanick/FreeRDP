// SPDX-License-Identifier: Apache-2.0
import { createAudio } from './audio.js';
import { createCamera } from './camera.js';
import { createClipboard } from './clipboard.js';
export { cameraAvcSupported } from './camera.js';

// A watch can be cancelled on hide, unlike getCurrentPosition. Each approval
// owns exactly one watch and one RDP request, even with persistent OS permission.
export function createLocation({ send, state }) {
  let request;
  function stop(reason) {
    const old = request;
    request = undefined;
    clearTimeout(old?.timer);
    if (old?.watch != null) navigator.geolocation.clearWatch(old.watch);
    state('location', reason ? 'unavailable' : 'idle', reason);
  }
  function receive(op, id) {
    if (op === 49 && request?.id === id) stop();
    if (op !== 48 || !id || request?.id === id) return;
    stop();
    if (document.hidden) return;
    request = { id, timer: setTimeout(() => {
      if (request?.id === id) stop(request.watch == null ? '' : 'Location request timed out.');
    }, 17000) };
    state('location', 'pending');
  }
  function approve() {
    const current = request;
    if (!current || current.watch != null || document.hidden) return;
    state('location', 'starting');
    const fail = error => {
      if (request !== current) return;
      if (error?.code === 1 || error?.name === 'NotAllowedError')
        stop('Location denied. Check permission for this site and the browser app.');
      else if (error?.code === 3) stop('Location request timed out.');
      else stop('No location fix available.');
    };
    try {
      if (!navigator.geolocation?.watchPosition)
        return stop('Location is unavailable in this browser.');
      const when = Date.now();
      current.watch = navigator.geolocation.watchPosition(({ coords, timestamp }) => {
        if (request !== current || document.hidden || timestamp < when) return;
        const {latitude: lat, longitude: lon, altitude: alt} = coords;
        if (!Number.isFinite(lat) || !Number.isFinite(lon) || Math.abs(lat) > 90 || Math.abs(lon) > 180)
          return fail();
        const bytes = new Uint8Array(20);
        const v = new DataView(bytes.buffer);
        v.setFloat64(0, lat, true);
        v.setFloat64(8, lon, true);
        v.setInt32(16, Number.isFinite(alt) && alt >= -12000 && alt <= 100000 ? Math.round(alt) : 0, true);
        stop();
        send(50, current.id, bytes);
      }, fail, { maximumAge: 0, enableHighAccuracy: true, timeout: 12000 });
    } catch (error) { fail(error); }
  }
  return { receive, approve, stop, deny: stop, close: stop };
}

const el = id => document.getElementById(id);
const names = { camera: 'Camera', mic: 'Microphone', location: 'Location' };
const lanes = ['audio', 'camera', 'transfer'];

export function connectDevices({ viewer, client, relay, stats, focusSession }) {
  const sockets = [], cards = {}, states = {};
  const handlers = { send, state, stats: values => Object.assign(stats, values) };
  const audio = createAudio(handlers), camera = createCamera(handlers);
  const clipboard = createClipboard(handlers), geo = createLocation(handlers);
  const sources = { camera, mic: audio, location: geo };
  const events = new AbortController();
  let closed = false, autoSound = true, oldBytes = 0, last = performance.now();

  function send(op, id, bytes) {
    if (closed) return false;
    if (viewer) {
      const ws = sockets[Math.min(op >> 4, 2)];
      if (ws?.readyState !== WebSocket.OPEN ||
          (op === 6 && ws.bufferedAmount > 8192) || (op === 18 && ws.bufferedAmount > 262144) ||
          ws.bufferedAmount > (10 << 20)) return false;
      const b = new Uint8Array(bytes.length + 5);
      b[0] = op;
      new DataView(b.buffer).setUint32(1, id, true);
      b.set(bytes, 5);
      ws.send(b);
      return true;
    }
    const ptr = bytes.length ? client._malloc(bytes.length) : 0;
    if (!ptr && bytes.length) return false;
    try {
      if (ptr) client.HEAPU8.set(bytes, ptr);
      return !!client._web_device_receive(op, id, ptr, bytes.length);
    } finally { if (ptr) client._free(ptr); }
  }

  function receive(op, id, bytes) {
    if (closed) return;
    const target = [audio, camera, clipboard, geo][op >> 4];
    target?.receive(op, id, bytes);
  }

  function state(name, status, reason = '') {
    if (closed) return;
    states[name] = stats[name + '_state'] = status;
    if (name === 'clipboard') {
      el('copy-result').textContent = reason || (status === 'active' ? 'Copied. Paste in the app.' : 'Copy the clipboard, then paste in the app.');
      return;
    }
    if (name === 'speaker') {
      const sound = el('sound');
      const playing = status === 'active' || status === 'starting';
      const label = playing ? 'Mute sound' : status === 'muted' ? 'Unmute sound' : 'Enable sound';
      sound.title = sound.ariaLabel = label;
      sound.classList.toggle('on', playing);
      sound.querySelector('span').hidden = status !== 'unavailable' && status !== 'idle';
      return;
    }
    cards[name]?.remove();
    const resume = el(name + '-resume');
    if (resume) resume.hidden = status !== 'paused';
    if (name === 'camera') {
      const toggle = el('toggle');
      const hint = { pending: 'Camera requested', starting: 'Camera starting', active: 'Camera active' }[status];
      toggle.dataset.camera = status;
      toggle.title = hint ? 'Session controls · ' + hint : 'Session controls';
      toggle.setAttribute('aria-label', toggle.title);
    }
    if (name === 'location') el('location-note').textContent = reason;
    else if (reason || status === 'pending') el('device-note').textContent = reason;
    if (!['active', 'starting', 'pending'].includes(status)) return;
    const card = cards[name] = document.createElement('div');
    card.className = 'request ' + status;
    const action = (label, key, handle) => {
      const btn = document.createElement('button');
      btn.textContent = label;
      btn.id = name + '-' + key;
      btn.onclick = () => {
        if (closed || document.hidden || !card.isConnected) return;
        handle();
        focusSession();
      };
      card.append(btn);
    };
    const label = names[name];
    const source = sources[name];
    if (name === 'location' && status === 'pending') {
      action('Share location once', 'approve', source.approve);
    } else if (status === 'pending') {
      const text = document.createElement('p');
      text.textContent = 'Share your ' + label.toLowerCase() +
        '? Other desktop apps can use this stream until the last app stops.';
      card.append(text);
      action('Allow once', 'approve', source.approve);
      action('Decline', 'deny', source.deny);
    } else {
      action('Stop ' + label.toLowerCase(), 'stop', source.stop);
      if (status === 'active' && name === 'camera') action('Flip', 'flip', camera.flip);
    }
    // Location polls never surface over the desktop. Camera controls stay
    // in the menu too, with only the indicator on the collapsed handle.
    el(name === 'mic' ? 'requests' : name + '-controls').append(card);
  }

  if (viewer) lanes.forEach((lane, i) => {
    const url = new URL('/api/devices/' + lane, location.href);
    url.protocol = location.protocol === 'https:' ? 'wss:' : 'ws:';
    const ws = sockets[i] = new WebSocket(url);
    ws.binaryType = 'arraybuffer';
    ws.onopen = () => ws.send(relay.session);
    ws.onmessage = ({ data }) => {
      if (!(data instanceof ArrayBuffer) || data.byteLength < 5) return;
      const v = new DataView(data);
      const op = v.getUint8(0);
      if (Math.min(op >> 4, 2) === i) receive(op, v.getUint32(1, true), new Uint8Array(data, 5));
    };
    ws.onclose = () => {
      if (closed) return;
      if (i === 0) {
        audio.close();
        el('sound').hidden = true;
      } else if (i === 1) camera.close();
      else {
        geo.stop();
        clipboard.close();
        el('to-desktop').disabled = el('from-desktop').disabled = true;
      }
      el('device-note').textContent = 'Lost the ' + lane + ' connection. Reconnect to restore it.';
    };
  });

  function bind(target, event, handler) {
    target.addEventListener(event, handler, { capture: true, signal: events.signal });
  }
  function interact(event) {
    if (document.hidden || document.body.dataset.state !== 'connected' ||
        ![el('screen'), el('typing'), document.body, document].includes(event.target)) return;
    if (!autoSound) return audio.resume();
    autoSound = false;
    audio.start();
  }
  for (const key of ['pointerup', 'touchend', 'keydown', 'click']) bind(window, key, interact);
  bind(el('sound'), 'click', () => {
    autoSound = false;
    if (['active', 'starting'].includes(states.speaker)) audio.mute();
    else audio.start();
    focusSession();
  });
  bind(el('volume'), 'input', e => audio.volume(Number(e.target.value) / 100));
  bind(el('to-desktop'), 'click', clipboard.toDesktop);
  bind(el('from-desktop'), 'click', clipboard.fromDesktop);
  for (const name of ['camera', 'mic']) {
    bind(el(name + '-resume'), 'click', () => {
      if (states[name] === 'paused' && !document.hidden) state(name, 'pending');
    });
  }
  bind(document, 'visibilitychange', () => {
    if (document.hidden) {
      audio.pause();
      camera.pause();
      clipboard.stop();
      geo.stop();
    }
  });
  el('devices').hidden = el('sharing').hidden = false;
  state('speaker', 'idle');

  function feedback(report) {
    if (closed) return;
    const now = performance.now();
    stats.device_buffered_bytes = (viewer ? sockets[1] : relay.stream)?.bufferedAmount || 0;
    if (report.camera_upload_bytes !== undefined && now > last) {
      stats.camera_upload_kbps = Math.round((report.camera_upload_bytes - oldBytes) * 8 / (now - last));
      oldBytes = report.camera_upload_bytes;
      last = now;
    }
    camera.feedback(stats);
    // Keep graphics UDP and actual per-channel media traffic distinct.
    const routes = ['speaker', 'mic', 'camera'].filter(key => stats['udp_' + key] > 0);
    el('media-route').textContent = viewer ? 'Gateway · WebSocket' :
      routes.length ? 'UDP · ' + routes.join(', ') : 'RDP stream';
    const rate = key => (stats[key + '_kbps'] || 0) + ' kbps';
    const db = stats.speaker_peak_dbfs;
    const peak = db == null ? '—' : db <= -100 ? 'silent' : db + ' dBFS';
    el('sound-info').textContent = states.speaker === 'active' ?
      rate('speaker') + ' · ' + (stats.speaker_queue_ms || 0) + ' ms · ' + peak : states.speaker;
    el('mic-info').textContent = states.mic === 'active' ? rate('mic') : states.mic || 'idle';
    el('camera-info').textContent = states.camera === 'active' ?
      (stats.camera_height || 0) + 'p · ' + (stats.camera_fps || 0) + ' fps · ' + rate('camera') :
      states.camera || 'idle';
  }
  function close() {
    if (closed) return;
    events.abort();
    for (const device of [audio, camera, geo, clipboard]) device.close();
    closed = true;
    for (const ws of sockets) ws.close();
    el('devices').hidden = el('sharing').hidden = true;
  }
  return { receive, feedback, close };
}
