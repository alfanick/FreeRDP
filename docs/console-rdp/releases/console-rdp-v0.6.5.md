# Console RDP 0.6.5

**Dynamic Desktop on KDE Plasma Wayland.** You could approve the virtual display and still get `Desktop approval unavailable`. On KWin 6.6.7 the portal granted access, but PipeWire initially offered only 1920 × 1080.

When PipeWire cannot negotiate the requested size on a fixed-size stream, Console RDP now tries a custom KWin mode on the approved virtual display. The physical monitor keeps its mode. Exact resizing still depends on compositor support, verified dimensions and mapped input. Screen and input permissions still require local approval.

## Check a connection

Run `rdpctl dynamic status --json` as the desktop user to check the extra listener and the actual size. This also works over SSH when the shell lacks `XDG_RUNTIME_DIR`. If approval fails, check `journalctl --user -u console-rdp.service -n 60` for the failed step. You can keep using the regular RDP address.

[Dynamic Desktop guide](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.5/docs/console-rdp/dynamic.md#fixed-size-virtual-displays-on-kde-plasma) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.5/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.5/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
