# Adaptive graphics on a changing connection

*Console RDP 0.6.4 · [Controls](#controls-and-cpu-budget) · [How to measure it](#how-to-measure-it) · [Test results](adaptive-results.md)*

Imagine typing in one pane of a terminal. A system monitor redraws graphs in the next pane, and a photo is open behind both. For the next few milliseconds, the most useful update may be a dozen pixels of a new letter. Sending an entire graph ahead of that letter can put it behind a long queue, even on a link with plenty of bandwidth on average.

Console RDP tries to get the **next real change near your input** onto the wire first. Once that work is out of the way, it spends spare capacity on stable text across the desktop, then on still images. It makes these decisions on the Linux server. A standard RDP client can benefit without an app extension.

<p align="center"><img src="../../web/priority.svg" width="560" alt="A terminal input line receives first priority, followed by stable performance labels, then detail in a landscape photo"></p>

## What changes on a mobile connection

With the defaults, you can leave `rdpctl predictive auto` and `rdpctl quality auto` in place as you move between Ethernet, Wi-Fi and 5G. The server observes delivery and delay. It does not ask your device which network it is using. A congested office link and a cellular connection can trigger the same response.

| What you do | What the server tries to deliver |
| --- | --- |
| Type beside a busy dashboard | A small, sharp update around the likely input line. Other animation can briefly run at only a few updates per second. |
| Read a streaming reply | Keep following nearby changes as output arrives. Regular background updates resume as that activity subsides. |
| Scroll a long file | Favor coherent movement and newly exposed rows. Repair detail after scrolling settles. |
| Stop on a page with an animated ad | Sharpen stable text without waiting for every part of the screen to stop changing. Then improve the photo. |
| Watch a video | Aim for 15 fps during sustained motion. At that rate, restore spatial detail before working toward 30 fps or more. |
| Type while a camera and drive are active | Space out camera requests and shorten bulk file requests. Protect ongoing speech before trying a lower audio bitrate. |

A full repaint, packet loss, a busy compositor, a slow encoder or an RDP client that buffers frames can still cause pauses. A stalled or broken connection may require reconnecting. The scheduler does not change the RDP transport or reconnect a tunnel.

**Check the graphics codec.** The most precise scheduling works with Progressive or RemoteFX graphics tiles and a client that accepts Planar updates. Those can coexist in one RDP graphics session. A client using AVC, HEVC or AV1 can still benefit from pacing and device control, but its video encoder controls the picture as a whole. The independent tile selection, scrolling copies and moving-image treatment below describe the tile path. Changing your predictive level never forces a different codec. See [iPad setup](ipad.md) for client choices.

## What the client actually saw

We sent 32 keystrokes through a real RDP client and watched the pixels change in its window. “Editor” has no competing activity. “Mixed” and “Busy” add an animated text pane in that same window at 12 and 18 updates per second. The chart shows the median of three runs per link under Linux traffic shaping.

![Key-to-visible p95 across the three workloads on simulated 8 and 2 Mbps links](benchmarks/typing.svg)

On the 300 ms round trip, the editor alone already responded in about one round trip. The big improvement came when a second pane started competing for the connection. With the busy pane, p95 fell from **1,859 to 354 ms**. All 32 character cells matched the original pixels when sampled 400 ms after the final echo. The background dashboard updated less often.

![Exact character cells and download volume with a busy pane](benchmarks/traffic.svg)

These are simulated links and synthetic X11 workloads. A real iPad has its own decoder, scaling, input latency and mobile network. The [benchmark report](adaptive-results.md) covers fast links, changing bandwidth, scrolling, image quality, CPU and how to reproduce the tests.

## Controls and CPU budget

Run commands in a Linux terminal as the user running Console RDP. An active session with local control enabled accepts a live change through a private Unix socket. The packaged launcher also reads the saved preference at each connection, including changes made while disconnected.

```sh
rdpctl predictive auto
rdpctl status
rdpctl status --json
rdpctl watch
```

| Command | Effect | Budget for additional work |
| --- | --- | --- |
| `rdpctl predictive auto` | Follow link and CPU pressure while quality is `auto`. Keep the normal graphics path when both are healthy. | Varies from inactive through high |
| `rdpctl predictive off` | Bypass the predictor and use the 0.5.2 scheduling policy. The existing adaptive encoder still operates. | None |
| `rdpctl predictive low` | Keep scheduling active with sparse sampling. | 5% of one CPU core |
| `rdpctl predictive medium` | Sample more pixels and allow longer batches. | 20% of one core |
| `rdpctl predictive high` | Allow the most analysis and refinement. | 50% of one core |

These levels control effort. Selecting `high` does not raise your bandwidth ceiling or force a particular image quality. A manual level also enables scheduling with `quality sharp` or `quality responsive`. With predictive mode set to `auto` those two quality choices keep their existing behavior. To return to the default combination, select both `rdpctl quality auto` and `rdpctl predictive auto`.

The command stores only the selected level in `~/.config/console-rdp/predictive.conf`, a private file separate from setup settings. Set `predictive auto` to restore the saved default. The controls for bandwidth, quality and frame rate apply to the current connection. For a manual build, enable `FREERDP_SHADOW_ADAPTIVE=1`, set `FREERDP_SHADOW_PREDICTIVE` to the desired level and enable `FREERDP_SHADOW_CONTROL=1` for live control.

### Keeping CPU costs predictable

From 0.6.4, [CPU scheduling on Linux](cpu-scheduling.md) also responds to the time that input, speaker and capture threads spend waiting to run. The same predictive setting controls both features. CPU pressure can activate lightweight input prioritization on a fast LAN without cutting the link budget. The server can reduce the number of simultaneous graphics jobs, split channel work into shorter batches and delay optional detail. These adjustments leave the user's Linux priorities intact.

The [scheduler](../../server/shadow/shadow_predictive.c) measures CPU time on its own thread. One second of medium effort allows about 200 milliseconds of additional work. Credit accrues with elapsed time. The server saves at most 100 ms of unused allowance, or 20 ms of CPU time at medium. An idle session therefore cannot build up a large burst of work to spend on the next keystroke.

Classification and resampling periodically check for expired credit. Work already in progress can run past a boundary, and the next batch pays down that debt. The estimator still needs to sample while automatic scheduling is inactive. If encoding repeatedly consumes most of the available frame interval, even a manual setting can drop temporarily to low. The configured choice remains intact.

This is a **budget for extra work**. Desktop capture, normal compression, transport, rendering on the client and the applications themselves have their own costs. Whole-process CPU usage can exceed one core.

## From a key event to a visible update

[Mosh](https://mosh.org/) inspired the emphasis on feedback. In [*Mosh: An Interactive Remote Shell for Mobile Clients*](https://mosh.org/mosh-paper.pdf), Keith Winstein and Hari Balakrishnan describe how a terminal client can predict some local echoes while it waits for the server. In a desktop session a key may instead trigger a shortcut, complete a composition, enter a password field or change focus. Windows App sees rendered graphics and lacks a terminal's model of the application.

Console RDP predicts **which pixels to send next**. It never draws a guessed character. The time from the tablet to Linux, the application's response, the return trip and client display time all still count.

1. **Receive input.** An accepted RDP key press starts a short timing window. Releases have no priority effect. The [input handler](../../server/shadow/shadow_input.c) sends the real event through normal desktop input. Its scheduling hint contains timing information independently of which character was entered.
2. **Look for a fresh capture.** On X11 a coalesced wake request can advance capture and query the focused window's bounds. On Wayland the encoder waits for the compositor to deliver a new frame. Without usable focus coordinates it relies on timing and visible changes.
3. **Find a likely update.** The [activity tracker](../../server/shadow/shadow_activity.c) samples neighboring pixels in changed 64 × 64 tiles. Long runs of equal color are common in terminals, editors and menus. The tracker favors changes near the previous input area and discounts tiles that have been moving repeatedly. An active window can contain several panes, so its bounds alone would do a poor job of separating a shell from a system monitor.
4. **Send a small group.** On compatible tile paths the encoder can send a lossless Planar patch, a cached tile or a solid fill. It can crop to the changed rectangle where it has a suitable reference. It defers lower-priority areas, then compares the newest desktop against what it actually sent. This avoids replaying obsolete intermediate graph updates.
5. **Follow the output.** Nearby changes keep the priority area alive for a short time. A click can reset it. When there is no likely match, the server can rotate through small batches of background updates until the priority interval ends. An urgent update can bypass ordinary pacing once, subject to queue protection. It cannot overtake bytes already in flight.

The wire format stays standard. See Microsoft's [RDP input events](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpbcgr/76c4dd59-7ba0-445d-a03c-885212ab80f6) and [graphics surface updates](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/fb919fce-cc97-4d2b-8cf5-a737a00ef1a6).

### Privacy and limits of the heuristic

The predictor does not read the document, query the application's text, request accessibility access, perform OCR or store a key history. Normal RDP input processing necessarily receives the key events, and the desktop encoder handles screen pixels. It keeps reference pixels in memory for comparison, copies and repairs. Treat the connected client as an authorized viewer of the shared desktop.

A blinking caret, animated text or a dashboard in the same window can mislead the heuristic. A very slow application can miss the priority interval. Scaling on the client can soften even a lossless patch. No metric contains the text, a screenshot, a window title or the position of the inferred input area. Activity states and event counts can reveal when someone is using the machine, so keep monitoring access private.

## Drawing with a pen

The [RDPEI worker](../../server/shadow/X11/x11_touch.c) injects admitted pen samples in order using a snapshot of display geometry. It can map a contact without waiting for a surface being encoded. X11 coalesces requests for an early capture and follows up at roughly 16 ms intervals to catch delayed paint. A Wayland compositor controls its own capture timing.

For a peer with a valid tile reference, [pen selection](../../server/shadow/shadow_pen.c) runs before keyboard, pointer, motion and idle work, even on a healthy link, with predictive scheduling off or with its CPU budget spent. The newest eligible tip gets the first changed 64 × 64 tile and its eight neighbors. The server walks recent segments backwards, selecting up to 12 changed tiles per frame. A short history of at most 64 positions guides selection for 150 ms. Hover can move the brush outline. Lifting the pen ends the segment, and separate strokes never share a connecting line. Cancellation and layout changes clear the hints.

The frame also erases and redraws an embedded cursor when required. Only delivered tiles advance the comparison image. The rest stay eligible for the next pass. Lossless Planar patches can update an exact reference. Otherwise the server can send a fill, a lossless tile or a full-resolution Progressive or RemoteFX tile. A later brush-outline erasure can retain lossless detail without promoting unrelated changes. Pen frames skip video downsampling and ordinary background pacing. They still respect blocked output, transport queues, the frame limit and the configured maximum frame rate.

Adaptive video can switch temporarily to Progressive when the client negotiated it and a previous frame can seed the tile reference. Whole-frame paths and initial refreshes cannot isolate a stroke. A report that arrives during an encode cannot preempt work already in progress or bytes already on the wire.

See the [iPad drawing check](ipad.md#check-apple-pencil-in-gimp) and [pen metrics](../../telemetry/observability.md#pen-input-and-drawing). A matching frame means a fresh capture changed near the pen. The server cannot tell which application painted those pixels.

## Cursor response under load

Many clients render a native RDP pointer locally. On a 30-bit X11 desktop Console RDP can also draw the pointer into the captured image so it stays visible in Windows App. With an embedded pointer, every movement has to travel to the server and the changed pixels have to travel back.

When predictive scheduling is active, the X11 backend can wake for an admitted pointer event. It coalesces wakeups at a 16 ms interval and reads the latest cursor shape even when Xlib has already queued the event. For Progressive or RemoteFX graphics with Planar support, the encoder identifies changed tiles that intersect the last delivered cursor or its new visible bounds. It sends the erasure and replacement together at full detail, even when intermediate positions were skipped. Hiding the pointer only requires the erasure. Hovering over a link can update the shape without moving the pointer.

The scheduler keeps scrolling copies atomic and gives competing animation regular turns. Cursor updates can pass video pacing and background byte debt, subject to the transport queue and frame limits. Cursor-only frames do not count as key echoes or feed the video quality controller. The [measurements](adaptive-results.md#cursor-response-under-load) include visible positions per second as well as latency, so dropping most of the positions cannot masquerade as smooth motion.

The specific tile scheduling requires reliable cursor bounds. A Wayland compositor that supplies a precomposited image without cursor metadata keeps the usual graphics path. Native RDP pointer redirection also remains independent. Use `pointer_frames` in `rdpctl status --json` or `console_rdp_predictive_pointer_frames_total` in Prometheus to check for prioritized frames.

## Scrolling and restoring detail

**Scrolling.** Mouse-wheel events and detected moves temporarily suppress video filtering. Detail repairs wait for the affected tiles to settle. The [move planner](../../server/shadow/shadow_rfx_dirty.c) compares a candidate shift against a previously transmitted surface. When it can reuse a rectangle safely, it sends an [RDP surface copy](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/0b19d058-fff0-43e5-8671-8c4186d60529) together with corrections in one frame. Newly exposed lines still need fresh pixels. If the reference is incomplete or the shift cannot be confirmed, the server encodes the changes normally.

**Stable text.** A copy can propagate compression artifacts. The [detail pass](../../server/shadow/shadow_detail.c) invalidates stale progressive references and schedules corrections from the source snapshot. It tracks stability per tile. With suitable client support, text-like tiles become eligible for a lossless repair after roughly a quarter of a second of stillness. One animated corner no longer has to reset every other tile's timer.

**Returning to Wi-Fi.** A terminal can still look soft when the link has already recovered. With both quality and predictive scheduling on `auto`, the server now remembers which tiles still need detail as it leaves network adaptation. A scrolling pane can keep moving while the terminal sharpens, even if the terminal never repaints. The trigger is sustained improvement in the measured link. The server has no way to identify the client's network type from these measurements.

The recovery pass uses one byte per tile and reads the encoder's existing snapshot. It inspects up to 64 tiles per text scan, sends eligible text first where the client supports Planar graphics, then works on remaining image tiles. A fresh update or the destination of a scroll copy retires the affected tiles from that pass. A layout reset discards the list. If CPU pressure interrupts recovery, the next return to normal scheduling picks up the unfinished work.

Batches are at least 60 ms apart. Their encoded size sets the next delay, targeting at most a quarter of the current bitrate for this work on average. Typing, speaker backlog and transport congestion can postpone a batch. After 12 seconds without progress or a typing deferral, any remaining work falls back to ordinary idle cleanup. The [network switch test](adaptive-results.md#network-recovery-in-064) measures the resulting pixels at the client.

**Still images.** Once eligible text is clear and typing pauses, stationary photos become candidates for native-detail repairs. The server can send a Progressive upgrade when the reference is valid, or encode a fresh high-quality tile. It limits the size and frequency of these batches using the estimated delivery budget. Background repair can pause during scrolling or congestion. Native detail here means the full resolution of the shared surface. A high-quality photo can still have compression differences.

**Video.** Sustained changes across a substantial area of non-text tiles indicate media. The server starts with a target of up to 15 fps, bounded by the configured frame rate. When frames exceed the budget it can reduce detail in moving photographic tiles by averaging blocks while preserving the desktop dimensions and input coordinates. It keeps the original source pixels for future comparisons. When conditions improve it increases detail before raising the frame rate in steps. Typing and scrolling can temporarily interrupt that progression. A weak link may never support 15 fps, especially at 4K.

### Watching motion settle

![Video frame rates averaged after the first second and over the final five seconds](benchmarks/settled.svg)

With a 30 fps synthetic source on the 2 Mbps link, the candidate delivered **14.9 fps** after the first second and **16.6 fps** over the last five seconds. Maintaining that cadence cost spatial detail. The 8 Mbps trial showed a different tradeoff. The client displayed fewer frames, but their p95 age fell from 470 to 158 ms. On the 30 Mbps trial the old server delivered both more frames and lower p95 age. The [full video measurements](adaptive-results.md#movement-and-detail) include both the short and longer runs.

## How the server estimates the link

The [network model](../../server/shadow/shadow_predictive.c) runs alongside FreeRDP's [existing measurements and pacing](../../server/shadow/shadow_performance.c). It does not replace TCP congestion control, force UDP on a client or send a new speed test. It keeps separate models for TCP and reliable RDP-UDP. Scheduling follows the transport carrying graphics. An open UDP tunnel alone says little about where graphics are going.

### 1. Measure delivery, delay and local queues

On Linux, TCP observations can include smoothed RTT, minimum RTT, bytes acknowledged, bytes waiting to be sent, retransmissions and the kernel's delivery-rate sample. The available fields depend on the running kernel. A delivery rate cached on an idle socket is not a fresh sample. If the application simply had less to send, a low measured rate says little about the link's upper limit. The model treats application-limited observations as a lower bound.

For UDP, the model uses tunnel RTT, queued bytes and sent-byte progress. To avoid counting retransmissions or a growing number of outstanding packets as successful delivery, it subtracts an allowance for both. When window size and RTT are available, it caps the rate at one send window per RTT. This remains an indirect estimate. A transport change raises uncertainty so the previous path's confidence cannot carry over unchecked.

RDP feedback provides a second check. A client's [frame acknowledgement](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/0241e258-77ef-4a58-b426-5039ed6296ce) indicates that it decoded a logical graphics frame. The client may report outstanding graphics bytes, omit queue information or suspend acknowledgements. Decode delay can signal overload even on a fast link, so the server considers late acknowledgements separately from network RTT.

### 2. Forecast the queue

The delay estimator is a two-state Kalman filter. It tracks the current round-trip time and how quickly that time is changing. Each observation updates both the estimate and the uncertainty. An isolated outlier on an empty queue can be ignored. Repeated jumps, a long gap or a sustained change of baseline cause the estimator to reconsider its old assumptions.

The rate estimator works on the natural logarithm of delivered kbit/s. A doubling on a slow connection then looks like a doubling on a fast connection. A sharp drop from a busy sender can increase uncertainty rapidly. New evidence gets more weight when uncertainty is high. As observations age, confidence falls and the scheduler leaves more room for other traffic.

The server combines the local backlog with the delay above baseline. This approximation uses milliseconds and decimal kbit/s.

```text
local delay      = 8 × queued bytes / estimated kbit/s
excess delay     = max(0, filtered RTT − baseline RTT)
forecast delay   = max(0, local delay + excess delay + trend × horizon)
```

The forecast looks roughly one RTT ahead, bounded to 100–250 ms. The trend is measured in milliseconds per second, so the horizon in the expression above is in seconds. For example, 40,000 unsent bytes at 8,000 kbit/s already represent 40 ms in the local queue, even before a packet travels across the network.

### 3. Apply pressure and recover gradually

The scheduler uses three pressure levels. The table shows the current transport thresholds before confidence and the configured ceiling affect the working rate.

| Level | Examples of evidence | Initial allowance from the estimated rate |
| --- | --- | --- |
| 0 | No immediate backlog | 90% |
| 1 | New retransmissions, over 25 ms of unsent data or a forecast above 60 ms during delivery | 75% |
| 2 | Over 90 ms of unsent data or over 140 ms of excess path delay during delivery | 60% |

The client can trigger extra caution independently. Outstanding frames with overdue acknowledgements or a large reported decode queue can raise pressure even when the transport looks fine. A short hold avoids switching policy every time a single sample changes.

Automatic mode watches for sustained pressure or an RTT around 70 ms or more. On a short path it waits half a second for confirmation so a brief Wi-Fi burst is less likely to trigger it. On longer paths it can react after roughly 100 ms of corroborating samples. It can start at low effort even with pressure at zero. That helps an interactive session on a long, otherwise clear path without immediately restricting redirected devices. Persistent backlog can raise effort. After about three seconds of healthy feedback, automatic mode returns to the established rendering path. Sampling targets 50 ms during active adaptation and 250 ms when quiet.

`safe_kbps` is a working graphics budget with headroom, bounded by the configured ceiling. It informs frame pacing and the amount of detail that can be sent in a batch. It does not enforce a hard link-wide data quota. A single repaint may exceed the budget, and device data and transport overhead also use bandwidth.

## What happens to shared devices

The same per-session pressure signal reaches the [media helpers](../../server/shadow/shadow_media.h). On a pressured connection recent typing or scrolling can escalate the device response. At zero pressure the scheduler requests no extra limits. Device setup, consent and read/write permissions stay unchanged.

| Device | Moderate pressure | Heavy pressure | How it recovers |
| --- | --- | --- | --- |
| [Drives](../../server/shadow/X11/x11_drives.c) | Up to 16 KiB per file request | Up to 8 KiB | Subsequent requests can return to 128 KiB. Each read or write still completes or reports its error. |
| [Camera](../../server/shadow/X11/x11_camera.c) | Up to 10 new frame requests/s | Up to 5 new frame requests/s | The camera resumes its normal pull rate. Transit and decoding already count toward the interval. |
| [Speakers](../../server/shadow/shadow_rdpsnd.c) | Keep the current format | Reserve speaker bandwidth and reduce background work before adjusting bitrate | Restore the negotiated rate in steps. Encoders that require a restart wait for a pause. |
| [Microphone](../../server/shadow/X11/x11_microphone.c) | Keep the current format | Request a matching lower rate on an active stream | Wait for client confirmation, then request the original rate when conditions recover. |

A smaller file request reduces the size of a burst. Its effect on total throughput depends on round-trip time. Camera pacing happens before the next request so it does not deliberately drop dependent frames after transmission. Closing the last local consumer still ends on-demand capture.

The microphone sends at most one outstanding rate request. A client can acknowledge the format and continue using its previous encoder settings. Use measured byte rates to check savings. PCM remains unchanged.

### Coding with music

In 0.6.4 the scheduler protects both key feedback and sound. A movie or a terminal dashboard can otherwise refill the transport queue the instant you stop typing. On an ordered connection, even a small audio packet must wait behind those bytes.

When predictive scheduling is active and speakers are streaming, the [playback policy](../../server/shadow/shadow_playback.h) reserves the larger of the nominal and recently measured audio payload rate, with 48 kbit/s of allowance for framing and transport overhead. It keeps some capacity available for input feedback. After the last key, discretionary graphics start at about one third of the remaining budget. Following a 350 ms pause, the budget gradually returns to normal over two seconds. Image repairs wait during this recovery.

**Switching windows and scrolling.** Breaking a large update into tiny independent repaints can leave the previous window visible in patches. The server keeps the scroll copy and its corrections together. On TCP, the [channel manager](../../libfreerdp/core/server.c) paces the fragments of an admitted graphics frame, letting audio through between batches. The peer checks for pending fragments every few milliseconds and waits for the frame to drain before starting another. A keystroke reduces the budget for starting background work. Work already in flight keeps the available wire rate so a key echo can follow promptly. RDP-UDP uses its own congestion window.

**Listening to the receiver.** On long TCP paths the graphics allowance shrinks gradually between 180 and 300 ms of baseline RTT, up to a 40% margin. A recent speaker confirmation more than 90 ms above baseline cuts the allowance by up to half. The larger of the two margins applies. The extra cut fades within 1.5 seconds of the last slow observation. A delayed confirmation alone cannot trigger an audio format change. Confirmations include the return trip and some clients omit them entirely.

**Large changes on slow links.** For a Progressive first pass with at least 768 changed tiles and a TCP graphics pace below 1.8 Mbps, the server can defer more detail to the upgrade. This preserves the surface dimensions and leaves urgent typing and scroll copies alone. While audio confirmations stay prompt and the send queue stays empty, a preview can probe for spare bandwidth by up to 8 KiB per round trip. Probing stops when feedback stalls. The [tablet test](adaptive-results.md#switching-windows-with-a-tablet-sized-desktop) checks scene coverage and scroll position separately.

**Protecting the next packet.** The capture queue counts 48 kHz stereo sample frames so small capture callbacks cannot fill a fixed message allowance. It has room for 150 ms of pending audio. This is a backstop for a stalled sender. The sound worker normally submits audio as soon as it is ready. After a quiet interval on a constrained connection, the server can send up to 140 ms of the suppressed silence just before the first new samples. This provides the receiver with a short playback reserve. The reserve expires naturally during pauses. During continuous music the server preserves the sample sequence. Network, codec and client buffers add their own latency.

For AAC-LC over Wave2 the desktop monitor advances the playback timestamp by 1,024 samples per emitted access unit. It keeps the fractional milliseconds across packets so callback batching and bitrate changes do not introduce a clock jump. A new run after suppressed silence starts from the source clock.

**When the connection deteriorates.** The scheduler holds background repairs, limits camera and drive requests and reduces moving picture detail. Sustained speaker queue buildup, delayed submissions or transport backlog can take video down through 15, 10, 5 and 2 fps. At the most severe level only occasional background refreshes remain. A keypress or a high round-trip time alone cannot trigger a speaker quality change. If the network stops carrying packets for longer than the client has buffered, the server cannot prevent an underrun.

| Speaker codec | Normal target | Reduced target | Emergency target |
| --- | ---: | ---: | ---: |
| AAC-LC stereo | 128 kbps | 64 kbps | 24 kbps |
| Opus stereo | 96 kbps | 48 kbps | — |

A matching bitrate must be offered and accepted, and the client must allow dynamic quality. The encoder changes its target at frame boundaries while keeping the channel, sample rate and speaker layout. Native FFmpeg AAC and supported libopus paths can do this mid-song. Encoders without live control wait until the stream is quiet and the queue has drained. A reduction takes three seconds of persistent pressure. The emergency tier requires continued risk after background video has already slowed and most background work has stopped. This setting can noticeably reduce musical detail. Returning one step takes eight seconds of good conditions, with at least twelve seconds between opposite changes. Variable-rate encoders can exceed a nominal target.

**Checking playback.** Run `rdpctl status` during music for measured and target payload rates, pending time and dropped audio. Use `rdpctl status --json` for per-session counters. The [optional exporter](../../telemetry/observability.md) records timing distributions and losses between scrapes. A server submission or a [client confirmation](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpea/d003889b-2883-431a-aa7c-43015e0c6e28) cannot establish that sound reached a listener. The [isolated tests](../../server/shadow/test/TestShadowSpeakerContinuity.py) also check decoded output on the receiving desktop.

The emergency step is intentionally slow. Under uninterrupted severe backlog, the first reduction can happen at three seconds. The video ceiling reaches 10 fps at three seconds, 5 at 4.5 seconds and 2 at six seconds. After seven seconds, discretionary frames can wait up to a second. Only continued starvation at eight seconds can start the three-second emergency dwell. During recovery the scheduler restores audio quality before relaxing the video ceiling. Fresh typing and pointer feedback retain their priority.

See the [paired speaker and typing tests](adaptive-results.md#music-and-typing-in-063) for measured gaps, latency, video cadence and CPU cost.

## How to measure it

Start with `rdpctl status --json` during normal use. Use `rdpctl watch` if you want a continuous view.

| Fields | Interpretation |
| --- | --- |
| `predictive`, `effective`, `activity` | Saved policy, current effort and the activity inferred by the server. Seeing `auto` with `off` on a healthy link is expected. |
| `baseline_rtt_ms`, `queue_delay_ms`, `forecast_ms`, `pressure` | Compare baseline latency with current and projected backlog. A long path can be clear. |
| `safe_kbps`, `confidence_pct`, `limit_kbps` | Working budget, confidence in recent samples and the configured ceiling. Low confidence is common after a quiet interval. |
| `interactive_frames`, `interactive_bytes` | Frames and payload sent with priority. Several keystrokes can share a frame. |
| `pending_text`, `pending_image` | Work identified on the latest refinement pass. A growing count during heavy motion can be normal. |
| `pointer_frames` | Frames that prioritized the embedded cursor. A healthy auto session can stay at zero. |
| `video_target_fps`, `video_divisor`, `fps` | Motion target, moving-image block size and actual server motion rate. A divisor of 1 uses native detail. |
| `predictive_cpu_us`, `budget_us`, `budget_exhaustions` | Cumulative measured extra CPU, budget per second and denied batches. Compare changes over the same wall-clock interval. |

For longer sessions, see the [Prometheus metrics and example queries](../../telemetry/observability.md#predictive-scheduling-in-060). The optional exporter is off by default. One scrape every 15 seconds can miss an entire typing burst, so use counters and histogram rates in addition to live gauges.

The **input-to-frame** timer begins when the server handles a key and ends at an associated priority frame. **Interactive acknowledgement** extends that interval until the client reports decoding the frame. Neither includes the original client-to-server trip or proves that the user saw the intended glyph. The independent test below checks pixels on a receiving display.

### Reproduce the comparison

The [network harness](../../server/shadow/test/TestShadowPredictive.py) uses two disposable X displays and separate Linux network namespaces. It shapes both directions with Linux traffic control and sends synthetic input through a real FreeRDP client. Use a Linux test environment with network namespaces, veth and netem available. See the script header for dependencies. The build folders need the Shadow CLI, `winpr-hash` and `xfreerdp`.

From the repository root, set `candidate` and `baseline` to the two FreeRDP build directories. Keep the client build, codec, geometry, link and workload identical.

```sh
candidate=build
baseline=build-0.5.2

sh server/shadow/test/shadow_predictive_test.sh "$candidate"
sh server/shadow/test/TestShadowMediaPressure.sh "$candidate"

compare_link() {
  python3 -B server/shadow/test/TestShadowPredictive.py "$1" \
    --client-build "$baseline" --mode "$2" --link typical --size 1920x1080 \
    --scenes typing mixed stable stream scroll video image idle
}
compare_link "$baseline" auto > baseline.csv
compare_link "$candidate" off > off.csv
compare_link "$candidate" auto > candidate.csv
```

Repeat on `lan` and `wifi` to check the healthy path. Choose `--size 2752x1976` for a tablet-sized surface or `--size 3840x2160` for 4K. Use `--right` to put typing on the other side of the animation. Try `--mode ewma` in the harness for comparison with an exponentially weighted moving average. That experimental baseline is separate from the public `rdpctl` choices.

Compare median and tail latency, exact text pixels, motion consistency, image quality after settling, bytes transferred and whole-process CPU together. Faster first paint with lingering scroll artifacts would be a poor trade. Synthetic links can reproduce queueing, delay and loss, but they cannot capture every cellular handoff or Windows App display decision. See the [before and after report](adaptive-results.md) for the actual test conditions.
