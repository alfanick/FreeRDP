# Console RDP 0.6.0

**Keep typing while the network slows down.** Console RDP now gives the active input line and nearby updates priority over background animation on constrained connections. It uses the timing and location of screen changes without reading application text or guessing what you typed. With automatic quality, healthy connections stay on the usual graphics path.

- **Text and scrolling.** Stationary text and controls sharpen even while another window moves. Scrolling reuses matching pixels. Still images regain detail as bandwidth permits.
- **Cursor.** On 30-bit X11 desktops with an embedded cursor and compatible graphics, the server redraws the new pointer and erases its old position together. It also handles missed shape changes when hovering over a link.
- **Video and devices.** Sustained video targets 15 fps before spending more bandwidth on detail and higher frame rates. Under pressure the server can slow bulk file requests and camera capture, then adjust audio where the client supports it.
- **Dynamic Desktop.** X11 retries a resize when the desktop immediately reapplies its saved monitor layout. This release also fixes a crash when a legacy bitmap client needs a larger fitted image.
- **Monitoring.** The optional Prometheus exporter adds network estimates, input timing, cursor activity, CPU usage and device throttling.

Use `rdpctl predictive auto` for the default behavior. The setting persists across connections. Choose `low`, `medium` or `high` to set an analysis budget, or `off` for the 0.5.2 scheduling policy. Check `rdpctl status --json` for the effective level.

In a simulated 8 Mbps connection with 150 ms round trips and a busy adjacent pane, the 95th percentile from keystroke to visible text fell from **601 to 175 ms**. Results vary by client, workload and connection. See the [benchmarks and graphs](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.0/docs/console-rdp/adaptive-results.md) for the test conditions and tradeoffs.

[Adaptive graphics guide](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.0/docs/console-rdp/adaptive-graphics.md) · [Prometheus metrics](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.0/telemetry/observability.md) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.0/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.0/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
