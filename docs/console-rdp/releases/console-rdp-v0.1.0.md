# Console RDP 0.1.0

The first packaged release of Console RDP shares an existing Linux X11 desktop with one native RDP client. Built on FreeRDP 3.33.1, this independent fork keeps its runtime separate from your distribution's FreeRDP and Remmina installations.

## Get started

[Install on Linux](https://alfanick.github.io/FreeRDP/#install) or [verify the signed packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.1.0/docs/console-rdp/repositories.md). Run setup from the desktop you want to share. Pick a trusted interface, select a monitor and create a separate RDP password. The user service starts at graphical login.

The signed repositories target Ubuntu 24.04 and 26.04, Mint 22 and 27, Debian 13 and Fedora 44 and 45, using x86-64 or ARM64 builds for each Ubuntu, Debian and Fedora base.

## Highlights

- Keep your 10-bit X11 monitor configuration. The server converts the captured picture and can adjust its aspect and pointer mapping for a tablet.
- Share a keyboard and pointer or opt into rich clipboard, read/write drives, desktop sound, on-demand cameras and microphone, touch and pen.
- Adjust quality, bandwidth and frame rate with `rdpctl`. Automatic mode targets 30 motion frames per second and can reach 60 when conditions allow.
- Enable reliable UDP and VAAPI individually. Compatible clients can use them automatically. Software graphics and TCP remain available.
- Connect using [Windows App on iPad](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.1.0/docs/console-rdp/ipad.md) or another compatible RDP client.

## Things to know

A logged-in X11 session is required. The physical display remains visible and shared. Choose a trusted network and verify the certificate before accepting a new connection. Read/write drive access allows applications to change original client files.

Client and distribution support varies. The tested iPad session used TCP and Progressive graphics and declined location redirection. Display resolution stays fixed. WebAuthn, smart cards and generic USB redirection are unsupported.

Review [source and distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.1.0/packaging/console-rdp/NOTICE) alongside the source archive and dependency inventories in this release.
