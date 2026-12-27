# Browser desktop measurements

**Start with the gateway viewer over WebSocket on Wi-Fi.** It had the
lowest median key-to-pixel delay of the browser paths on the LAN profile.
The current cold client is about 107 KiB Brotli. It keeps RDP credentials,
NLA and the local RDP TLS connection on the host. The same browser path
works with a TCP-only reverse proxy.

**Try full WASM over WebSocket for high jitter.** Its 5G typing p95 was
342 ms and it kept scrolling at nearly 30 FPS. On the unstable profile
it recovered from congestion more consistently than the gateway.
This costs about 1.02 MiB Brotli and retains the additional RDP security
layer. The real RDP-UDP experiment worked but the extra datagram path
had only 4 FPS on LAN for this video workload. The comparison changes
packetization, delivery, buffering, CPU work and placement of the RDP
endpoint together. It cannot isolate the cost of encryption.

## Results

These timings and image measurements predate the iPad keyboard, viewport
and video range fixes. The still-image column reflects that earlier build.
See the focused checks below for current color accuracy.

These are medians of completed trials, including the median of the
per-run p95 values. Read [the raw scene data](results.csv) alongside the
[attempt manifest](attempts.txt). Each trial has typing, scrolling,
video and image scenes. The manifest covers the browser trials in the
table and the retries for those trials. Development iterations are
excluded.

| Client ID | Command or reference |
| --- | --- |
| xfreerdp | Native X11 client, RDP-UDP, no browser relay |
| viewer | `--mode viewer`, gateway plus WebRTC |
| viewer-ws | `--mode viewer-ws`, gateway plus WebSocket |
| stream | `--mode wasm`, full WASM on reliable WebRTC only |
| auto | `--mode udp`, full WASM with confirmed RDP-UDP graphics over WebRTC |
| websocket | `--mode websocket`, full WASM over WebSocket |

| Link | Client | Runs | Type p50 / p95 ms | Scroll FPS | Video FPS | Video Mbit/s | Image dB |
|---|---|---:|---:|---:|---:|---:|---:|
| lan | xfreerdp | 3 | 19 / 39 | 30.0 | 30.0 | 63.5 | 36.5 |
| lan | viewer | 3 | 30 / 52 | 30.0 | 25.6 | 60.7 | 31.0 |
| lan | viewer-ws | 3 | 29 / 53 | 29.8 | 24.8 | 56.1 | 31.0 |
| lan | stream | 3 | 37 / 55 | 30.0 | 25.8 | 59.6 | 32.7 |
| lan | auto | 3 | 36 / 64 | 29.4 | 4.0 | 16.9 | 32.7 |
| lan | websocket | 3 | 35 / 62 | 28.4 | 23.4 | 52.9 | 32.7 |
| 5g | xfreerdp | 3 | 164 / 327 | 14.8 | 2.2 | 6.1 | 36.5 |
| 5g | viewer | 3 | 208 / 784 | 19.0 | 2.2 | 2.2 | 30.9 |
| 5g | viewer-ws | 6 | 185 / 479 | 28.2 | 3.2 | 7.6 | 31.0 |
| 5g | stream | 3 | 195 / 499 | 17.8 | 2.8 | 1.9 | 32.0 |
| 5g | auto | 3 | 186 / 584 | 12.6 | 1.6 | 5.6 | 32.7 |
| 5g | websocket | 6 | 182 / 342 | 29.8 | 4.9 | 7.6 | 32.6 |
| unstable | xfreerdp | 3 | 239 / 718 | 11.0 | 1.6 | 4.8 | 36.5 |
| unstable | viewer | 3 | 431 / 1631 | 14.2 | 3.2 | 2.7 | 30.9 |
| unstable | viewer-ws | 3 | 429 / 1690 | 22.4 | 4.6 | 12.2 | 31.0 |
| unstable | stream | 3 | 1015 / 2571 | 12.8 | 5.2 | 3.4 | 31.9 |
| unstable | auto | 3 | 336 / 1229 | 10.2 | 1.2 | 5.0 | 32.7 |
| unstable | websocket | 3 | 163 / 551 | 23.0 | 5.6 | 12.1 | 32.6 |

### What changed on the second pass

The original gateway expanded Progressive into RGBA and compressed it
again. One 5G run took 2.63 s at the median keystroke. Passing the
compressed tiles through directly reduced the bytes needed for text.
Presenting a scroll copy before the matching tile arrived also caused
partially visible frames. The current viewer stages drawing until the
frame boundary. All included viewer scroll trials measured zero sustained
marker mismatch. The deterministic [atomic presentation regression](atomic.cjs)
delays each part of a frame separately.

Loading the decoder on the first tile still penalized typing after
video. Starting that work during negotiation reduced the gateway
WebSocket 5G typing p95 from 1,127 to 532 ms in the first three-run
comparison. There is still significant run-to-run variation.

The two WebSocket paths received a second, paired 5G check. Three
trials each ran side by side without the rest of the matrix. The
following numbers are the medians of those trials alone. The main
table includes all six for each of those two combinations.

| 5G retest | Launch to first server frame | Type p50 / p95 | Scroll | Video |
| --- | ---: | ---: | ---: | ---: |
| Gateway | 2.57 s | 178 / 429 ms | 28.6 FPS | 3.2 FPS |
| Full WASM | 6.68 s | 180 / 345 ms | 29.8 FPS | 3.8 FPS |

Full WASM over WebSocket reached 16.2 FPS in the first group of three
mobile video trials. That result did not repeat. Video frame age in the
paired runs was about two seconds at the median on both paths. A useful
next experiment is to bound work queued ahead of a presentation ACK on
the gateway and use measured browser delivery times when adapting video.
Shadow can see a fast loopback connection even when the iPad link is slow.

**Failures matter.** There were 51 complete browser trials out of 56
attempts. Three timed out during startup, twice in the nested UDP mode on
5G and once in full WASM WebSocket on the unstable profile. Two unstable
runs reported an unexpected or duplicate key, one in each WebRTC mode
with a gateway or a UDP tunnel. The test cannot distinguish remote
autorepeat from repeated delivery. These are unresolved. Failed runs
remain in the manifest with a nonzero exit code. The client is experimental.

## Method and limitations

* Linux on a Ryzen 7 9700X, two private Xvfb displays at 1280×720 and
  24-bit depth per trial. Chromium ran in kiosk mode with GPU acceleration
  disabled. The same software AVC420 Shadow build ran at an adaptive
  ceiling of 250 Mbit/s. A scene may end on a Progressive update.
  The native reference used a fresh connection for each still-image test.
  Browser stills followed the motion scenes in the same connection.
* Independent user/network namespaces and netem shaped both directions.
  LAN used 2 ms RTT and 1 Gbit/s each way. Simulated 5G used 150 ms RTT,
  8/3 Mbit/s, 4 ms jitter and 0.1% loss. Unstable started at 80 ms and
  20/5 Mbit/s, dipped to 400 ms and 2/0.5 Mbit/s, then recovered. See
  [link shape and measurement definitions](native.md#link-profiles).
  The isolated relay used HTTP and WS on the private veth, with Chromium
  treating that single origin as secure. WebRTC retained DTLS and RDP
  retained NLA/TLS. This excludes the overhead of HTTPS termination,
  the tailnet and any public proxy. The separate HTTPS compatibility
  checks used a real foreground Serve mapping on a synthetic desktop.
* Each of 32 XTEST keystrokes had to appear as the correct glyph in the
  viewer while another pane changed. Scroll and video FPS count distinct
  source markers visible at both edges. Source cadence was 30 Hz.
  A still image's RGB PSNR after six seconds is a quality check for that
  texture only. The bitrate column counts traffic on the shaped link
  during video, including retransmission. The CSV also contains frame age,
  CPU, marker mismatch and bandwidth in both directions.
* Client and relay CPU include their process trees. RSS is a sum and
  can double-count shared mappings. CPU of 100% represents one core.
  Concurrent isolated trials share the same CPU, which can affect
  latency. LAN was measured separately from the initial high-load
  development pass. Small differences are weak evidence. These figures
  cannot predict an iPad, a public Funnel connection or a 4K GPU session.
* The independent display test used a 30-bit Xorg dummy server. The
  main output changed from 3840×2160 to 2752×1976 to 1976×2752, back to
  landscape and finally to 3840×2160. The rotated secondary stayed
  anchored at the lower right. Chromium and Firefox exercised H.264,
  Linux WebKit exercised HEVC, and the server reported VAAPI. Browser
  codec availability and actual hardware decoding depend on the device.

## iPad regressions

* `node --test client/Web/bench/webcodecs.cjs` checks video copies with
  shared and private destinations, including padded and odd-sized planes.
  [Recovery tests](recovery.cjs) simulate a decoder failure in Chromium
  and WebKit and check that switching to the viewer requires a tap.
* `node client/Web/bench/viewport.mjs` replays the observed 1376×876 to
  1376×896 CSS pixel transition at 2× density. It checks startup timing,
  keyboard visibility, a persistent height change, portrait and shutdown.
* [Keyboard tests](keyboard.cjs) exercise editable focus on touch devices,
  processed physical key events with and without a matching edit, software
  input, composition, duplicate suppression and key releases.
  [On-page key tests](keys.cjs) exercise touch and mouse input, one-shot
  modifier chords, retained focus and layout on narrow and wide screens.
  Run both with the same Playwright environment as `atomic.cjs`.
* [Color checks](colors.cjs) use synthetic 24- and 30-bit X11 charts.
  Before range correction, video lost near-black and near-white steps.
  After correction, Chromium H.264 and Linux WebKit HEVC preserved the
  grayscale steps with a maximum channel error of 4/255 on the chart
  using software and AMD VAAPI. Progressive measured within 2/255.
* On an isolated 30-bit Xorg display with two outputs, Linux WebKit reached
  2752×1792, 2752×1752, 2752×1792, 1792×2752 and 2752×1792 again. The
  test checked both the graphics size and actual capture size. A synthetic
  X11 window received all six expected keystrokes across rotation. The
  primary returned to 3840×2160 on disconnect. This dummy driver required
  an advertised portrait timing. Real monitor capabilities can differ.

## Reproduce

Follow [the native instructions](native.md) first, including the three
trials. Run from the source root with Xvfb on PATH, Python psutil installed
and a compatible Chromium binary. The harness needs isolated unprivileged
network namespaces. It disables Chromium's own sandbox only inside that
disposable test environment. Use a trusted local build.

```sh
export WEB_CHROME=/path/to/chromium
client/Web/bench/run.sh
python3 client/Web/bench/compare.py build-web build-web/attempts.XXXXXXXX build-web/my-results.csv
```

Use the manifest printed by the run script. A smaller check is
`TRIALS=1 client/Web/bench/run.sh viewer-ws websocket`. By default the
script runs the modes sequentially. The manifest records every exit and
the script returns failure if any trial failed. Running
`python3 client/Web/bench/compare.py` alone prints the checked-in table.
See [the worker tests](../native/protocol.md#isolated-regression-check)
and the invocation at the top of [atomic.cjs](atomic.cjs) for focused checks.
