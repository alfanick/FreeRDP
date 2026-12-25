# Console RDP 0.6.4

**Keep typing and music responsive when the host is busy.** On Linux, Console RDP can now spot when its threads are waiting for CPU time. It makes room for input and speaker audio by shortening background work, limiting parallel capture and encoding jobs and postponing image refinement. Video can still slow while you type. Detail returns in stages as the host recovers.

The existing `rdpctl predictive auto` setting covers both CPU and network conditions. A busy processor alone leaves your network estimate and bandwidth ceiling intact. Use `rdpctl predictive off` to disable both predictors. The service keeps the desktop user's normal Linux permissions and scheduling policy.

Run `rdpctl status` for CPU pressure, available processors and worker limits. The optional Prometheus exporter adds thread scheduling delays, CPU throttling, worker queues and time spent in the controller.

[Scheduling and benchmark results](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/docs/console-rdp/cpu-scheduling.md) · [Observability](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/telemetry/observability.md) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.4/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
