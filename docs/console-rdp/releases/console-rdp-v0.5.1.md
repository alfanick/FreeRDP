# Console RDP 0.5.1

**Dynamic Desktop preserves native window tiling with Muffin on X11.** A browser on the right half and two terminals stacked on the left keep their proportions as the desktop resizes. Console RDP detects Muffin's tiling support automatically. Existing Dynamic Desktop users need no new settings or extension.

- Adjust a divider, move a tile or snap a new window during the session. The current layout carries over when you disconnect.
- Detach a window that was tiled before you connected. If you leave it floating, it returns to its original visible area as a floating window.
- On small screens, Muffin can adjust the split to accommodate minimum window sizes while keeping the requested display resolution.
- Window placement accounts for invisible frame padding around apps such as browsers.

Dynamic Desktop remains optional. Run `rdpctl dynamic yes` to enable it and connect to the extra address it prints. The regular listener keeps the desktop at its existing size.

[Dynamic Desktop guide](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.5.1/docs/console-rdp/dynamic.md#tiling-with-muffin-on-x11) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.5.1/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.5.1/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
