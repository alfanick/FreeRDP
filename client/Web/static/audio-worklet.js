// SPDX-License-Identifier: Apache-2.0
// No device access or network I/O in this thread. The playback clock runs
// independently of graphics. Capture and playback use separate audio nodes.
class ConsoleAudio extends AudioWorkletProcessor {
  constructor({ processorOptions }) {
    super();
    this.capture = processorOptions.capture;
    this.dropped = 0;
    this.stopped = false;
    this.used = 0;
    this.queue = new Float32Array(this.capture ? 960 : 2 * 7200);
    this.out = 0;
    this.playing = false;
    this.peak = 0;
    this.report = 0;
    this.port.onmessage = ({ data }) => {
      if (!data) {
        this.stopped = true;
        this.queue.fill(0);
      } else if (this.capture) {
        this.out--;
      } else {
        // 150 ms hard limit. On a burst, discard old audio first.
        if (this.used + data.length > this.queue.length) {
          const skip = this.used + data.length - this.queue.length;
          this.out = (this.out + skip) % this.queue.length;
          this.used -= skip;
          this.dropped++;
        }
        const start = (this.out + this.used) % this.queue.length;
        const split = Math.min(data.length, this.queue.length - start);
        this.queue.set(data.subarray(0, split), start);
        this.queue.set(data.subarray(split), 0);
        this.used += data.length;
      }
    };
  }

  process(inputs, outputs) {
    if (this.stopped) return false;
    if (this.capture) {
      const input = inputs[0][0];
      if (!input) return true;
      for (let i = 0; i < input.length; i++) {
        this.queue[this.used++] = input[i];
        if (this.used < 960) continue;
        // No more than six outstanding 20 ms chunks if the UI stalls.
        if (this.out < 6) {
          const pcm = this.queue.slice();
          this.port.postMessage({ pcm, at: currentTime, drops: this.dropped }, [pcm.buffer]);
          this.out++;
          this.dropped = 0;
        } else this.dropped++;
        this.used = 0;
      }
      return true; // The microphone node never writes to its output.
    }
    const [left, right] = outputs[0];
    if (!this.playing && this.used >= 2 * 1920) this.playing = true; // Prime with 40 ms.
    if (this.playing) {
      for (let i = 0; i < left.length; i++) {
        if (!this.used) {
          this.playing = false;
          break;
        }
        left[i] = this.queue[this.out++];
        right[i] = this.queue[this.out++];
        this.peak = Math.max(this.peak, Math.abs(left[i]), Math.abs(right[i]));
        if (this.out === this.queue.length) this.out = 0;
        this.used -= 2;
      }
    }
    if (currentFrame >= this.report) {
      this.report = currentFrame + sampleRate / 4;
      this.port.postMessage({ queue: Math.round(this.used / 96), drops: this.dropped, peak: this.peak });
      this.peak = 0;
    }
    return true;
  }
}

registerProcessor('console-rdp-audio', ConsoleAudio);
