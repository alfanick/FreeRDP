# Console RDP observability

Console RDP includes an optional Prometheus exporter. **Telemetry is off by default.** Setup never asks about it. Prometheus pulls metrics from your desktop. Console RDP sends nothing to a hosted monitoring service.

## Enable it for your desktop user

Run these commands as the user who runs Console RDP. No root access or RDP reconnect is needed.

```sh
rdpctl telemetry on
rdpctl telemetry status
rdpctl telemetry status --json
```

By default the exporter follows the RDP address and interface in `~/.config/console-rdp/network.conf` on **TCP port 9339**. The command prints the current metrics URL. If the selected interface disappears or its address becomes ambiguous, the exporter closes the listener. The user manager retries every 10 seconds. Update your Prometheus target if the IP changes.

**Anyone who can reach this port can read the metrics.** The endpoint uses plain HTTP without authentication. RDP encryption and the desktop password do not protect this separate port. Prefer loopback for a local collector, or a private VPN address with access restricted to your collector. For a public network, put a TLS proxy with authentication in front of a loopback listener.

To change the listener, run one of these commands. An explicit address selects a local IP and port independently of the RDP interface. Use brackets for IPv6. Wildcards `0.0.0.0:9339` and `[::]:9339` expose all interfaces of the selected address family, including public interfaces.

```sh
rdpctl telemetry on 127.0.0.1:9339
rdpctl telemetry on '[::1]:9339'
rdpctl telemetry on 10.23.0.8:9339
rdpctl telemetry on                 # Return to the RDP interface and port 9339
```

`on` saves the bind setting in `~/.config/console-rdp/telemetry.conf` and enables a separate `console-rdp-telemetry.service` under `systemd --user`. It runs while your user manager is running, even when the desktop server is idle or stopped. It does not enable lingering. `off` stops and disables this unit and removes its bind configuration.

```sh
systemctl --user status console-rdp-telemetry.service
journalctl --user -u console-rdp-telemetry.service -n 30
rdpctl telemetry off
```

## Check the endpoint

From the collector, substitute the address printed by `rdpctl telemetry status`. A local request to your own VPN address may arrive over loopback and miss an interface-bound listener.

```sh
curl -fsS http://10.23.0.8:9339/healthz
curl -fsS http://10.23.0.8:9339/metrics
```

`/healthz` returns `ok` when the exporter answers. Prometheus adds `up` for scrape success. Use `console_rdp_server_up` to check the desktop server independently. These checks do not attempt an RDP login.

| `console_rdp_server_state_info` label | `console_rdp_server_up` | Meaning |
| --- | ---: | --- |
| `state="connected"` | 1 | An authenticated client is sharing the desktop. |
| `state="idle"` | 1 | The server is reporting normally with no client connected. |
| `state="stopped"` | 0 | No fresh sample and systemd confirms that the RDP unit is inactive. |
| `state="unhealthy"` | 0 | No fresh sample and the exporter cannot confirm a normal stop. This can appear briefly at startup. |

The server publishes a snapshot about once a second through a private user socket at `$XDG_RUNTIME_DIR/console-rdp-telemetry.sock`. A sample becomes stale after 10 seconds. The exporter then withholds server counters, histograms and session details. It reports zero active sessions for a confirmed stop and omits that gauge when the count is unknown. Check `console_rdp_exporter_sample_age_seconds` and `console_rdp_exporter_collection_errors_total` for delayed or rejected samples.

Metrics expose activity patterns, including when someone connects, types, uses a camera or transfers files. They exclude key values, pointer coordinates, clipboard contents, filenames, device identifiers, media contents, credentials and client addresses. Scraping cannot control the session or turn on sharing.

## Configure Prometheus

Add this job to `scrape_configs`. Replace the example private address with your listener. The example uses a single target per host. Set `host`, `site` and `service` in Prometheus and let it assign `instance`.

```yaml
scrape_configs:
  - job_name: console-rdp
    scrape_interval: 15s
    scrape_timeout: 5s
    metrics_path: /metrics
    static_configs:
      - targets: ["10.23.0.8:9339"]
        labels:
          host: workstation
          site: home
          service: console-rdp
```

Budget roughly **405 samples per scrape** for a connected 0.6.4 session with both transports and all features built in, or about 2.3 million samples per day at 15-second intervals. Idle sessions emit fewer series. The exporter keeps one snapshot in memory. Prometheus handles history and retention. The HTTP listener accepts up to 16 concurrent clients, with an 8 KiB request limit and a four-second client deadline.

### Example metrics

This short extract shows a client that advertised no UDP flags. Graphics are travelling over TCP. Labels come from fixed sets, so reconnects and new devices do not create per-client or per-file series.

```text
console_rdp_server_state_info{state="connected"} 1
console_rdp_session_info{desktop="x11",input="xtest",transport="tcp"} 1
console_rdp_graphics_info{codec="progressive",encoder="software",quality="auto"} 1
console_rdp_udp_info{state="client_zero_flags"} 1
console_rdp_transmitted_bytes_total{transport="tcp"} 4294967297
console_rdp_component_active{component="camera",name="front"} 1
console_rdp_component_bytes_total{component="drive",name="redirected",direction="from_client"} 4096
console_rdp_clipboard_transfers_total{direction="to_client"} 7
```

### Read the metrics

Server counters and histograms accumulate over the RDP process lifetime. They survive a client disconnect and an exporter restart. Restarting the RDP server resets them. Exporter counters reset with the exporter. Use `rate()` or `increase()` on each counter before summing across series. Current session details disappear when idle. A missing optional family can mean that the build lacks that feature.

The table omits the `console_rdp_` prefix.

| Group | What to look for |
| --- | --- |
| Sessions | `sessions_total`, `disconnects_total`, `sessions_active`, `session_duration_seconds` and `server_uptime_seconds` distinguish reconnects from server restarts. |
| Dynamic Desktop | `dynamic_listening` reports the optional listener. `dynamic_session`, `dynamic_exact` and `dynamic_grace` distinguish an active peer, an exact desktop size and the reconnect interval. A [padded X11 resize](../docs/console-rdp/dynamic.md#phone-sizes-on-x11) increments `dynamic_resizes_total` with `dynamic_exact` at zero. |
| Display changes | `dynamic_requested_width_pixels`, `dynamic_requested_height_pixels` and `dynamic_resize_duration_seconds` describe the last request. `dynamic_resizes_total`, `dynamic_fallbacks_total` and `dynamic_restore_failures_total` count outcomes since the service started. See [Dynamic Desktop](../docs/console-rdp/dynamic.md). |
| Graphics | `frames_per_second` measures motion. `frames_total` includes refinements. Compare `target_frames_per_second`, `hardware_encoding`, `graphics_info` and `codec_negotiation_info`. Display dimensions distinguish capture, logical desktop and transmitted surface. |
| Network | `transmitted_bytes_total` and `received_bytes_total` split traffic by `transport`. `queued_bytes`, `frames_in_flight`, `client_queue` and `pending_tiles` help identify backlogs. `client_queue` is omitted when the client supplies no usable depth. |
| UDP | `udp_offers_total`, `udp_tunnels_ready_total` and `udp_fallbacks_total` track negotiation. `udp_info` gives the current stage or reason. `udp_ready` reports tunnel readiness. Check `session_info` for graphics transport and `udp_channel_bytes_total` for actual channel usage. TCP can be a healthy outcome. |
| Latency | `round_trip_time_seconds` measures transport RTT. The `frame_processing_seconds` histogram covers graphics processing and sending. `frame_ack_seconds` measures acknowledgement delay for acknowledged frames. |
| Audio and cameras | `component_active` reports speaker or microphone payload activity in the past two seconds and counts camera streams by `front`, `rear` or `unknown`. `audio_info` reports the format. `camera_frames_total` counts converted frames and `camera_hardware_streams` counts hardware-decoded streams. |
| Drives | `drives` counts announced drives. `component_active{component="drive"}` reports the FUSE mount and `drive_writable` its mode. `drive_operations_total` includes failed reads and writes. `drive_errors_total` counts failures. Reads are `from_client` and writes are `to_client`. |
| Clipboard and input | `clipboard_available` reports the channel. `clipboard_transfers_total` counts payload transfers by direction. `input_events_total` counts keyboard, pointer, touch and pen events by `name`. |

`component_bytes_total` and UDP channel counters describe payloads already carried by the transports. Adding them to transport totals would double-count traffic. Rate gauges such as `bandwidth_limit_bytes_per_second` use bytes per second. Multiply by **8 / 1,000,000** for decimal Mbps. A limit of 12,500,000 bytes/s equals 100 Mbps.

For outbound Mbps by host, use a two-minute average.

```promql
sum by (host) (rate(console_rdp_transmitted_bytes_total{job="console-rdp"}[2m])) * 8 / 1e6
```

For the 95th percentile of frame acknowledgement delay in milliseconds, keep the `le` bucket label. A window with no acknowledgements has no meaningful percentile.

```promql
1000 * histogram_quantile(0.95, sum by (host, le) (rate(console_rdp_frame_ack_seconds_bucket{job="console-rdp"}[5m])))
```

## Pen input and drawing

Compare these series during the [GIMP drawing check](../docs/console-rdp/ipad.md#check-apple-pencil-in-gimp). They use the `console_rdp_` prefix and need a server built with touch and pen support and a compatible exporter. Older samples can omit the whole group. The counters cover the server process across connections. Local `rdpctl status --json` counts describe the current peer.

| Metric after the prefix | What it tells you |
| --- | --- |
| `input_events_total{name="pen"}` | Delivered pen reports, including hover and lift. Compare with `name="touch"` and `name="pointer"` to check which input path the client uses. |
| `pen_strokes_total`, `pen_contact_samples_total` | Starts of strokes and all reports in contact. One stroke can generate many samples. |
| `pen_pressure_samples_total`, `pen_pressure_changes_total` | Contact samples with an explicit pressure field and changes between successive reported pressures within a session. The fallback pressure is excluded. |
| `pen_priority_frames_total`, `pen_priority_tiles_total`, `pen_priority_bytes_total` | Completed priority frames, changed tiles selected along the pen path and encoded frame payload. Payload can include the embedded cursor. Fills and cache hits can send zero encoded pixel bytes. Transport counters already include this traffic. |
| `pen_input_to_capture_seconds`, `pen_input_to_frame_seconds`, `pen_input_to_ack_seconds` | Histograms from server receipt of an admitted report to the associated capture, completed frame submission and client frame acknowledgement. Each duration starts at the same report. Do not add them. |

The server matches a changed tile to a recent report on the same surface. A moving background or a brush outline can also change those pixels. Several reports can share one frame and several frames can carry one stroke. Additional frames for the same report do not add timing observations. A client that suppresses frame acknowledgements can leave the ACK series empty. The metrics omit the trip from the tablet to the server and cannot measure physical display time. No position, drawing, pressure value or device ID is exported.

For a Grafana latency panel, estimate p95 submission time in milliseconds and hide windows with fewer than five observations. Substitute `capture` or `ack` for `frame` in both metric names for the other lines. The local status uses the most recent 128 matched samples per stage, so its exact p95 can differ from a time-windowed estimate.

```promql
1000 * histogram_quantile(0.95, sum by (host, le) (rate(console_rdp_pen_input_to_frame_seconds_bucket{job="console-rdp"}[30s])))
and on (host) (sum by (host) (increase(console_rdp_pen_input_to_frame_seconds_count{job="console-rdp"}[30s])) >= 5)
```

For the share of matched frames submitted within 25 ms, use the bucket directly. A 30-second window suits a five-second scrape interval. Increase the window for slower scrapes.

```promql
100 * sum by (host) (rate(console_rdp_pen_input_to_frame_seconds_bucket{job="console-rdp",le="0.025"}[30s]))
/ sum by (host) (rate(console_rdp_pen_input_to_frame_seconds_count{job="console-rdp"}[30s]))
and on (host) (sum by (host) (increase(console_rdp_pen_input_to_frame_seconds_count{job="console-rdp"}[30s])) >= 5)
```

## Predictive scheduling in 0.6.0

Compare the extra CPU time with the change in interactive delay. In `auto`, the estimator can keep sampling a healthy connection while the scheduler remains inactive. The exporter reports the configured level and the effective level separately. A CPU backoff can also lower the effective level. Use `rdpctl predictive off` for a comparison with both the estimator and the scheduler disabled.

A sample from a constrained connection might look like this.

```text
console_rdp_predictive_info{configured="auto",effective="medium"} 1
console_rdp_predictive_active 1
console_rdp_predictive_activity{activity="typing"} 1
console_rdp_predictive_safe_bandwidth_bytes_per_second{transport="tcp"} 1437500
console_rdp_predictive_forecast_delay_seconds{transport="tcp"} 0.071
console_rdp_predictive_filter_gain{transport="tcp",filter="delay"} 0.32
console_rdp_predictive_cpu_budget_ratio 0.2
console_rdp_predictive_cpu_seconds_total 42.718000
console_rdp_predictive_pending_tiles{component="text"} 4
console_rdp_predictive_throttled{component="drive"} 1
```

The following names omit `console_rdp_predictive_`. Live gauges describe a single snapshot. At a 15-second scrape interval, a short typing burst can occur entirely between scrapes. Use counters and histograms to capture those bursts. No series identifies a window, a user or a key.

| Signal | How to read it |
| --- | --- |
| Path | `bandwidth_bytes_per_second` estimates delivery. `safe_bandwidth_bytes_per_second` includes headroom and the configured ceiling. The estimator tracks TCP and UDP separately. An absent estimate means the transport has no usable sample yet. `pressure` ranges from 0 (clear) to 2 (severe). |
| Delay | Compare `base_rtt_seconds` and `rtt_seconds` with `queue_delay_seconds` and `forecast_delay_seconds`. The forecast projects the trend over `horizon_seconds`. A positive `delay_trend` means RTT is rising, in seconds per second. `jitter_seconds` tracks the typical prediction error. |
| Filter health | `filter_info` identifies the algorithm. `filter_gain` is the weight of a new observation. `filter_samples_total` and `filter_sample_age_seconds` distinguish fresh updates from old data for `filter="delay"` and `filter="bandwidth"`. `confidence_ratio` discounts uncertain or old rate observations. `interval_seconds` is the target sampling period. |
| Model diagnostics | `filter_residual_seconds` is measured RTT minus predicted RTT. `filter_uncertainty_seconds` is the estimated standard deviation. `filter_variance_seconds_squared`, `filter_process_noise_seconds_squared` and `filter_measurement_noise_seconds_squared` give the variance after the update, the process noise per step and the observation noise. Corresponding `log_rate_*` metrics use natural log rates. A residual of 0.69 indicates about twice the estimated rate. |
| Changes | `filter_rejected_total{reason="outlier"}` counts isolated delay spikes. `filter_resets_total{reason="path_change"}` includes gaps, baseline changes and switching graphics transports. `backoffs_total` separates CPU and congestion events. |
| Cost | `cpu_seconds_total` covers measured optional work and estimator ticks. `component_cpu_seconds_total` splits this by filter, classification, motion, resampling and refinement. `cpu_budget_ratio` is the optional-work budget relative to one CPU core, up to 0.50 at high. `budget_exhaustions_total` counts batches skipped when credit runs out. Compare with `console_rdp_process_cpu_seconds_total`, which includes the entire server. |
| Work | `analysis_tiles_total`, `scroll_pixels_total`, `interactive_frames_total`, `interactive_bytes_total` and `media_frames_total` count analyzed tiles, copied pixels, prioritized frames, their encoded payload and media frames. `pointer_frames_total` counts graphics frames that prioritized the embedded cursor. It contains no coordinates or cursor images. `pending_tiles` separates text and images. `video_target_fps` and `video_detail_ratio` describe the video target and linear detail scale. Compare with actual motion in `console_rdp_frames_per_second`. |
| Device policy | `throttled` marks an applied limit on the drive, camera, speaker or microphone. Each component has a fixed label. A missing series can indicate a build without that device. |

The `input_to_frame_seconds` histogram starts when the server receives input and ends when it sends an associated interactive frame. `interactive_ack_seconds` continues through the client's acknowledgement when available. Neither captures the original trip from the keyboard to the server or proves when pixels appeared on the display. `analysis_seconds` measures wall time for tile analysis, and `refinement_seconds` measures cleanup delay.

For the 95th percentile of interactive acknowledgements in milliseconds, use a window with recent typing.

```promql
1000 * histogram_quantile(0.95, sum by (host, le) (rate(console_rdp_predictive_interactive_ack_seconds_bucket{job="console-rdp"}[5m])))
```

To graph the additional cost as a percentage of one CPU core, break it down by stage.

```promql
100 * sum by (host, component) (rate(console_rdp_predictive_component_cpu_seconds_total{job="console-rdp"}[2m]))
```

## Speaker continuity in 0.6.4

If sound breaks up as the screen catches up after typing, compare the speaker queue, late submissions and missing audio with post-typing recovery. Server measurements stop at the RDP channel and any confirmation the client sends. They cannot tell you whether the listener heard a glitch.

All names in this table start with `console_rdp_speaker_`. Older servers and builds without speaker support omit these metrics. Gauges disappear when the client disconnects. Histograms and counters remain available between sessions while the server is healthy.

| Question | Measurements |
| --- | --- |
| How much audio is waiting? | `queue_seconds` gives the duration of queued PCM at the last sample. The `queue_wait_seconds` histogram measures time from enqueue until the sound worker processes a chunk with the channel lock. A short spike can clear before the next scrape. |
| Where did time go? | `submission_gap_seconds` measures time between successful speaker payload submissions. `late_total` counts gaps more than 10 ms beyond the expected codec cadence. The first packet after negotiation or suppressed silence is excluded. `confirmation_seconds` measures time to the first matching block confirmation when available. Some clients send none. |
| Have replies stopped? | `confirmation_age_seconds` measures time since the last reply during playback. It stays at zero during silence and until the first matching reply after a resume. A stalled session may produce no new confirmation histogram samples. |
| Was audio missing on the server? | `capture_hole_seconds_total` tracks missing source samples. `dropped_seconds_total` tracks captured audio discarded before enqueue. Both use the source's 48 kHz PCM clock. `errors_total` counts queue, submission and channel drain errors. Intentional silence suppression is excluded. |
| Did audio quality change? | `target_bytes_per_second` is the nominal rate. `bitrate_changes_total` counts successful changes. `quality_seconds_total` estimates playback time by `tier` (normal, reduced or emergency) from intervals between submissions. Each interval contributes at most two seconds. |
| Was video held back? | `protected` and `recovery` describe the current speaker reservation and the graphics ramp after typing. `protected_seconds_total` and `video_throttle_seconds_total` track time spent in protection and time with video capped for audio. `recoveries_total` counts starts of post-typing recovery. These events can be shorter than a scrape interval. |

Compare confirmation p95 with `console_rdp_round_trip_time_seconds` and the submission gap. When confirmations and RTT rise together while submission stays regular, check the network path. A 20-second p95 can stay high after the connection recovers. The last finite bucket is 2.5 seconds, so the graph cannot distinguish longer delays. Confirmation latency includes the return path and cannot measure audible gap duration.

Compare actual speaker payload in kilobits per second with `0.008 * console_rdp_speaker_target_bytes_per_second`. The measured rate includes quiet periods in the selected window.

```promql
0.008 * sum by (host) (rate(console_rdp_component_bytes_total{job="console-rdp",component="audio",name="speaker"}[2m]))
```

For queue wait p95 in milliseconds, require at least five observations per host. The final finite histogram bucket is 2.5 seconds.

```promql
1000 * histogram_quantile(0.95, sum by (host, le) (rate(console_rdp_speaker_queue_wait_seconds_bucket{job="console-rdp"}[2m])))
and on (host) (sum by (host) (increase(console_rdp_speaker_queue_wait_seconds_count{job="console-rdp"}[2m])) >= 5)
```

Plot the following two queries together. A matching rise is a clue. Check capture holes and queue time before attributing a problem to the network.

```promql
sum by (host) (increase(console_rdp_speaker_recoveries_total{job="console-rdp"}[2m]))
```

```promql
sum by (host) (increase(console_rdp_speaker_late_total{job="console-rdp"}[2m]))
```

## CPU scheduling in 0.6.4

Start with `rdpctl status` to see CPU pressure, capacity and the graphics worker limit. `rdpctl status --json` includes the current session's counters and the latest mean runnable wait in microseconds for each available thread role. Both work without the exporter. `rdpctl predictive off` also disables CPU adaptation. With `predictive auto`, use automatic quality to enable it.

All names below start with `console_rdp_scheduler_`. Counters accumulate across sessions for the life of the server. Gauges describe the active connection. Older servers omit this family. A missing optional gauge can mean the kernel or the service's cgroup does not expose it.

| Question | Measurements |
| --- | --- |
| How much CPU can the server use? | `eligible_cpus` counts logical CPUs in its affinity mask. `physical_cores` counts the distinct cores behind them when known. `quota_cores` reports the tightest visible finite quota. A quota of 1.5 allows 1.5 CPUs' worth of time per period. `cpu_weight` is a relative weight among sibling groups. |
| Is CPU contention affecting the session? | `enabled` reports whether the CPU controller is running. `pressure` is 0 for healthy, 1 for busy, 2 for contended and 3 for saturated. `pressure_seconds_total{state}` preserves short episodes. `cpu_pressure_ratio` reports the share of the last interval in which at least one task in the service cgroup was waiting for CPU time (PSI some). |
| Is the group hitting a quota? | `throttles_total` and `throttled_seconds_total` count throttled periods and throttling time observed in the service cgroup during sampling. The latter can include delays on multiple CPUs at once. |
| How did the server respond? | `worker_limit` caps graphics parallelism. Zero leaves the normal pool unrestricted. `actions_total{reason}` counts pressure transitions attributed to `runqueue`, `quota`, `stall` or `recover`. `recovering` marks a gradual return toward the lower pressure level. |
| Which threads are waiting? | `schedstat_available{role}` marks readable kernel statistics for `peer`, `audio` and `capture`. Compare `runnable_wait_seconds_total` with `thread_cpu_seconds_total` and `dispatches_total` for each role. These cover selected threads. Use `console_rdp_process_cpu_seconds_total` for the whole server. |
| Is work blocked inside the server? | `channel_lock_wait_seconds_total` and `channel_drain_seconds_total` separate waiting for the channel lock from work while draining channels, by peer and audio role. The speaker queue wait already includes lock acquisition. These times can overlap with CPU waits. |
| What does graphics work cost? | Divide the rate of `worker_queue_seconds_total` by that of `worker_jobs_total` for mean submission-to-start delay. `graphics_seconds_total` and `graphics_passes_total` track wall time and count of measured graphics passes. `cpu_seconds_total` measures CPU time spent sampling and deciding how to respond. |

For **mean runnable wait in milliseconds per dispatch**, divide cumulative time by the corresponding dispatch count. Kernel totals cannot provide individual wait percentiles. Skip unavailable roles and intervals without dispatches.

```promql
1000 * rate(console_rdp_scheduler_runnable_wait_seconds_total{job="console-rdp"}[2m])
/ (rate(console_rdp_scheduler_dispatches_total{job="console-rdp"}[2m]) > 0)
and (console_rdp_scheduler_schedstat_available{job="console-rdp"} == 1)
```

Compare runnable wait with speaker queue wait, input-to-frame delay and network RTT. Rising runnable waits alongside slow local processing suggest CPU contention. Rising channel drain time alongside queued bytes and RTT points toward the transport. A video slowdown during typing is intentional and can occur with healthy CPU measurements.

For time spent under significant CPU contention over the past two minutes, in seconds per host, use the state counters.

```promql
sum by (host) (increase(console_rdp_scheduler_pressure_seconds_total{job="console-rdp",state=~"contended|saturated"}[2m]))
```

## Monitoring Hub

Save this service definition as `config/services/console-rdp-workstation.json` in Monitoring Hub. It queries Prometheus using the job and host above. Change both selectors throughout the file for a different desktop.

```json
{
  "name": "Console RDP · workstation",
  "refresh": "15s",
  "health_query": "max(up{job=\"console-rdp\",host=\"workstation\"} * console_rdp_server_up{job=\"console-rdp\",host=\"workstation\"}) or vector(0)",
  "metrics": {
    "connected": "max(console_rdp_sessions_active{job=\"console-rdp\",host=\"workstation\"})",
    "fps": "max(console_rdp_frames_per_second{job=\"console-rdp\",host=\"workstation\"})",
    "tx_mbps": "sum(rate(console_rdp_transmitted_bytes_total{job=\"console-rdp\",host=\"workstation\"}[2m])) * 8 / 1e6",
    "rx_mbps": "sum(rate(console_rdp_received_bytes_total{job=\"console-rdp\",host=\"workstation\"}[2m])) * 8 / 1e6",
    "predictive_cpu_pct": "100 * sum(rate(console_rdp_predictive_cpu_seconds_total{job=\"console-rdp\",host=\"workstation\"}[2m]))",
    "predictive_pressure": "max(console_rdp_predictive_pressure{job=\"console-rdp\",host=\"workstation\"})",
    "ack_ms": "1000 * max(console_rdp_frame_ack_smoothed_seconds{job=\"console-rdp\",host=\"workstation\"})",
    "drive_errors": "sum(increase(console_rdp_drive_errors_total{job=\"console-rdp\",host=\"workstation\"}[5m]))"
  },
  "alarms": {
    "health": {
      "enabled": true,
      "for": "2m",
      "actions": ["page+warning", "ui+red"]
    },
    "slow_frames": {
      "metric": "ack_ms",
      "op": ">",
      "value": "250",
      "actions": ["ui+orange"]
    }
  }
}
```

This example treats idle as healthy. It requests a warning page after two minutes of failed scrapes, a missing target, a stopped server or an unhealthy server. Use this policy for an always-on desktop. For a desktop that regularly logs out, remove `page+warning` to keep health visible without paging. The second alarm highlights a smoothed acknowledgement delay above 250 ms in the UI. Adjust its threshold to your network. Paging depends on the Hub's Prometheus rule generation and alert delivery configuration.
