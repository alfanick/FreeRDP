# Browser desktop measurements

**Start with the gateway viewer over WebSocket on Wi-Fi.** It had the
lowest median key-to-pixel delay of the browser paths on the LAN profile.
The current cold client is about 110 KiB Brotli. It keeps RDP credentials,
NLA and the local RDP TLS connection on the host. The same browser path
works with a TCP-only reverse proxy.

**For a second comparison, try full WASM over WebSocket.** In the
original tests before feedback, its 5G typing p95 was
342 ms and it kept scrolling at nearly 30 FPS. On the unstable profile
it recovered from congestion more consistently than the gateway.
This costs about 1.02 MiB Brotli and retains the additional RDP security
layer. The real RDP-UDP experiment worked but the extra datagram path
had only 4 FPS on LAN for this video workload. The comparison changes
packetization, delivery, buffering, CPU work and placement of the RDP
endpoint together. It cannot isolate the cost of encryption.

## Relay feedback

The default WebSocket gateway now sends delivery samples to the private
server. Here are medians across three 1280×720 Chromium trials per build.
Each had a 250 Mbps configured ceiling, software H.264 with Progressive
updates, a shaped 8/3 Mbps link, 150 ms RTT, 4 ms jitter and 0.1% loss.
The first runs were separate and the next two ran in pairs on the same
host. [Per-scene data](feedback.csv) includes transferred kilobytes.

| Simulated 5G | Before (918f97ab) | With feedback |
| --- | ---: | ---: |
| Key to visible glyph, median | 182 ms | 166 ms |
| Key to visible glyph, p95 | 474 ms | 394 ms |
| Scroll frame age, p95 | 155 ms | 157 ms |
| Scroll frames per second | 27.7 | 14.0 |
| Video frame age, p95 | 2,269 ms | 180 ms |
| Video frames per second | 3.3 | 15.0 |

Video stayed much closer to live. Scrolling lost temporal detail with
the smaller frame window. Typing p95 ranged from 283 to 503 ms with
feedback and one paired trial was slower than the baseline. The comparison
includes the new frame limit, decode queue reports, relay budget and
predictor together. It cannot isolate a benefit from any single filter.

Three additional single-run checks explored limits. LAN video held at
27.7 FPS. With a 90 ms path dropping from 20 to 1.2 Mbps for four seconds,
typing p95 changed from 2.64 s to 1.18 s. With a seven-second drop to
1 Mbps during full-screen video, six frames arrived during the measured
interval, with 6.90 s p95 frame age and 6.92% marker mismatch. Delivery
feedback cannot retract large frames already queued when a link collapses.
These desktop tests use a synthetic display and make no guarantees about
cellular service, the route through a VPN or hardware HEVC on an iPad.

Both WebRTC modes also delivered SCTP RTT and window measurements.
The full client moved 1.18 MB of graphics through RDP-UDP in one
5G smoke test, but that run had 1.77 s typing p95 and 30.52% transient
video marker mismatch. The default remains the WebSocket gateway.

For a single 5G check after building the relay test executable, use
the [isolated network requirements](native.md) and run from the repo root

```sh
./run_web --build-only
(cd client/Web/relay && go test -c -o ../../../build-web/bench-relay)
WEB_MODE=viewer-ws WEB_ACK_TRACE="$PWD/build-web/feedback-ack.csv" \
  python3 -B client/Web/bench/browser.py build-web/shadow \
  --size 1280x720 --depth 24 --codec avc420 --kbps 250000 \
  --mode auto --keys 32 --seconds 7 --scenes mixed scroll video --link 5g
```

Use `--link drop` for the four-second collapse or `--link severe` with
`--scenes video busy scroll --seconds 10 --keys 44` for the longer one.
`WEB_FRAMES_IN_FLIGHT` controls the frame limit. For the original behavior
use the pre-feedback assets, worker, relay and Shadow with eight frames.

## Original results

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
paired runs was about two seconds at the median on both paths. These
observations prompted the [feedback tests](#relay-feedback) above.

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

* `node client/Web/bench/transport.mjs` checks the WebAssembly worker
  clock with a drifting time origin and a real 17-second gap in simulated
  time. [WebKit can report a changing time origin](https://bugs.webkit.org/show_bug.cgi?id=258572).
  A backward step can trigger the RDP-UDP silence timeout while packets
  are still arriving. The client samples each worker's origin once.
* `node --test client/Web/bench/webcodecs.cjs` checks video copies with
  shared and private destinations, including padded and odd-sized planes.
  [Recovery tests](recovery.cjs) simulate a decoder failure in Chromium
  and WebKit and check that switching to the viewer requires a tap.
* `node client/Web/bench/viewport.mjs` replays the observed 1376×876 to
  1376×896 CSS pixel transition at 2× density. It checks startup timing,
  keyboard visibility, a 50-pixel accessory bar and its dismissal, a
  persistent height change, portrait and shutdown.
* [Keyboard tests](keyboard.cjs) exercise editable focus on touch devices,
  processed physical key events with and without a matching edit, software
  input, composition, duplicate suppression and key releases.
  [On-page key tests](keys.cjs) exercise touch and mouse input, one-shot
  modifier chords, retained focus and layout on narrow and wide screens.
  Run both with the same Playwright environment as `atomic.cjs`.
  `node client/Web/bench/keyboard.cjs chromium firefox webkit` also checks
  native trackpad focus, releasing the first shortcut before returning
  focus to the canvas, dragging and switching back to touch. Desktop
  browsers emulate the tablet profile. Confirm external keys on a real iPad.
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

## Device tests

Build first with `./run_web --build-only`. Use Node.js 20+, Playwright
and its browser binaries as described in [atomic.cjs](atomic.cjs).
The `WEB_CHROMIUM`, `WEB_FIREFOX` and `WEB_WEBKIT` variables can override
the executable paths. From the repository root, run

```sh
for test in audio clipboard camera; do
  node "client/Web/bench/$test.cjs" chromium firefox webkit
done
node client/Web/bench/devices.cjs chromium firefox webkit
node client/Web/bench/audio-session.cjs viewer-ws viewer websocket wasm udp
WEB_BROWSER=webkit node client/Web/bench/audio-session.cjs viewer-ws websocket
WEB_FORCE_OPUS_WASM=1 node client/Web/bench/audio-session.cjs viewer-ws websocket
WEB_CAMERA_HD=1 python3 -B client/Web/bench/camera-pipewire.py viewer-ws udp
WEB_FORCE_MJPEG=1 python3 -B client/Web/bench/camera-pipewire.py websocket
for mode in viewer-ws viewer websocket wasm udp; do
  python3 -B client/Web/bench/clipboard-x11.py chromium "$mode"
done
```

The first group uses generated content, browser API fixtures and an isolated
origin. The three standalone C test files in this directory have build commands
in their headers. For the session tests, install Xvfb, xauth, x11-utils, xclip,
PipeWire, WirePlumber, pipewire-pulse, PulseAudio and GStreamer with pipewiresrc.
The camera and clipboard scripts require unprivileged user and network
namespaces. Use a disposable display and a private media runtime as in the
scripts. Do not point `WEB_TEST_RUNTIME` at a logged-in desktop.

* **devices.cjs** runs two synthetic location requests, checking the menu-only
  approval button, then hides the page during a third. A late fix must be
  ignored. No real position is queried. The test exercises both the Unix
  socket bridge and the RDP location channel.
* **audio-session.cjs** checks 440 Hz speaker playback and 660 Hz microphone
  return, delivery through a private PipeWire reader, muting, tab changes,
  reapproval and release. Chromium and Linux WebKit use isolated audio
  sinks. The test checks the analyser frequency and worklet peak, without
  accessing physical speakers or microphones.
* **camera-pipewire.py** waits through the desktop's initial frame timeout,
  checks motion from a fake lens and verifies that a second consumer cycle
  needs permission. The HD option also checks source promotion. Chromium
  emulates one lens, so the test checks front and back constraints separately.
* **clipboard-x11.py** exercises both directions with Unicode, HTML and a large
  PNG. Chromium uses the browser clipboard API in an isolated context with
  a second X display. Other engines use a simulated clipboard. The desktop
  end uses X selections in every case.

In a 1280×720 regression run with the device controls enabled and no active
capture, the gateway viewer presented 30 fps for scrolling and video on LAN.
On the shaped 5G profile it presented 13.5 fps for scrolling and 14 fps for
video. Both profiles showed zero marker mismatch in these five-second scenes.
These are single synthetic graphics runs. They do not measure simultaneous
camera upload or real cellular performance.
