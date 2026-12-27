# Console RDP 0.8.0

[Console RDP Web](https://alfanick.github.io/FreeRDP/Web/) lets you share your running X11 or Wayland desktop with one browser. Try the temporary launcher or install the optional `console-rdp-web` package. The standard installer keeps browser sharing off.

- The default link stays private to your tailnet. For a public link, use `--public` in place of `--funnel`. It expires after 30 minutes. For direct HTTPS, choose `--no-tailscale HOST:PORT` and check who can reach that address. Keep the link and QR code private. They grant control of the desktop.
- Repeat runs of `share.sh` reuse verified downloads from a per-user temporary cache.
- The web client improves physical keyboard input and screen sizing on iPad, handles browser audio playback more reliably and moves camera and location controls into the session menu.
- The WebAssembly client avoids false RDP-UDP timeouts when WebKit's clock origin shifts.

Existing users can upgrade through their package manager. If a running Console RDP service restarts during the upgrade, reconnect to the same desktop.

[Web quick start and options](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.8.0/client/Web/README.md) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.8.0/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.8.0/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
