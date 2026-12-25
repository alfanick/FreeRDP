# Console RDP 0.4.0

**Monitor your existing X11 or Wayland desktop with Prometheus.** The optional exporter runs as a separate systemd user service. It stays off by default and adds no setup questions.

- See when the RDP server is idle, stopped or unhealthy. Session totals survive client reconnects.
- Track graphics, network queues, UDP negotiation and fallback, media and drive activity, and latency histograms.
- Turn monitoring on or off while connected. The exporter stays available while your user manager runs, even when the desktop service stops.

For a local scraper, run `rdpctl telemetry on 127.0.0.1:9339`. For a remote scraper, `rdpctl telemetry on` follows the RDP address on port 9339. The HTTP endpoint provides no authentication or encryption. Restrict access to trusted hosts.

Use `rdpctl telemetry status --json` to find the scrape URL and `rdpctl telemetry off` to stop and disable the service. The [observability guide](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.4.0/telemetry/observability.md) includes Prometheus and Monitoring Hub examples.

[Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.4.0/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.4.0/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
