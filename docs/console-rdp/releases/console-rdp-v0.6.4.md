# Console RDP 0.6.4

**Keep typing and music responsive when the host is busy.** On Linux, Console RDP can now spot when its threads are waiting for CPU time. It makes room for input and speaker audio by shortening background work, limiting parallel capture and encoding jobs and postponing image refinement. Video can still slow while you type. Detail returns in stages as the host recovers.

The existing `rdpctl predictive auto` setting covers both CPU and network conditions. A busy processor alone leaves your network estimate and bandwidth ceiling intact. Use `rdpctl predictive off` to disable both predictors. The service keeps the desktop user's normal Linux permissions and scheduling policy.

## Sharper text after a network switch

When a connection improves, automatic mode finishes sharpening stationary text even if another window keeps moving. You can leave the editor alone while a dashboard scrolls beside it. The [network recovery test](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/docs/console-rdp/adaptive-results.md#network-recovery-in-064) checks the received pixels during motion and again after the desktop settles.

## Coding with music

This release includes the audio changes tested in the 0.6.3 candidate. Users can upgrade directly from 0.6.2. During scrolling and large repaints, the server can send speaker audio between graphics fragments. Background updates resume gradually after typing.

Compatible clients can move between 128 and 64 kbps AAC or between 96 and 48 kbps Opus during playback. AAC can fall to a 24 kbps target as a last resort, after video slows and background work yields. The negotiated format and encoder determine which adjustments are available.

The [listening benchmark](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/docs/console-rdp/adaptive-results.md#music-and-typing-in-063) measures decoded audio at the receiver. The [tablet tests](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/docs/console-rdp/adaptive-results.md#switching-windows-with-a-tablet-sized-desktop) also check window changes and scrolling at 2752×2064.

## Diagnostics and platform testing

Run `rdpctl status` for CPU pressure, available processors, worker limits, audio rate and queued sound. The optional Prometheus exporter adds scheduling delays, CPU throttling, worker queues, speaker timing and audio confirmation age.

The Arch Hyprland VM test now verifies the focused consent, clipboard and screen dialogs before sending keys. Desktop users still approve sharing locally.

[Scheduling and benchmark results](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/docs/console-rdp/cpu-scheduling.md) · [Observability](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/telemetry/observability.md) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
