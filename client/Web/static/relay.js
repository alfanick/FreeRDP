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

export class Relay {
  constructor(token, receive, closed) {
    this.token = token;
    this.receive = receive;
    this.closed = closed;
    this.queue = [];
    this.queued = 0;
  }

  async request(path, body) {
    const closing = path === 'close';
    const response = await fetch('/api/' + path, {
      method: 'POST',
      headers: { Authorization: 'Bearer ' + this.token, 'Content-Type': 'application/json' },
      body: JSON.stringify(body),
      redirect: 'error',
      cache: 'no-store',
      keepalive: closing
    });
    if (!response.ok) {
      const error = new Error(response.status === 409 ? 'The desktop already has a web client.' :
        [401, 403].includes(response.status) ? 'Open the full link printed by run_web.' :
        'The relay could not open the desktop. Check run_web.');
      error.refused = response.status < 500;
      throw error;
    }
    if (!closing) return response.json();
  }

  async connect(mode, options = {}) {
    if (mode !== 'websocket' && window.RTCPeerConnection) {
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
    this.stream = new WebSocket(url);
    this.listen(this.stream, false);
    await waitFor(this.stream, 'open', () => this.stream.readyState === WebSocket.OPEN, 10000);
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
      if (!this.stopped && data instanceof ArrayBuffer) this.receive(udp, new Uint8Array(data));
    };
  }

  // Send only fixed categories, never an exception, browser URL or input.
  diagnostic(code) {
    if (this.reported || !this.session || this.stopped) return;
    this.reported = true;
    fetch('/api/diagnostic', {
      method: 'POST', headers: { Authorization: 'Bearer ' + this.token,
        'X-RDP-Session': this.session, 'Content-Type': 'text/plain' },
      body: code, keepalive: true, redirect: 'error', cache: 'no-store'
    }).catch(() => {});
  }

  fail(udp, cause) {
    if (!this.stopped) {
      this.diagnostic(cause);
      this.closed(udp);
    }
  }

  // transport.c has already copied from shared WASM memory before calling webSend.
  send(udp, bytes) {
    const channel = udp ? this.datagrams : this.stream;
    if (this.stopped || !channel) return false;
    try {
      if (udp) {
        if (channel.bufferedAmount < HIGH_WATER) channel.send(bytes);
        return true; // congestion drops whole datagrams, never stream fragments
      }
      if (this.queued + bytes.length > MAX_QUEUE) {
        queueMicrotask(() => this.fail(false, 'queue-full'));
        return false;
      }
      for (let i = 0; i < bytes.length; i += CHUNK) {
        const chunk = bytes.subarray(i, i + CHUNK);
        if (!this.queued && channel.bufferedAmount < HIGH_WATER) channel.send(chunk);
        else {
          this.queue.push(chunk);
          this.queued += chunk.length;
        }
      }
      if (this.queued && !this.timer) this.drain();
      return true;
    } catch {
      queueMicrotask(() => this.fail(udp, 'send-failed'));
      return false;
    }
  }

  drain() {
    try {
      while (this.queued && this.stream.bufferedAmount < HIGH_WATER) {
        const chunk = this.queue.shift();
        this.stream.send(chunk);
        this.queued -= chunk.length;
      }
      this.timer = this.queued ? setTimeout(() => this.drain(), 8) : 0;
    } catch {
      this.fail(false, 'send-failed');
    }
  }

  stats() {
    return this.request('stats', { session: this.session });
  }

  async release() {
    clearTimeout(this.timer);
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
