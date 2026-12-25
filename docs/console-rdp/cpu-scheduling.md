# Typing and music on a busy Linux desktop

*Console RDP 0.6.4 · [Measured results](#measured-results) · [Linux experiments](#linux-scheduling-experiments) · [Reproduce](#reproduce-the-comparison) · [Metric reference](../../telemetry/observability.md#cpu-scheduling-in-064)*

A build starts on the desktop while you type in a terminal and listen to music. The network is fast. A letter can still arrive late if the thread handling your input is ready to run but has to wait behind dozens of graphics jobs. Sending a smaller picture over the same fast link would address only part of that delay.

Console RDP measures how long its most time-sensitive threads wait for CPU time. When they are falling behind it checks input sooner, submits fewer graphics jobs at once and gives the speaker thread more chances to send data. The local desktop keeps its usual Linux scheduling privileges. A busy terminal or a video may update more slowly while you type.

## Using it

Leave **`rdpctl predictive auto`** and **`rdpctl quality auto`** selected. There is no extra service to enable. The optional exporter lets you inspect the same decisions over time.

| Command | Effect |
| --- | --- |
| `rdpctl status` | Show the current CPU state, eligible logical CPU count, any visible quota and the graphics worker limit. |
| `rdpctl status --json` | Inspect thread waits, work queues and session counters. |
| `rdpctl predictive low`, `medium` or `high` | Set the [analysis budget](adaptive-graphics.md#controls-and-cpu-budget) and keep CPU adaptation enabled even with a manual quality choice. The server can still back off under pressure. |
| `rdpctl predictive off` | Disable both CPU and link prediction. Clear the adaptive worker limits. The existing encoder and transport continue to operate. |

The packaged service remembers the predictive setting. With predictive mode on `auto`, selecting `quality sharp` or `quality responsive` turns both predictors off until you return to `quality auto`. A zero worker limit in JSON means normal parallelism. It doesn't mean all work has stopped.

## Two sources of delay

| What you see | What to check | What changes |
| --- | --- | --- |
| Typing lags while the host compiles code, even over LAN | Runnable wait for the peer, capture or audio thread. Look for CPU throttling and rising worker queue times. | Lightweight input priority can activate while the link estimate and bandwidth ceiling stay intact. |
| The picture catches up in bursts and audio confirmations arrive late | RTT, retransmissions, frame acknowledgements and queued bytes. Compare those with the speaker queue and channel lock. | The [network predictor](adaptive-graphics.md) can pace graphics and adjust media within the negotiated formats. |
| Both groups of measurements rise | Check when each started. A busy client can also acknowledge frames late. | CPU limits and network pacing can operate together. An expensive graphics analysis mode may temporarily reduce its effort to low. |
| CPU usage is high but runnable waits, queues and audio timing look healthy | Check delivered frames and local input latency. | High utilization alone doesn't trigger a slowdown. |

Speaker timing measures submission and feedback at the server. Late confirmations can indicate a transport or client problem even when every sound packet left the server on time. Only a receiver-side measurement can show a gap in the decoded sound.

## What the controller measures

The [CPU controller](../../server/shadow/shadow_scheduler.c) samples on the connection thread about every 250 ms during motion, audio or pressure. Quiet sessions use a one-second interval. Capacity discovery runs about every five seconds. The hot path does not launch a command, query systemd over D-Bus or poll the entire process table.

- Linux `schedstat` supplies cumulative CPU time, runnable wait and dispatch counts for the connection thread, the speaker thread and the shared capture thread when available. The controller divides the **largest** wait increment by elapsed wall time. Adding concurrent waits would overstate the delay. Time asleep waiting for an event doesn't count.
- The process affinity mask includes restrictions from cpusets. Sibling information in sysfs identifies logical CPUs sharing a physical core. The tightest finite `cpu.max` along the visible cgroup v2 hierarchy represents the CPU budget. A quota of 1.5 cores can be consumed in a short burst on several threads.
- The service cgroup's `cpu.stat` reports actual throttling. The change in `cpu.pressure` for `some` estimates the fraction of time at least one task waited for CPU. `cpu.weight` is context for interpreting competition between sibling groups. Console RDP reads these values and leaves them unchanged.
- Timing around the channel lock, speaker submissions, graphics passes and worker dispatch helps distinguish runnable wait from delays within the server. These measurements can overlap. Summing them would double-count some waits.

Missing files disable the corresponding measurement. For example, a container may hide an ancestor's quota, or the kernel may supply no usable wait accounting. The controller does not request additional privileges. The exporter omits unavailable values and publishes fixed role labels without process IDs or cgroup paths.

### How pressure changes

Two moving averages give the newest wait fraction weights of ¾ and ⅛. The larger average drives the decision. The fast one catches sudden contention. The slower one reduces oscillation between short bursts.

| State | Typical trigger | What yields first |
| --- | --- | --- |
| Healthy | No sustained contention | Keep the usual rendering path, respecting affinity and quotas. |
| Busy | At least 3% runnable wait, or 1% with supporting evidence | Check input early. Cap graphics parallelism at physical core count when known. Limit optional detail batches to a 32 KiB target. |
| Contended | At least 10% wait, 3% with supporting evidence, or new quota throttling | Allow one fewer graphics job where possible. Target 8 KiB detail batches, 16 KiB drive chunks and 100 ms between camera requests. |
| Saturated | At least 30% wait, or throttling alongside a graphics stall | Halve the remaining graphics parallelism where possible. Reduce drive chunks to 8 KiB and space camera requests by 200 ms. |

Supporting evidence means at least 10% CPU pressure in the group, a graphics pass taking at least 24 ms, or average worker queue delay of at least 1.5 ms. The controller normally requires two consecutive samples asking for a higher state. A recent speaker timing gap or a speaker lock wait of at least 5 ms can trigger an immediate move to contended or higher if at least 2 ms of runnable wait, throttling or a worker stall corroborates it. A slow channel lock alone can shorten drains without cutting graphics parallelism.

After three seconds of lower pressure the controller moves down **one** step. A saturated host therefore needs at least nine seconds of consistently healthy readings to return to normal. An overloaded machine can still miss these intervals.

### Where work can yield

The [connection loop](../../server/shadow/shadow_client.c) checks for input before graphics during CPU pressure and checks again after a pass that took at least 2 ms. It skips optional end-of-pass refinement after 4 ms. When motion persists, a due repair gets another opportunity before background work roughly every 400 ms, subject to input, audio, transport and screen-layout checks. An individual encoder call can exceed these intervals.

The [channel manager](../../libfreerdp/core/server.c) can yield the shared lock after 32 queued items. A partially drained queue stays signalled. Independent data such as speaker audio can pass paced graphics, while a due graphics fragment gets a turn even during a long transfer. Ordering barriers including channel close still flush all preceding fragments. Batches bound ordinary work, with no hard upper bound on a blocking transport write.

Progressive and RemoteFX encoders group tiles into jobs and write the encoded output in the original order. The limit applies per encoder. The shared thread pool remains unchanged. At most 16 jobs are requested when a limit applies. Keeping two jobs available even on one pinned CPU lets the peer avoid encoding a whole batch inline. A hard quota of one core or less can reduce the limit to one. Large native X11 captures use at most four bands and observe CPU eligibility separately. Portal capture reports scheduling delays but uses the compositor's own capture path. Hardware codec internals are outside this job limit.

The service does not set real-time scheduling, pin CPUs, renice desktop processes, alter cpusets or install a systemd priority override. The [speaker policy](adaptive-graphics.md#coding-with-music) still governs buffering and bitrate. CPU pressure alone does not renegotiate music or microphone formats.

## Measured results

**The clearest benefit was on one heavily contested CPU.** With four other tasks competing to run there, the median time by which 95% of typed characters were visible fell from 41.46 to 27.26 ms. Movie playback improved from 19.89 to 25.67 fps. With ample CPU on a fast link the two builds were within 0.05 ms at p95 and both showed 30 fps.

![Median p95 typing delay and visible movie frames per second across four CPU and network profiles](benchmarks/scheduling.svg)

The chart covers 24 recordings. A separate pair with a local X11 input probe brings the total to 26 sessions and 5,440 remote keystrokes. All pairs used the same 0.6.3 Linux viewer. Each entry below compares **0.6.3 → 0.6.4 candidate** using the median of three per-run results. CPU percentages refer to the server process, with 100% representing one logical CPU.

| Server workload | Visible key p95, ms | Visible key p99, ms | Movie fps | Movie with animated panel, fps | Server CPU |
| --- | ---: | ---: | ---: | ---: | ---: |
| Unrestricted, LAN | 34.16 → 34.21 | 37.47 → 38.07 | 30.00 → 30.00 | 30.00 → 30.00 | 47.04% → 45.79% |
| Two CPUs, two competitors, LAN | 36.21 → 35.91 | 38.76 → 39.15 | 30.00 → 30.11 | 29.89 → 29.89 | 37.70% → 33.07% |
| One CPU, four competitors, LAN | 41.46 → 27.26 | 48.00 → 47.37 | 19.89 → 25.67 | Short run | 30.42% → 33.46% |
| Two CPUs, two competitors, 8 Mbps | 162.45 → 161.62 | 188.50 → 174.77 | 16.11 → 16.56 | 15.44 → 15.78 | 19.40% → 17.67% |

**Sound.** The [recording and alignment checks](adaptive-results.md#music-and-typing-in-063) found no audio interruptions, speaker faults or stalled scenes in either build. The trial therefore cannot establish a reduction in audible glitches. Playback started about 20 ms later on the unrestricted LAN candidate in two of three runs. Estimated median onset went from 167 to 187 ms there, from 168 to 167 ms on the loaded LAN and from 391 to 391 ms on the shaped link. Onset estimates include recording and playback buffer timing. A delayed start is distinct from a gap during playback.

**Cost and local responsiveness.** The controller's own sampling and decision time was a median 0.0413% of one CPU across the 13 candidate sessions, with a maximum of 0.0493%. This excludes capture, encoding and other instrumentation. On the single CPU, higher video throughput cost 3.04 extra percentage points of server CPU and timer wake-up p99 rose from 0.089 to 0.727 ms. The separate local test ran a third X11 display on the same two loaded CPUs and measured 677 synthetic keys per build. Local key-to-pixel p95 went from 0.439 to 0.450 ms. It excludes compositor and panel latency.

**Test conditions.** The host was an eight-core Ryzen 7 9700X with SMT and a Linux 7.3.11 Liquorix kernel. The server captured a 1920×1080 depth-30 X11 desktop, used Progressive graphics over TCP, automatic predictive mode and AAC stereo with dynamic bitrate allowed. The private LAN profile had 2 ms round-trip delay and 1 Gbps each way. The shaped link had 150 ms round-trip delay, 8 Mbps toward the viewer and 3 Mbps back. Neither added random packet loss. The three longer profiles used 72-second sessions. The single-CPU and local diagnostics ran for 34 and 36 seconds each. Movie fps counts distinct client-visible frames in a separate movie scene. Typing can still slow concurrent animation.

The loaded tests ran in pairs on separate physical cores. Other host work, including a backup overlapping the third loaded pair, could contribute noise. All completed scored trials are included in the [per-run data](benchmarks/scheduling.csv). The comparison used a frozen candidate before final fixes to immediate live-control replies and progress under a continuously full channel queue. Separate integration and channel tests cover those changes. These results describe a synthetic Linux workload. Mobile radio transitions, Windows App decoding and real iPad audio buffering need separate testing.

**Recovery check.** Two additional diagnostics used both SMT siblings on one physical core. After four competing tasks stopped, the controller returned from contended to healthy within six seconds. Further panel animation triggered another period of pressure. The 52-second LAN run delivered 30.00 movie fps with 34.92 ms typing p95. A separate 36-second Wi-Fi simulation with two continuous competitors reached 29.56 fps with 61.48 ms typing p95. Neither run flagged an audio fault. These single runs illustrate the response to load and are excluded from the paired medians.

## Linux scheduling experiments

In a separate two-vCPU VM with a stock Ubuntu 26.04 kernel, one busy process and the server shared a vCPU. They ran in sibling CPU cgroups. The other vCPU ran the client, the synthetic displays and the sound source. Each burst measured 24 keystrokes with animation and active AAC playback. Each row gives medians of three runs, except for the final column which sums late speaker events. The [20-run CSV](benchmarks/scheduling-vm.csv) includes outliers and two additional quota tests.

| Server and test setting | Key p95 | Server CPU, one core | Exact glyphs at 400 ms | Late speaker events |
| --- | ---: | ---: | ---: | ---: |
| 0.6.3, default | 79.32 ms | 28.04% | 16.67% | 5 |
| 0.6.4, default | 38.07 ms | 17.25% | 100% | 0 |
| 0.6.4, CPU weight 150 | 54.51 ms | 28.40% | 100% | 2 |
| 0.6.4, CPU weight 200 | 35.64 ms | 21.42% | 100% | 1 |
| 0.6.4, nice +3 | 46.85 ms | 23.48% | 100% | 0 |
| 0.6.4, nice +5 | 49.30 ms | 22.67% | 100% | 1 |

**Decision.** Keep Linux defaults. Doubling the service's weight from 100 to 200 slightly improved median typing p95 in this sample, but its worst burst reached 82 ms and it recorded a late speaker event. A larger share for the entire service would also favor bulk work over competing applications. Increasing nice for the entire service delayed interactive work too. The fixture used affinity to induce competition. It doesn't establish that pinning would help on a real desktop.

The VM measured server counters without recording the decoded waveform. There were no reported speaker drops, capture holes or send errors. Both quota stress tests recorded four late submissions each. A 0.16-core limit exercised direct throttling. A one-core parent budget above a 1.3-core service cap exercised ancestor discovery. No user-space policy can spend CPU time denied by a hard quota. The VM did not exercise real-time scheduling, a Wayland compositor or mobile playback.

These are small samples. The baseline includes a 528 ms p95 outlier. Other isolated workloads ran on the host during part of the VM experiment. Use the VM data to compare policies within the guest, and the longer trials above to evaluate decoded audio.

## Reproduce the comparison

For a quick check of the published data, run the following from the repository root with Python 3.

```sh
python3 -B docs/console-rdp/benchmarks/scheduling.py
python3 -B docs/console-rdp/benchmarks/scheduling_plot.py
```

For fresh measurements, use the [integration build and dependencies](maintainers.md#integration-tests) and the [audio fixture](../../server/shadow/test/TestShadowSpeakerContinuity.py). Use a dedicated Linux test host with user and network namespaces, Xvfb, PulseAudio and network shaping available. Check sibling pairs with `lscpu -e=CPU,CORE`. This example assumes CPUs 4 and 5 are separate physical cores. The [test](../../server/shadow/test/TestShadowScheduling.py) pins only its own processes. It creates synthetic input, private displays and a private link. The generated sound recordings and per-event logs can be large.

```sh
# OLD and NEW point to separate CMake build trees. Keep the viewer fixed.
out=$(mktemp -d)
python3 -B server/shadow/test/TestShadowScheduling.py "$NEW" \
  --client-build "$OLD" --link typical --cpus 4,5 --load 2 \
  --out "$out/new-loaded-typical-1"
```

Repeat with `"$OLD"` as the server and `old-loaded-typical-1` as the output. Use the [profile matrix and naming convention](benchmarks/scheduling.py) for all pairs, interleaving old and new. Pass `"$out/old" "$out/new"` to `scheduling.py` to regenerate the aggregate CSV. Use `--step` for a diagnostic where load starts and stops during the session.

The [cgroup smoke test](../../server/shadow/test/TestShadowCgroup.py) requires a disposable guest with delegated cgroup v2 CPU control. Run each setting in a new user scope. The test exercises real counters and relative weights in the guest. It makes no changes to the installed desktop service.

```sh
systemd-run --user --scope -p Delegate=cpu \
  python3 -B server/shadow/test/TestShadowCgroup.py "$NEW" --client-build "$OLD"
```
