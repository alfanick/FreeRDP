# Console RDP 0.3.1

**Wayland starts reliably at login.** On GNOME the user service could start before the desktop had published its Wayland socket, fail once and wait ten seconds to retry. Console RDP now waits up to 20 seconds for that display. It starts as soon as the socket is ready. X11 and already running Wayland sessions start immediately.

This patch keeps the [0.3.0 features](https://github.com/alfanick/FreeRDP/releases/tag/console-rdp-v0.3.0). Share your existing X11 or Wayland desktop from Windows App on iPad with audio, on-demand cameras and microphone, read/write drives, clipboard and touch where supported. The server runs as your user. Your existing credentials and saved monitor approval carry over.

**Finish file transfers before upgrading.** APT and DNF restart active services. Reconnect to the same desktop afterward.

[Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Wayland approval](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.3.1/docs/console-rdp/install.md#wayland-approval) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.3.1/docs/console-rdp/repositories.md)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658). See the [distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.3.1/packaging/console-rdp/NOTICE).
