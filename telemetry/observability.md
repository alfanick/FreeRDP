# Console RDP observability

Console RDP 0.4.0 adds an optional Prometheus exporter. **Telemetry is off by default.** Setup never asks about it. Prometheus pulls metrics from your desktop. Console RDP sends nothing to a hosted monitoring service.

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

Budget roughly **140 samples per scrape** for a connected session with all features built in, or about 800,000 samples per day at 15-second intervals. Idle sessions emit fewer series. The exporter keeps one snapshot in memory. Prometheus handles history and retention. The HTTP listener accepts up to 16 concurrent clients, with an 8 KiB request limit and a four-second client deadline.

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
| Dynamic Desktop | `dynamic_listening` reports the optional listener. `dynamic_session`, `dynamic_exact` and `dynamic_grace` distinguish an active peer, an applied layout and the reconnect interval. |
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
