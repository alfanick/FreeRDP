# Console RDP 0.6.3

**Keep music playing as you code.** On constrained links the server reserves space for active speaker audio and brings background updates back gradually after typing. Video can slow below 15 fps to keep music and input responsive.

Compatible sessions can adjust AAC between 128 and 64 kbps while music plays. A 24 kbps target is reserved for emergencies after video has slowed and background work has paused. Opus supports 96 and 48 kbps. The client, encoder and negotiated formats determine which changes are available.

When you switch windows or scroll, Console RDP can send audio between parts of a large graphics update. On slow connections, a tablet-sized desktop can show a coarse preview first and sharpen it as bandwidth becomes available.

Run `rdpctl status` to check the current speaker payload rate, target, queued time and dropped audio. The optional Prometheus exporter now measures submission delays, timing gaps, rate changes and time since the last audio confirmation.

The [listening benchmark](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.3/docs/console-rdp/adaptive-results.md#music-and-typing-in-063) measures decoded audio at the receiver. The [tablet tests](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.3/docs/console-rdp/adaptive-results.md#switching-windows-with-a-tablet-sized-desktop) also check window changes and scrolling at 2752×2064.

[Audio scheduling](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.3/docs/console-rdp/adaptive-graphics.md#coding-with-music) · [Observability](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.3/telemetry/observability.md) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.3/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.3/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
