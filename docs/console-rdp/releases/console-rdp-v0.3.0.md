# Console RDP 0.3.0

**Share the desktop you already use on X11 or Wayland.** Console RDP now supports KDE Plasma and GNOME on Wayland through the desktop portals and PipeWire. Connect from Windows App on iPad or another native RDP client. The server runs under your own login as a systemd user service.

## Bring your devices into Linux

- **Camera and microphone** appear as PipeWire devices. A Linux app opening a device starts the corresponding stream.
- **Desktop audio** plays through the client’s speakers or headphones.
- **Shared drives** open in Linux through FUSE 3. Choose read-only access or save changes back to the original files.
- **Clipboard** supports copy and paste between devices. Wayland requires an available Clipboard portal and permission.
- **Touch** uses the Wayland portal when offered. Optional Wayland pen support needs a single connected monitor, touch access and write permission for `/dev/uinput`.

Select **Full iPad** or **Custom** during setup and allow the features in your client. Actual device availability depends on both ends. The **Desktop** preset shares only screen and input.

## Wayland setup and upgrades

Run `console-rdp setup` in the graphical session. Choose one monitor and approve screen and input access locally. On GNOME, turn on **Allow Remote Interaction**. Choose whether to allow clipboard access and remember the selection. Older portals can ask again after login or a service restart. Check `console-rdp status` for the selected monitor and permissions. Use `console-rdp reauthorize` to request access again.

The server accepts one controller at a time. Locking your Wayland desktop disconnects clients. On GNOME, Console RDP keeps the saved approval when the lock closes screen sharing. Unlock locally, then reconnect. Revoking access stops sharing.

**Finish file transfers before upgrading.** APT and DNF restart running Console RDP services. Reconnect to the same desktop afterward. Existing X11 settings, passwords and certificates carry over. Each package includes both backends and accepts the runtime libraries for either one. Administrator access is needed for package changes and optional system integrations such as GeoClue.

The upstream base remains [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658). See the [installation guide](https://alfanick.github.io/FreeRDP/#install), [Wayland approval instructions](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.3.0/docs/console-rdp/install.md#wayland-approval), [package verification](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.3.0/docs/console-rdp/repositories.md) and [distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.3.0/packaging/console-rdp/NOTICE).
