# Console RDP 0.6.6

**Your Plasma desktop follows you onto the iPad.** On KDE Plasma Wayland, Dynamic Desktop now brings the selected monitor's wallpaper, panels, launcher and widgets along with your open windows. Previously the windows could appear on a second desktop with an empty panel area.

The temporary display inherits your monitor's scaling. At 150%, a 2752 × 2064 connection still receives every pixel, with text and controls sized for your desktop. Pointer and touch coordinates use the scaled layout. The physical monitor keeps its display mode.

Console RDP verifies the two displays before changing their order and checks that the panels have moved before placing windows. On disconnect it restores the display order and scale. The regular listener, GNOME, Hyprland and X11 keep their existing behavior.

If Dynamic Desktop is already enabled, reconnect on the same port after upgrading. To enable it for the first time, run `rdpctl dynamic yes` and approve sharing locally.

[Dynamic Desktop guide and test results](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.6/docs/console-rdp/dynamic.md#tested-with-066) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.6/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.6/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
