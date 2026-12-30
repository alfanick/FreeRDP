# Measuring adaptive graphics

## Pen drawing on a padded 4K desktop

The [pen test](../../server/shadow/test/TestShadowPen.py) drives a real FreeRDP RDPEI channel between two isolated X displays. A test sink receives Linux input reports in place of `/dev/uinput`. It draws a continuous line of varying thickness while the viewer checks which parts have appeared. The test also checks pressure, release, the completed line and a one-time update far from the pen during competing workloads.

The source was a 3840 × 2160 depth-30 display. The client connected at 2752 × 1976 and kept that input grid on the 3840 × 2756 padded surface. Each run used TCP, Progressive, the embedded cursor, automatic scheduling, 2 ms simulated RTT and a four-second stroke. These are medians of three runs per build against `e5a2dfb9a` (0.8.3).

| Other activity | Viewer p95 before → after | Visible advances/s before → after | Server p95 to capture / frame / ACK |
| --- | ---: | ---: | ---: |
| Quiet canvas | 48.3 → 35.4 ms | 36.0 → 50.5 | 14 / 18 / 21 ms |
| Scrolling text | 44.6 → 34.9 ms | 45.8 → 50.5 | 11 / 17 / 19 ms |
| Animated image | 47.0 → 34.0 ms | 47.0 → 49.8 | 12 / 17 / 19 ms |

The viewer timer starts with a synthetic X input event and ends when the newest visible position advances. The test requests 120 moves/s. This client delivered about 50 contact reports/s, so the viewer does not measure 120 independent samples. The server columns use the last 128 matched observations for each stage. They overlap. A single repeat with a simulated 15 ms Wi-Fi RTT gave 46.2–49.6 ms viewer p95. Background animation can skip intermediate frames while the pen is active.

These figures describe the test client and drawing window. A physical Pencil, Windows App, application paint time and the iPad display can change the result. Use the [GIMP check](ipad.md#check-apple-pencil-in-gimp) to assess brush behavior on a device.

With the two shared builds described [below](#reproduce), run the same client against both servers. Repeat each command three times. `--no-planar`, `--mode off`, `--graphics-codec avc420` and `--link wifi --udp` cover alternative paths.

```sh
cmake --build /tmp/new/baseline --target winpr-hash
test_script=server/shadow/test/TestShadowPen.py
python3 -B "$test_script" /tmp/old/baseline --source /old --client-build /tmp/new/baseline \
    --size 3840x2756 --overlay --seconds 4 --scenes idle busy video
python3 -B "$test_script" /tmp/new/baseline \
    --size 3840x2756 --overlay --seconds 4 --scenes idle busy video
```

## CPU contention in 0.6.4

The [CPU scheduling report](cpu-scheduling.md#measured-results) compares visible key delay, decoded music, movie cadence and local responsiveness with and without competing CPU work. It also covers the effect of Linux CPU weights, nice values and quotas in a separate VM.

## Network recovery in 0.6.4

**Does a soft editor sharpen on its own when the connection improves?** In the [earlier 0.6.4 candidate](https://github.com/alfanick/FreeRDP/tree/8a5e4b3f5578df032da7ab4df33f1f6869439543), the busy pane kept postponing idle cleanup. A scroll copy could also trigger a repaint across the whole desktop, including text that was already sharp. The [fix](https://github.com/alfanick/FreeRDP/commit/70107367e228a483d2a70eaa3d59bdbd7384e423) finishes pending work independently and limits copy damage to the destination.

![Sampled editor pixels matching the source after a network switch, before and after the fix](benchmarks/handoff.svg)

The server and Linux client shared a 3840 × 2160, 30-bit X11 desktop over Progressive RDP. We painted a 3072 × 1792 editor once, 300 ms before the switch. Two isolated network namespaces changed from 8 Mbps down, 3 Mbps up and 150 ms RTT to 100 Mbps down, 50 Mbps up and 15 ms RTT. The connection stayed open. A separate pane kept scrolling at 10 Hz for 30 seconds after the switch, or 44 seconds in the 8 Mbps run. The server ceiling varied independently of the link speed.

| Build and ceiling | First sharp sample | Exact during scroll | Exact after idle | Key p95 |
|---|---:|---:|---:|---:|
| Earlier candidate · 100 Mbps | Never | 22.02% | 3.59% | 54.5 ms |
| With fix · 100 Mbps | 12.1 s | 100% | 100% | 55.5 ms |
| With fix · 250 Mbps | 11.8 s | 100% | 100% | 56.0 ms |
| With fix · 8 Mbps | 21.5 s | 100% | 100% | 61.9 ms |

The chart and first sharp time use [samples](benchmarks/handoff.csv) taken from every other row and column roughly four times a second. The two exact percentages compare **all 5,505,024 editor pixels** against the source just before scrolling stops and again after five seconds of quiet. Each run delivered all 12 key echoes on a separate line and the [audio detector](#what-counts-as-a-break) found no AAC interruptions. These are single runs with synthetic content. The key timings are a check for stalls and the recovery times include the controller's delay in recognizing a healthy link. Actual tablet rendering and radio conditions can differ.

Run the [handoff test](../../server/shadow/test/TestShadowHandoff.py) using the [speaker test environment](#reproduce-the-speaker-comparison) and fresh output directories. Use the same client for both builds. The earlier candidate is expected to fail the pixel check.

```bash
lab=server/shadow/test/TestShadowHandoff.py
python3 -B "$lab" "$before" --client-build "$client" --out before-switch
python3 -B "$lab" "$after" --client-build "$client" --out after-switch
python3 -B docs/console-rdp/benchmarks/handoff_plot.py before-switch after-switch
```

Use `--ceiling 8000` or `--ceiling 250000` to repeat the other profiles. To regenerate the chart from the included samples, run the plot script without arguments.

## Music and typing in 0.6.3

The [0.6.3 candidate](https://github.com/alfanick/FreeRDP/tree/020e18810b5b92965beb035725a6b160ebba9f62) provides the audio baseline for the CPU comparison. These audio improvements ship together with CPU scheduling in 0.6.4.

The [playback scheduler](adaptive-graphics.md#coding-with-music) protects audio while you type and as background activity resumes. To test this, the same 0.6.2 Linux client recorded sound at the receiving end of a real RDP session. It also measured how long each key took to produce a visible character.

![Muted time and key latency in paired Console RDP sessions](benchmarks/speaker.svg)

**All 18 candidate runs finished without a detected interruption.** On 0.6.2 all six LAN and Wi-Fi runs passed, while the receiver recorded interruptions in all 12 shaped runs. The candidate kept its 128 kbps AAC target throughout. On the 2 Mbps link, it gave up about half the video frames to protect music and text. Every character in the candidate’s shaped runs matched the source pixels 400 ms after the last echo.

| Connection | Muted ms, old → new | Key p95 ms, old → new | Movie fps, old → new | Movie + panel fps, old → new | CPU % of one core, old → new |
| --- | ---: | ---: | ---: | ---: | ---: |
| LAN | 0.0 → 0.0 | 37 → 36 | 30.0 → 30.1 | 30.0 → 29.9 | 52.6 → 53.4 |
| Wi-Fi | 0.0 → 0.0 | 57 → 56 | 30.0 → 30.0 | 30.0 → 29.9 | 51.9 → 52.0 |
| 8 Mbps TCP | 260.5 → 0.0 | 170 → 173 | 16.8 → 12.9 | 15.8 → 19.0 | 30.5 → 30.8 |
| 2 Mbps TCP | 466.8 → 0.0 | 365 → 353 | 13.9 → 6.4 | 13.2 → 6.0 | 27.6 → 20.5 |
| Variable TCP | 216.5 → 0.0 | 273 → 261 | 27.1 → 22.4 | 18.8 → 16.4 | 39.4 → 33.6 |
| 8 Mbps UDP | 1013.8 → 0.0 | 166 → 171 | 16.4 → 16.9 | 14.3 → 17.0 | 29.6 → 30.9 |

Each row is the median of three 72-second runs on each build. The [per-run CSV](benchmarks/speaker.csv) keeps individual failures visible. Each test used a 1920×1080 depth-30 X11 desktop, Progressive graphics and dynamic-quality AAC. Two Linux network namespaces applied independent delay and rate limits. The 8 Mbps tests used 150 ms round trips, the 2 Mbps test used 300 ms. The variable profile started at 20 Mbps and 80 ms with jitter and loss, dropped to 2 Mbps and 400 ms while typing, then recovered. The UDP test used the 8 Mbps profile and checked that speaker bytes crossed the UDP tunnel.

The workload alternated typing, competing terminal animation, a synthetic movie and a movie beside an animated panel. It included a return to typing immediately after a movie. Key latency is the 95th percentile of individual key-to-glyph times within each run. Video fps counts distinct frames seen at the client during the movie. A separate panel column captures the cost of competing animation. CPU is process time divided by elapsed time over measured scenes, with 100% equal to one core.

**Startup delay.** The extra reserve trades some startup speed for continuous playback. Median time from the source onset to the listener rose from 232 to 373 ms at 8 Mbps and from 314 to 460 ms at 2 Mbps. These are approximate measurements from independent monitor streams. The 140 ms bound applies to the extra audio samples sent by the server. Total delay also depends on network transit, batching and the playback device.

**Controls.** Twelve additional runs without speaker audio checked the fast path. LAN and Wi-Fi both stayed within 1% of the previous movie cadence. A separate smoke test played a 440 Hz tone through AAC, Opus and PCM on both TCP and UDP. The benchmark ran several independent sessions on one machine, so small CPU differences can reflect scheduling noise.

### Switching windows with a tablet-sized desktop

The 1080p suite missed a problem reported during a cellular listening test. In one early 0.6.3 run at 2752×2064, half of the editor became visible after 932 ms but the last tile still showed the photo until 2,790 ms. The revised server sends [coherent updates with room for sound](adaptive-graphics.md#coding-with-music). We added a [separate test](../../server/shadow/test/TestShadowTablet.py) for that workload, including the new low-bandwidth preview.

| TCP path | Scroll source | Photo → editor | Coherent scroll fps | Final top and bottom position | Detected audio breaks |
| --- | --- | ---: | ---: | ---: | ---: |
| 12 Mbps, 90 ms RTT | App output | 470 ms | 13.0 | 120 / 120 | 0 |
| 12 Mbps, 90 ms RTT | Wheel input | 475 ms | 10.8 | 120 / 120 | 0 |
| 2 Mbps, 300 ms RTT | App output | 1,142 ms | 3.8 | 120 / 120 | 0 |
| 2 Mbps, 300 ms RTT | Wheel input | 822 ms | 4.0 | 120 / 120 | 0 |

Each row is one 30-second Linux client run with stereo AAC and an animated panel. The test sampled 1,379 tiles roughly every 65 ms to determine when the editor had replaced the photo. That measures scene coverage. Full detail takes longer. The test also alternated windows every 1.5 seconds and checked for stale tiles at each boundary. All four runs passed. During a scroll the source advances 120 steps in four seconds. Only distinct positions with matching top and bottom markers count toward fps. Some intermediate updates were split or skipped, especially on the slower link.

The large preview requires more tiles than the 1080p comparison above can contain. After adding it, we repeated one 1080p session on each of the six profiles. All six finished without detected audio interruptions or graphics stalls. The 8 Mbps TCP movie reached 16.9 fps on that repeat. The 2 Mbps movie reached 6.3 fps.

These fixtures cannot reproduce a particular mobile provider, Windows App's playback buffer or a complete loss of connectivity. The Linux listener measures the received audio, while the dashboard measures how promptly the client confirms blocks.

### What counts as a break

The source is a continuous 48 kHz stereo signal with a changing reference tone, harmonies and a pulsed bass line. The detector checks independent source and receiver recordings for silence, clicks, missing or repeated samples, timing jumps and alignment failures. The chart reports left-channel mute duration to avoid counting a stereo gap twice. A flag on **either** channel, a source fault, dropped audio, a capture hole or a send error fails a run. A frozen movie or any typing burst with p95 above one second also fails. The comparison checks median key p95 against the previous build with a tolerance of 20 ms or 10%, whichever is larger. The CPU allowance is 10%. LAN and Wi-Fi must retain at least 95% of their previous movie cadence.

The detector self-test covers clean AAC, isolated clicks and injected 1, 2, 5, 10 and 21.33 ms mutes, skips and repeats. A clean result applies to this signal, client and workload. It cannot rule out every audible defect on a cellular link. Startup estimates include application and codec buffers. The server can replay up to 140 ms of previously suppressed silence at the start of a stream. It never inserts this reserve in the middle of music.

**Bitrate changes.** A separate 22-second encoder check forced 128 → 64 → 24 → 64 → 128 kbps at four-second intervals to exercise the switches. The wire format index stayed constant. An independent FFmpeg decode of the captured AAC frames matched all 1,056,000 stereo sample frames of the received signal. The emergency segment averaged 28.2 kbps. The target controls an average, and low rates reduce musical detail. A separate clock-driven test checks the production timing rules, including the minimum 11 seconds of sustained pressure before emergency AAC.

**Color experiment.** Smoothing chroma in 2×2 blocks before Progressive encoding saved a median of 5.41% across three synthetic scenes and three compression levels, below the 8% threshold. The range was 0.48–11.89%. The filter remains disabled. See [the experiment](benchmarks/chroma.py) and [encoded byte counts](benchmarks/chroma.csv).

### Reproduce the speaker comparison

Build 0.6.2 and the 0.6.3 candidate linked above using the [X11 instructions below](#reproduce), substituting those revisions for old and new. Install PulseAudio, its command-line utilities and FFmpeg as well. Run the 0.6.3 harness for both binaries with a fresh output directory. It creates private displays, sound servers and network namespaces. Keep the captures local. Only the summary CSV and plot belong in the repository.

```bash
set -eu
lab=server/shadow/test/TestShadowSpeakerContinuity.py
python3 -B "$lab" --self-test
results=$(mktemp -d)
for build in old new; do
    for link in lan wifi typical weak unstable udp; do
        args=(--link "$link")
        if [[ $link == udp ]]; then args=(--link typical --udp); fi
        for n in 1 2 3; do
            out="$results/$build-$link-m$n"
            python3 -B "$lab" "/tmp/$build/baseline" --client-build /tmp/old/baseline \
                --codec aac --dynamic-quality --duration 72 "${args[@]}" --out "$out" ||
                test -s "$out/continuity.json"
        done
    done
done
python3 -B docs/console-rdp/benchmarks/speaker.py "$results/old" "$results/new"
python3 -B docs/console-rdp/benchmarks/plot.py
```

For the tablet test, repeat this command with a fresh output directory, adding `--wheel` for client-driven scrolling or `--link weak` for the slower connection.

```bash
python3 -B server/shadow/test/TestShadowTablet.py /tmp/new/baseline \
    --client-build /tmp/old/baseline --out /tmp/tablet
```

## Adaptive graphics in 0.6.0

These are synthetic X11 tests of the 0.6.0 staging server and
[Console RDP 0.5.2](https://github.com/alfanick/FreeRDP/commit/2be144d5bca56418f02bad3e08aac83915b7db4d).
The client is the same 0.5.2 `xfreerdp` executable in both cases.
The measurements include RDP input, capture, encoding, delivery, decoding
and painting the viewer. They exclude the physical display, tablet input
stack and cellular operator. The link names are test fixtures.
Real 5G results can differ substantially.

## Windows App field check

In a separate iPad session over 5G, Windows App negotiated Progressive over TCP at
2752×2064. The tester reported responsive typing, a brief slowdown and quick
recovery in a busy background terminal, smooth terminal and browser scrolling,
and usable photos and video. Webcam motion was limited. On switching to Wi-Fi
without reconnecting, the server saw an 11 ms round trip, an empty send queue
and no frames awaiting acknowledgement. Auto returned to the normal graphics
path at the same desktop size. On the return to 5G, a roughly 2 MB send queue
drained and adaptive scheduling resumed without disconnecting. The tester
also reported smoother cursor movement in a second session and better video
after closing an animated dashboard. These are observations from one tester.
We did not instrument touch-to-display latency on the iPad.

## Before and after

Every pair reads **0.5.2 → 0.6.0 staging**. Values for lan, wifi,
typical and weak are the median of three runs per build, including
the median of the three p95 measurements. Good and unstable are
single-run checks. Both builds use automatic settings in these tables.

On the weak link, typing alongside the busiest pane took **354 ms at p95**
with the staging build, against **1,859 ms** on 0.5.2. The remote line
was pixel-exact 400 ms after the final echo. Background motion slowed
to make room for the keystrokes.

### Key to visible glyph

![P95 time from a keystroke to a visible glyph in three workloads](benchmarks/typing.svg)

| Link | Typing p95 (ms) | Mixed p95 (ms) | Busy p95 (ms) | Busy exact cells (%) | Busy down (MB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| lan | 26 → 28 | 31 → 39 | 31 → 35 | 53.1 → 53.1 | 9.02 → 9.03 |
| wifi | 39 → 40 | 51 → 53 | 53 → 54 | 43.8 → 56.2 | 8.99 → 8.99 |
| good | 95 → 81 | 113 → 88 | 139 → 101 | 62.5 → 100.0 | 6.00 → 0.23 |
| typical | 175 → 163 | 254 → 165 | 601 → 175 | 0.0 → 100.0 | 4.60 → 0.26 |
| weak | 330 → 316 | 1641 → 365 | 1859 → 354 | 9.4 → 100.0 | 1.35 → 0.22 |
| unstable | 106 → 97 | 1249 → 518 | 142 → 105 | 75.0 → 100.0 | 6.01 → 0.20 |

![Pixel-exact cells and data received in the busy scene](benchmarks/traffic.svg)

One additional unstable-link run used the simpler exponentially weighted
moving average (EWMA) filter with the same scheduler. Its mixed p95 was
440 ms with 296 kB sent, compared with 518 ms and 230 kB in automatic
mode. Both produced 100% exact cells. A single handoff cannot establish
which filter is better. The before-and-after tables measure the effect
of the complete scheduler.

### Cursor response under load

![Cursor input to visible movement and visible positions per second](benchmarks/cursor.svg)

| Competing activity | 8 Mbps p95 (ms) | 8 Mbps positions/s | 2 Mbps p95 (ms) | 2 Mbps positions/s |
| --- | ---: | ---: | ---: | ---: |
| Idle | 199 → 195 | 39.7 → 43.3 | 355 → 352 | 24.3 → 21.7 |
| Animated text pane | 496 → 206 | 17.8 → 34.3 | 1,606 → 586 | 7.2 → 12.2 |
| Video | 555 → 228 | 18.0 → 24.2 | 1,781 → 410 | 8.0 → 15.3 |

The [cursor test](../../server/shadow/test/TestShadowCursor.py) sends 60 moves
per second for six seconds and samples the embedded cursor in the viewer's
pixels. A 16×16 square moves along a dark strip, separate from an animated
text pane at 18 Hz or a 1280×720 video at 30 Hz. The test times only distinct
positions that became visible. It also checks for a single final cursor after
motion settles. The shape check changes the hotspot, hides the cursor and
brings it back while stationary.

These are single runs per build and profile. The largest gains came with
competing motion. The idle 2 Mbps case delivered fewer positions per second.
On LAN, the predictor stayed off for all three scenes. Beside animated text,
the viewer showed 58.0 → 57.2 positions/s. With video it showed 54.5 → 50.5.
The comparison covers the complete builds, including the scheduling changes.

### Movement and detail

![Five-second video runs showing frame rates and frame age](benchmarks/motion.svg)

| Link | Scroll fps | Scroll age p95 (ms) | Video fps | Video age p95 (ms) | Image after 5 s (dB) |
| --- | ---: | ---: | ---: | ---: | ---: |
| lan | 30.0 → 30.0 | 24 → 26 | 30.0 → 30.0 | 32 → 40 | 38.9 → 38.9 |
| wifi | 30.0 → 30.0 | 33 → 38 | 30.0 → 30.0 | 46 → 63 | 38.9 → 38.9 |
| good | 30.0 → 29.8 | 63 → 68 | 30.0 → 21.8 | 83 → 114 | 36.0 → 38.9 |
| typical | 30.0 → 29.0 | 134 → 136 | 23.8 → 16.8 | 469 → 211 | 36.0 → 38.9 |
| weak | 11.8 → 11.8 | 831 → 465 | 9.0 → 13.8 | 1483 → 500 | 36.0 → 38.9 |
| unstable | 30.2 → 28.8 | 74 → 79 | 30.2 → 20.0 | 169 → 139 | 36.0 → 38.9 |

All scroll runs passed the final line-position check. No run recorded
a marker split lasting longer than one refresh interval. On the weak
link, the staging build delivered more video frames with less delay.
On the 70 and 150 ms fixtures, it sent fewer frames. The server can miss its
15 fps target, especially in the first seconds of motion. We repeated
the good, typical and weak video scenes after the final frame pacing
adjustment. The CPU pairs and other scenes used the preceding staging build.

We also started a fresh session with just the animation for 15 seconds.
The final column measures the rate of matching frames from 10 to 15 s. The weak link reached 16.6 fps over that interval by reducing detail
in moving tiles. That rate varies within the sample.

| Link | Video fps | Frame age p95 (ms) | Down (MB) | Final 5 s fps |
| --- | ---: | ---: | ---: | ---: |
| good | 30.0 → 21.8 | 95 → 117 | 28.39 → 19.98 | 30.0 → 22.4 |
| typical | 22.3 → 16.6 | 470 → 158 | 14.09 → 3.01 | 22.4 → 16.4 |
| weak | 10.2 → 14.9 | 1586 → 446 | 3.46 → 1.51 | 11.6 → 16.6 |

![Playback after the first second and in the last five seconds of each longer run](benchmarks/settled.svg)

The short video comparisons include runs at different times with
other benchmark jobs sharing the host. Frame age can therefore vary even
on the fastest links. We also ran simultaneous pairs to check this effect.
In that check, p95 video age went from 45 to 40 ms on LAN and 90 to 79 ms
on Wi-Fi. Both fixtures kept the existing scheduling path with zero
prioritized frames across all three staging trials.

### How a busy dashboard affects video

In a separate [staging comparison](benchmarks/video_panel.csv), the same
1280×720 video played beside either a blank area or a 512×320 text pane
that changed 12 times a second. Each session ran for ten seconds on its
own simulated 8 Mbps connection. Both started together.

| Workload | Video fps | Frame age p95 | Download | Server CPU (% of one core) |
| --- | ---: | ---: | ---: | ---: |
| Video alone | 16.78 | 153 ms | 1.51 MB | 59.0 |
| Video with animated text | 16.56 | 174 ms | 3.80 MB | 68.2 |

The animated pane more than doubled traffic. Video cadence held above
15 fps, but the frames arrived later. This synthetic pane approximates a
busy dashboard. Actual costs depend on its size, refresh rate and contents.
Console RDP has no application-specific rule for `btop`.

### CPU use in simultaneous paired runs

![Busy and video scenes measured as a percentage of one core](benchmarks/cpu.svg)

Extra concurrent tests affect process time, especially during video. For
this table each pair ran at the same time in separate namespaces. Values
are percentages of a single core from one complete run per pair. The last
two columns use the server’s internal timer for the new work.

| Link | Idle | Busy | Video | Metered busy | Metered video |
| --- | ---: | ---: | ---: | ---: | ---: |
| lan | 4.0 → 5.4 | 26.5 → 25.6 | 92.7 → 93.4 | 0.00 | 0.00 |
| wifi | 8.2 → 9.2 | 24.5 → 26.0 | 116.5 → 115.6 | 0.00 | 0.00 |
| typical | 5.2 → 4.6 | 29.5 → 14.6 | 73.3 → 49.8 | 0.09 | 1.59 |
| weak | 5.2 → 3.8 | 13.4 → 14.2 | 33.4 → 41.0 | 0.10 | 1.25 |

No staging trial exhausted the extra CPU budget. The highest per-scene
average attributed to predictive work was 1.99% of one core. In the weak
video pair the entire server used more CPU as it delivered more frames.

### Static editor and streaming output

A separate run started with a stationary editor next to the updating pane.
A second scene added 22 lines one by one after a simulated Return key.
After the last line was visible, the unrelated animation continued for
five seconds. The table reports the percentage of exact pixels at that
point. Stream p95 starts when the application draws each new line.

| Link | Static editor exact (%) | Stream exact (%) | Stream p95 (ms) |
| --- | ---: | ---: | ---: |
| typical | 5.0 → 100.0 | 5.3 → 100.0 | 154 → 132 |
| weak | 5.0 → 100.0 | 3.5 → 100.0 | 1199 → 346 |

## Test conditions

The [test harness](../../server/shadow/test/TestShadowPredictive.py) creates
two private Xvfb displays and a fresh server and client per profile. Separate
Linux network namespaces exchange traffic over one virtual Ethernet pair with
an MTU of 1280. Both directions use `tc netem`. The tests ran on a Ryzen 7
9700X in Ubuntu 26.04.1 user space with the portable X11 release builds.
The default desktop is 1920×1080 at 30-bit depth. The viewer is 24-bit.
The server uses automatic quality and a 100 Mbit/s ceiling. The viewer
requests Progressive graphics, with TCP unless otherwise indicated.

| Fixture | RTT | Server → client | Client → server |
| --- | ---: | ---: | ---: |
| lan | 2 ms | 1 Gbit/s | 1 Gbit/s |
| wifi | 15 ms | 100 Mbit/s | 50 Mbit/s |
| good | 70 ms | 30 Mbit/s | 10 Mbit/s |
| typical | 150 ms | 8 Mbit/s | 3 Mbit/s |
| weak | 300 ms | 2 Mbit/s | 0.5 Mbit/s |
| unstable | 80 → 400 → 80 ms | 20 → 2 → 20 Mbit/s | 5 → 0.5 → 5 Mbit/s |

The last profile adds 4 ms of jitter and 0.1% loss in each direction,
increasing to 12 ms and 0.4% during the slowdown. It changes the queue
at background frames 13 and 32 of the mixed typing scene. Other profiles
have no injected jitter or random loss. Network queues are finite and can
still drop packets.

### What the numbers mean

* **Typing** sends 32 synthetic XTEST keystrokes to the client 120 ms apart.
  A test window draws a glyph only on receipt of each corresponding RDP
  key event. We sample visible glyphs on the viewer with a shared monotonic
  clock. A glyph counts when it and all prior characters are visible.
  The reported p95 includes early keystrokes during congestion.
  A cell is exact only when every RGB sample matches 400 ms after the last
  echo. Small antialiasing differences can fail this strict test.
* **Mixed** adds a 512×320 text pane at 12 Hz inside the same focused
  window. **Busy** increases that pane to 768×448 at 18 Hz. The default
  puts input above and left of the animation. `--right` reverses that order.
  **Stable** draws an entire pane and **stream** adds one line at a
  time after Return. They time line drawing to first visible text and report the
  fraction of exact pixels across the whole pane.
* **Scroll** moves text in both directions at 11 pixels per step and checks
  the final text against the source. **Video** draws a synthetic 1280×720
  animation with moving objects and gradients. Each source runs at 30 Hz.
  Matching frame identifiers at two edges of the viewer count a delivered
  frame. FPS excludes the first second. A frame that straddles this boundary
  can move a five-second result by 0.25 fps. Frame age includes time since
  the scheduled draw. The markers can detect split frames but cannot rule
  out every visual artifact.
* **Image** measures the RGB peak signal-to-noise ratio of a seeded
  512×384 texture while a cursor blinks elsewhere. Higher dB means a closer
  match to the source. This repeatable texture test does not model
  perceptual image quality.
* **CPU** counts the entire server process with 100% representing one core.
  The predictive counter times only work metered by the server. A lower
  whole-process number can reflect sending fewer frames. Wire bytes include
  all traffic measured on the virtual link. No VPN is in the test path.

## Measurements and plots

Each row is one scene from one run. The CSV files contain measurements from generated test screens. Where present, the `run` column identifies repeats. An empty value means the measurement was unavailable or did not apply. An infinite PSNR means every compared pixel matched.

| Measurements | 0.5.2 | 0.6.0 staging |
| --- | --- | --- |
| Main comparisons, 98 rows per build | [CSV](benchmarks/matrix_base.csv) | [CSV](benchmarks/matrix_new.csv) |
| Paired CPU, editor and longer video runs, 35 rows per build | [CSV](benchmarks/extra_base.csv) | [CSV](benchmarks/extra_new.csv) |
| Cursor motion, 9 rows per build | [CSV](benchmarks/cursor_base.csv) | [CSV](benchmarks/cursor_new.csv) |

Run `python3 docs/console-rdp/benchmarks/plot.py` from the project root to regenerate all six charts. The [plot script](benchmarks/plot.py) uses Python's standard library and the checked-in CSVs. The line-by-line timing data can be collected with `--samples` when repeating the experiment.

## Reproduce

Use a disposable Linux environment with the baseline source at `/old`
and the staging checkout at `/new`. The kernel must support nested user and
network namespaces, veth and netem. On Ubuntu 26.04, install the build and
test dependencies inside that environment. These builds produce local test
binaries and leave the running desktop and its services alone.

```sh
cd /new
packaging/console-rdp/dependencies
apt-get install -y iproute2 ethtool util-linux xvfb xauth python3-xlib \
    python3-numpy python3-pil fonts-dejavu-core
(cd /old && packaging/console-rdp/build.sh /tmp/old baseline x11)
packaging/console-rdp/build.sh /tmp/new baseline x11
cmake --build /tmp/old/baseline --target winpr-hash

test_script=server/shadow/test/TestShadowPredictive.py
for build in old new; do
    for link in lan wifi good typical weak unstable; do
        python3 -B "$test_script" "/tmp/$build/baseline" \
            --client-build /tmp/old/baseline --link "$link" --seconds 5 \
            --samples "$build-$link-samples.csv" > "$build-$link.csv"
    done
done
```

For the cursor measurements, use `server/shadow/test/TestShadowCursor.py`
with the same two builds, `--seconds 6` and each of `--link lan`,
`--link typical` and `--link weak`. Add `--verify-shapes` for the staging
server. On 0.5.2 the stationary shape check can time out.

To repeat the dashboard comparison, start two independent staging runs
with `--link typical --seconds 10`. Use `--scenes video` for one and
`--scenes video-panel` for the other.

To reproduce the longer video run, use `--scenes video --seconds 15`.
For each sample, add `latency_ms / 1000` to `time_s` to get display time,
count the frames from 10 s up to 15 s, then divide by five.

Use separate output names for each repeat. For a focused run, pass
`--scenes stable stream`, `--scenes video image --seconds 12`, or
`--size 2752x1976 --scenes typing mixed busy scroll`. The `--udp` option
requires negotiated UDP graphics. On the staging build, `--mode ewma` selects
the comparison filter. `--mode off`, `--mode low`, `--mode medium` and
`--mode high` exercise the manual settings. The harness creates temporary
credentials and settings for each run.
