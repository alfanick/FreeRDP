// SPDX-License-Identifier: Apache-2.0
// The relay transports RDP bytes. Browser WebRTC and RDP multitransport
// are separate layers. Only the second data channel carries RDP datagrams.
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

  async connect(mode) {
    if (mode !== 'websocket' && window.RTCPeerConnection) {
      try {
        return await this.rtc(mode === 'auto');
      } catch (error) {
        await this.release();
        if (error.refused || this.stopped) throw error;
      }
    }
    const offer = await this.request('offer', { type: 'websocket' });
    this.session = offer.session;
    if (this.stopped) return this.release();
    const url = new URL('/api/ws', location.href);
    url.protocol = location.protocol === 'https:' ? 'wss:' : 'ws:';
    this.stream = new WebSocket(url);
    this.stream.binaryType = 'arraybuffer';
    await waitFor(this.stream, 'open', () => this.stream.readyState === WebSocket.OPEN, 10000);
    this.stream.send(this.session);
    this.install(this.stream, false);
    return offer;
  }

  async rtc(udp) {
    const pc = this.pc = new RTCPeerConnection({ iceServers: [] });
    const stream = this.stream = pc.createDataChannel('rdp', { ordered: true });
    if (udp) this.datagrams = pc.createDataChannel('rdp-udp', { ordered: false, maxRetransmits: 0 });
    await pc.setLocalDescription(await pc.createOffer());
    await waitFor(pc, 'icegatheringstatechange', () => pc.iceGatheringState === 'complete', 5000);
    const offer = await this.request('offer', { type: 'offer', sdp: pc.localDescription.sdp });
    this.session = offer.session;
    if (this.stopped) return this.release();
    await pc.setRemoteDescription(offer.answer);
    await Promise.all([stream, this.datagrams].filter(Boolean).map(channel =>
      waitFor(channel, 'open', () => channel.readyState === 'open', 10000)));
    this.install(stream, false);
    if (this.datagrams) this.install(this.datagrams, true);
    pc.onconnectionstatechange = () => { if (pc.connectionState === 'failed') this.fail(); };
    return offer;
  }

  install(channel, udp) {
    channel.binaryType = 'arraybuffer';
    channel.onmessage = ({ data }) => {
      if (!this.stopped && data instanceof ArrayBuffer) this.receive(udp, new Uint8Array(data));
    };
    channel.onerror = channel.onclose = () => this.fail(udp);
  }

  fail(udp = false) {
    if (!this.stopped) this.closed(udp);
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
      if (this.queued + bytes.length > MAX_QUEUE) throw new Error('Stream backpressure');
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
      queueMicrotask(() => this.fail(udp));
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
      this.fail();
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
