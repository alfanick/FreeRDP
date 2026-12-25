# Console RDP 0.6.3

**Keep music playing as you code.** On constrained links the server reserves space for active speaker audio and brings background updates back gradually after typing. Video can slow below 15 fps to keep music and input responsive.

Compatible sessions can adjust AAC between 128 and 64 kbps while music plays. A 24 kbps target is reserved for emergencies after video has slowed and background work has paused. Opus supports 96 and 48 kbps. The client, encoder and negotiated formats determine which changes are available.

Run `rdpctl status` to check the current speaker payload rate, target, queued time and dropped audio. The optional Prometheus exporter now measures submission delays, timing gaps, rate changes and time spent protecting playback.

The [listening benchmark](../adaptive-results.md#music-and-typing-in-063) measures the decoded signal at the receiver while keys, a moving terminal and video compete for bandwidth.

[Audio scheduling](../adaptive-graphics.md#coding-with-music) · [Observability](../../../telemetry/observability.md) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](../repositories.md) · [Distribution notices](../../../packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
