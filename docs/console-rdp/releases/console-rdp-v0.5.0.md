# Console RDP 0.5.0

**Fit the desktop to your tablet without changing the regular connection.** Run `rdpctl dynamic yes` as your desktop user and add the printed address in your RDP client. The second port is off by default. It normally uses the same address and the next port, such as 3390 alongside 3389.

- Use the exact client resolution when supported. Clients with Display Control can also rotate or resize live.
- Keep the existing desktop visible on the physical monitor. X11 switches modes and Wayland shows a local fullscreen copy with a cursor.
- Scale floating windows with the desktop. Restore the original windows on disconnect and keep the layout for up to ten seconds on network loss.
- Inspect `rdpctl dynamic status` or the optional Prometheus metrics. Run `rdpctl dynamic no` to return to one listener.

Wayland requires extra local approval. If an exact layout is unavailable, Console RDP tries the usual display fit. Read the [Dynamic Desktop guide](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.5.0/docs/console-rdp/dynamic.md) for desktop requirements, recovery and the automated test results.

[Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.5.0/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.5.0/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
