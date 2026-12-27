// SPDX-License-Identifier: Apache-2.0
// Viewer commands share an ordered channel. The optional WASM client
// transports RDP bytes and can request a second channel for RDP datagrams.
const CHUNK = 16384;
const HIGH_WATER = 1024 * 1024;
const MAX_QUEUE = 8 * HIGH_WATER;

function waitFor(target, event, ready, timeout) {
  if (ready()) return Promise.resolve();
  return new Promise((resolve, reject) => {
    const check = () => { if (ready()) finish(true); };
    const fail = () => finish(false);
    const timer = setTimeout(fail, timeout);
    function finish(ok) {
      clearTimeout(timer);
      target.removeEventListener(event, check);
      target.removeEventListener('error', fail);
      target.removeEventListener('close', fail);
      if (ok) resolve();
      else reject(new Error('Transport setup timed out.'));
    }
    target.addEventListener(event, check);
    target.addEventListener('error', fail);
    target.addEventListener('close', fail);
  });
}

// Only the active pair describes this connection. There may be several
// successful or nominated pairs, including paths no longer in use.
function selectedPair(report) {
  let selected;
  for (const item of report.values()) {
    if (item.type === 'transport' && item.selectedCandidatePairId) {
      selected = report.get(item.selectedCandidatePairId);
      break;
    }
    if (item.type === 'candidate-pair' && item.selected === true) selected = item;
  }
  if (selected?.type !== 'candidate-pair' || selected.state !== 'succeeded') return;
  // RTP bitrate and loss statistics do not describe SCTP data channels.
  // Keep no candidate IDs, addresses or other identifying information.
  const seconds = selected.currentRoundTripTime;
  if (Number.isFinite(seconds) && seconds >= 0 && seconds <= 60 && selected.responsesReceived !== 0)
    return { rtt: Math.max(1, Math.round(seconds * 1000)), responses: selected.responsesReceived };
}

export class Relay {
  constructor(token, receive, closed) {
    this.token = token;
    this.receive = receive;
    this.closed = closed;
    this.delivery = { received: 0, datagrams: 0 };
    this.queue = [];
    this.queued = 0;
  }

  async request(path, body, signal) {
    const closing = path === 'close';
    const response = await fetch('/api/' + path, {
      method: 'POST',
      headers: { Authorization: 'Bearer ' + this.token, 'Content-Type': 'application/json',
        ...(body.session ? { 'X-RDP-Session': body.session } : {}) },
      body: JSON.stringify(body), signal,
      redirect: 'error',
      cache: 'no-store',
      keepalive: closing
    });
    if (!response.ok) {
      const error = new Error(response.status === 409 ? 'The desktop already has a web client.' :
        response.status === 401 ? 'The four words are incorrect or expired.' :
        response.status === 429 ? 'Too many attempts. Try again in 5 seconds.' :
        response.status === 403 ? 'Use the original desktop link.' :
        'The relay could not open the desktop. Check the launcher.');
      error.refused = response.status < 500;
      error.access = response.status === 401 || response.status === 429;
      throw error;
    }
    if (!closing) return response.json();
  }

  async connect(mode, options = {}) {
    const automatic = mode === 'viewer-auto';
    if (!automatic && mode !== 'websocket' && window.RTCPeerConnection) {
      try {
        return await this.rtc(mode === 'auto' && !options.viewer, options);
      } catch (error) {
        await this.release();
        if (error.refused || this.stopped) throw error;
      }
    }
    const offer = await this.request('offer', { type: 'websocket', ...options });
    this.session = offer.session;
    if (this.stopped) return this.release();
    const url = new URL('/api/ws', location.href);
    url.protocol = location.protocol === 'https:' ? 'wss:' : 'ws:';
    // Only a private viewer offer can authorize the alternate transport.
    // After sending the one-use key the desktop may already be live, so
    // never reconnect on a later channel failure without a user gesture.
    try {
      const stream = this.stream = new WebSocket(url);
      this.listen(stream, false);
      await waitFor(stream, 'open', () => stream.readyState === WebSocket.OPEN, 10000);
    } catch (error) {
      await this.release();
      if (this.stopped || !automatic || !options.viewer || offer.webrtc !== true ||
          !window.RTCPeerConnection) throw error;
      try {
        return await this.rtc(false, options);
      } catch (rtcError) {
        await this.release();
        throw rtcError;
      }
    }
    if (this.stopped) return;
    this.delivery.started ??= performance.now();
    this.stream.send(this.session);
    this.stream.onerror = () => this.fail(false, 'ws-error');
    this.stream.onclose = () => this.fail(false, 'ws-closed');
    return offer;
  }

  async rtc(udp, options) {
    const pc = this.pc = new RTCPeerConnection({ iceServers: [] });
    const stream = this.stream = pc.createDataChannel(options.viewer ? 'viewer-v1' : 'rdp', { ordered: true });
    // A gateway can already be sending its first frame during the open event.
    this.listen(stream, false);
    if (udp) {
      this.datagrams = pc.createDataChannel('rdp-udp', { ordered: false, maxRetransmits: 0 });
      this.listen(this.datagrams, true);
    }
    await pc.setLocalDescription(await pc.createOffer());
    await waitFor(pc, 'icegatheringstatechange', () => pc.iceGatheringState === 'complete', 5000);
    const offer = await this.request('offer', { type: 'offer', sdp: pc.localDescription.sdp, ...options });
    this.session = offer.session;
    if (this.stopped) return this.release();
    await pc.setRemoteDescription(offer.answer);
    await Promise.all([stream, this.datagrams].filter(Boolean).map(channel =>
      waitFor(channel, 'open', () => channel.readyState === 'open', 10000)));
    this.delivery.started ??= performance.now();
    stream.onerror = () => this.fail(false, 'stream-error');
    stream.onclose = () => this.fail(false, 'stream-closed');
    if (this.datagrams) {
      this.datagrams.onerror = () => this.fail(true, 'udp-error');
      this.datagrams.onclose = () => this.fail(true, 'udp-closed');
    }
    pc.onconnectionstatechange = () => { if (pc.connectionState === 'failed') this.fail(false, 'rtc-failed'); };
    return offer;
  }

  listen(channel, udp) {
    channel.binaryType = 'arraybuffer';
    channel.onmessage = ({ data }) => {
      if (this.stopped || !(data instanceof ArrayBuffer)) return;
      // The ordered WebRTC channel may already have a message while the
      // optional datagram channel is opening. Count each payload once.
      const m = this.delivery, now = performance.now();
      m.started ??= now;
      if (udp) m.datagrams += data.byteLength;
      else m.received += data.byteLength;
      // Message gaps include sender cadence, fragmentation and browser
      // scheduling. They are application diagnostics, not link jitter.
      const a = m.arrivals ??= { count: 0, longest: 0, variation: 0 };
      if (a.count) {
        const gap = now - a.last;
        a.longest = Math.max(a.longest, gap);
        if (a.count > 1) a.variation += Math.abs(gap - a.gap);
        a.gap = gap;
      }
      a.last = now;
      a.count++;
      this.receive(udp, new Uint8Array(data));
    };
  }

  // Send only fixed categories, never an exception, browser URL or input.
  diagnostic(code) {
    // An earlier recoverable resize or page error must not hide the cause
    // of a later transport failure. Keep both categories rate limited.
    const warning = code === 'resize-rejected' || code === 'page-error';
    if (!this.session || this.stopped || this.reported || (warning && this.warned)) return;
    if (warning) this.warned = true;
    else this.reported = true;
    fetch('/api/diagnostic', {
      method: 'POST', headers: { Authorization: 'Bearer ' + this.token,
        'X-RDP-Session': this.session, 'Content-Type': 'text/plain' },
      body: code, keepalive: true, redirect: 'error', cache: 'no-store'
    }).catch(() => {});
  }

  fail(udp, cause) {
    if (!this.stopped) {
      this.diagnostic(cause);
      this.closed(udp, cause);
    }
  }

  // A browser can run out of SCTP send buffer below our own watermark.
  // Retry ordered chunks in place. For UDP, let RDP handle the missing packet.
  trySend(channel, bytes) {
    if (channel.bufferedAmount >= HIGH_WATER) return false;
    try {
      channel.send(bytes);
      return true;
    } catch (error) {
      if (this.pc && channel.readyState === 'open' && error.name === 'OperationError') return false;
      throw error;
    }
  }

  // transport.c has already copied from shared WASM memory before calling webSend.
  send(udp, bytes) {
    const channel = udp ? this.datagrams : this.stream;
    if (this.stopped || !channel) return false;
    try {
      if (udp) {
        this.trySend(channel, bytes);
        return true; // congestion drops whole datagrams, never stream fragments
      }
      if (this.queued + bytes.length > MAX_QUEUE) {
        queueMicrotask(() => this.fail(false, 'queue-full'));
        return false;
      }
      for (let i = 0; i < bytes.length; i += CHUNK) {
        const chunk = bytes.subarray(i, i + CHUNK);
        if (this.queued || !this.trySend(channel, chunk)) {
          this.queue.push(chunk);
          this.queued += chunk.length;
        }
      }
      if (this.queued && !this.timer) {
        this.lastDrain = performance.now();
        this.timer = setTimeout(() => this.drain(), 8);
      }
      return true;
    } catch {
      queueMicrotask(() => this.fail(udp, 'send-failed'));
      return false;
    }
  }

  drain() {
    try {
      while (this.queued && this.trySend(this.stream, this.queue[0])) {
        this.queued -= this.queue.shift().length;
        this.lastDrain = performance.now();
      }
      if (this.queued && performance.now() - this.lastDrain >= 10000)
        return this.fail(false, 'queue-full');
      this.timer = this.queued ? setTimeout(() => this.drain(), 8) : 0;
    } catch {
      this.fail(false, 'send-failed');
    }
  }

  // getStats may be unavailable, costly or slow. Never let it delay a
  // delivery report. Keep at most one lookup per second and no ICE details.
  async refreshIce(now) {
    const m = this.delivery, pc = this.pc;
    if (!pc?.getStats || m.readingIce || now < m.nextIce) return;
    m.nextIce = now + 1000;
    m.readingIce = true;
    try {
      const pair = selectedPair(await pc.getStats());
      // Re-reading an unchanged STUN response counter supplies no new
      // timing information. Otherwise age from the browser snapshot.
      if (!pair || !Number.isSafeInteger(pair.responses) || m.responses !== pair.responses || m.ice !== pair.rtt)
        m.iceAt = now;
      m.ice = pair?.rtt;
      m.responses = pair?.responses;
    } catch { m.ice = undefined; }
    finally { m.readingIce = false; }
  }

  resetTimings() {
    // Preserve cumulative payload totals across tab suspension. Forget
    // stale timings, including lookups completing on the old object.
    const { received, datagrams, started } = this.delivery;
    this.delivery = { received, datagrams, started };
  }

  async stats(decodeQueue, presentation) {
    const sent = performance.now(), m = this.delivery;
    m.started ??= sent;
    this.refreshIce(sent);
    const sample = {
      received: m.received, datagrams: m.datagrams,
      sample_ms: Math.max(1, Math.round(sent - m.started))
    };
    if (sent - m.httpAt < 4000 && m.http <= 60000) sample.http_rtt_ms = m.http;
    if (sent - m.iceAt < 2500 && m.ice !== undefined) {
      sample.ice_rtt_ms = m.ice;
      sample.ice_age_ms = Math.round(sent - m.iceAt);
    }
    const a = m.arrivals;
    m.arrivals = undefined;
    sample.arrival_samples = a?.count ?? 0;
    if (a?.count >= 2 && a.longest <= 60000) {
      sample.arrival_gap_ms = Math.round(a.longest);
      if (a.count >= 8) sample.arrival_jitter_ms = Math.round(a.variation / (a.count - 2));
    }
    if (presentation) {
      sample.present_ms = presentation.p90;
      sample.present_samples = presentation.count;
    }
    if (Number.isSafeInteger(decodeQueue) && decodeQueue >= 0)
      sample.decode_queue = Math.min(decodeQueue, m.received, 64 << 20);

    const abort = new AbortController();
    const timer = setTimeout(() => abort.abort(), 4000);
    try {
      const report = await this.request('stats', { session: this.session, ...sample }, abort.signal);
      const now = performance.now(), elapsed = Math.max(0, now - sent);
      // Remove the relay's processing time for this response. The next
      // report carries the resulting HTTP round-trip estimate.
      const probe = Number.isFinite(report.probe_ms) ? Math.max(0, report.probe_ms) : 0;
      // Zero is reserved for missing RTT samples at the relay. Browser
      // timer quantization can hide a short, successful round trip.
      m.http = Math.max(1, Math.round(elapsed - probe));
      m.httpAt = now;
      return { sample, report, http: m.http, total: Math.round(elapsed) };
    } finally { clearTimeout(timer); }
  }

  async release() {
    clearTimeout(this.timer);
    this.timer = this.queued = this.queue.length = 0;
    this.reported = this.warned = false;
    for (const channel of [this.stream, this.datagrams]) {
      if (!channel) continue;
      channel.onerror = channel.onclose = channel.onmessage = null;
      channel.close();
    }
    if (this.pc) {
      this.pc.onconnectionstatechange = null;
      this.pc.close();
    }
    this.stream = this.datagrams = this.pc = null;
    // Start a new transport with fresh delivery measurements.
    this.delivery = { received: 0, datagrams: 0 };
    if (this.session) {
      const session = this.session;
      this.session = null;
      await this.request('close', { session }).catch(() => {});
    }
  }

  close() {
    this.stopped = true;
    return this.release();
  }
}
