# Console RDP, FreeRDP Shadow and VNC

**Choose Console RDP** when you want to control a running Linux X11 or Wayland desktop from a tablet and use its files, speakers, cameras or microphone in Linux applications. A client must offer each device and the server must allow it. The [iPad walkthrough](ipad.md) uses Windows App.

## What the fork adds

Console RDP 0.9.0 builds on [FreeRDP master at `6484471`](https://github.com/FreeRDP/FreeRDP/tree/6484471e5240988f2e3e29d040e5d2d0d60dee56). This table compares the Linux X11 Shadow server at that exact revision. FreeRDP clients, libraries and other capture backends have their own capabilities.

| Task | Upstream X11 Shadow | Console RDP |
| --- | --- | --- |
| Share a running desktop | Shares an X display | Adds an approved Wayland monitor on KDE Plasma, GNOME or Hyprland, a per-user graphical-login service, guided setup and signed packages |
| Keep a 10-bit monitor | The [X11 capture path](https://github.com/FreeRDP/FreeRDP/blob/6484471e5240988f2e3e29d040e5d2d0d60dee56/server/shadow/X11/x11_shadow.c) accepts depths 24 and 32 | Adds little-endian XRGB2101010 capture at depth 30. Converts a copy for the client and leaves the monitor unchanged. |
| Fit the current desktop | The upstream X11 backend shares the existing display geometry | [Dynamic Desktop](dynamic.md) adds a second port, live resizing and disconnect recovery. It scales floating windows and preserves [native tiling with Muffin on X11](dynamic.md#tiling-with-muffin-on-x11). |
| Use a tablet | Keyboard input including Unicode, mouse and pointer updates | Adds optional aspect padding, pointer correction, a composited cursor, multitouch and pen input. [Pen priority](adaptive-graphics.md#drawing-with-a-pen) sends changed tiles near the tip ahead of background motion. |
| Keep scrolling responsive | [Shadow](https://github.com/FreeRDP/FreeRDP/blob/6484471e5240988f2e3e29d040e5d2d0d60dee56/server/shadow/shadow_client.c) handles graphics negotiation and frame acknowledgements. FreeRDP provides AVC, Progressive, ZGFX and optional HEVC and AV1 support. | Adjusts frame pacing, bitrate and tile quality from delivery feedback. [Predictive scheduling](adaptive-graphics.md) prioritizes typing and embedded X11 cursor movement when bandwidth is tight. Copies scrolling regions and restores detail after motion. Use `rdpctl` to tune the current session or select a [codec preference](install.md#try-a-different-codec) for the next one. |
| Connect over UDP | Experimental [reliable server tunnels](https://github.com/FreeRDP/FreeRDP/blob/6484471e5240988f2e3e29d040e5d2d0d60dee56/libfreerdp/core/multitransport_server.c), [Soft-Sync](https://github.com/FreeRDP/FreeRDP/blob/6484471e5240988f2e3e29d040e5d2d0d60dee56/libfreerdp/core/server_tunnel.c) and network measurements | Pins the interface and remote host, moves graphics and eligible dynamic media channels, measures delivery by channel and keeps a quick reconnect on TCP after tunnel loss |
| Copy data and edit files | [Common clipboard channel code](https://github.com/FreeRDP/FreeRDP/blob/6484471e5240988f2e3e29d040e5d2d0d60dee56/server/shadow/shadow_cliprdr.c) without an X11 clipboard or drive mount | Shares the X11 clipboard or authorized Wayland clipboard. Mounts client drives with read-only or read/write access. |
| Join a call from a Linux browser | The X11 backend lacks these virtual media devices | Sends desktop sound and exposes the client microphone and cameras through PipeWire on demand |

Upstream also offers an experimental [Mutter backend](../../server/shadow/Mutter/) for GNOME. Console RDP’s [Wayland implementation](../../server/shadow/Portal/) uses the desktop portals for screen sharing and input on both KDE Plasma and GNOME. Hyprland uses portal screen sharing and separately approved virtual keyboard, pointer and clipboard text. The user approves access locally. Clipboard, touch and remembered approvals vary by desktop. See [Wayland approval](install.md#wayland-approval).

The fork now uses upstream’s UDP implementation. Console RDP keeps its own rules for when to offer UDP and which channels to move. Keyboard input, clipboard and redirected drives remain on TCP. [More implementation details](../../README.md#what-changed-from-upstream) cover X11, Wayland and the media bridges.

## Local checks for 0.9.0

In the [padded 4K drawing test](adaptive-results.md#pen-drawing-on-a-padded-4k-desktop), viewer p95 fell from 48.3 to 35.4 ms on a quiet canvas and from 47.0 to 34.0 ms with animation alongside. These measurements use a synthetic pen and a FreeRDP viewer. The [iPad check](ipad.md#check-apple-pencil-in-gimp) covers pressure, tilt and switching to the eraser in GIMP.

## Local checks for 0.8.3

On Linux Mint 27 x86-64 with libfuse 3.18.2, five drive sessions on 0.8.2 left five `fusermount3` helpers and five extra sockets in an isolated user service. With the fix, Shadow returned to its idle count of 16 file descriptors, including five sockets, after each of 100 connections. The [4K session test](../../server/shadow/test/TestShadowPerformance.py) also passed with a read-only drive over TCP and a writable drive in a UDP graphics session.

## Local checks for 0.8.2

On Ubuntu 26.04 x86-64, the [4K session test](../../server/shadow/test/TestShadowPerformance.py) negotiated software AVC444v2 over both TCP and UDP between two virtual X11 displays. Both sessions passed the motion and reconnect checks. With UDP blocked, a separate Progressive session stayed on TCP. The [clipboard test](../../server/shadow/test/TestShadowRichClipboard.py) transferred Unicode text, HTML and PNG images larger than 450 KB in both directions and verified the decoded pixels.

## Why use RDP instead of VNC on Linux?

For a second screen, either protocol can work well. [TigerVNC's x0vncserver](https://tigervnc.org/doc/x0vncserver.html) can share an existing X display and exchange clipboard updates. [TigerVNC Viewer](https://tigervnc.org/doc/vncviewer.html) can adapt its encoding to the connection. Those capabilities exist on both sides of this comparison.

RDP has an advantage when a remote app needs the devices you have with you. For example, you can open a spreadsheet from the tablet's shared folder, join a call in a Linux browser using the tablet camera, and listen on the tablet. Console RDP implements dedicated channels for these tasks.

| Use case | Standard VNC / RFB | Console RDP with a compatible client |
| --- | --- | --- |
| Display, keyboard, pointer | Framebuffer updates and input events | RDP graphics and input events |
| Clipboard | Text in the base protocol. Some implementations add richer formats. | Text, HTML, RTF and images, depending on client support |
| Edit a file in place | Requires a separate share or an implementation-specific extension | Client drives can appear as FUSE mounts |
| Audio and cameras | Requires additional protocols or extensions | Desktop sound plus on-demand microphone and camera channels |
| Touch and pen | Commonly mapped to pointer events | Native multitouch and pen input when both RDPEI and Linux uinput are available |

The [RFB specification](https://www.rfc-editor.org/rfc/rfc6143.html) describes the VNC baseline. Individual VNC products may provide additional features. RDP performance depends on the server, client, content and network. A protocol choice alone cannot predict bandwidth or latency.

## One Wi-Fi to 5G handover

In the **0.1.0 field test**, an iPad running Windows App controlled a 3840 × 2160 Linux X11 monitor over a private VPN. The iPad moved from Wi-Fi to 5G. The session stayed connected while the network path changed from a direct route to a relay. Frame acknowledgements paused for at least two seconds before delivery recovered.

| After the switch | Observed sample |
| --- | --- |
| Transport and graphics | TCP, Progressive, software desktop encoding |
| Network round trip | 73–106 ms |
| Motion frames sent by the server | 12–16 per second |
| Sampled graphics rate | About 1.3–2.7 Mbit/s |
| Media | AAC stereo sound, VAAPI camera decoding |

The client declined UDP and AVC desktop graphics in this connection. These short measurements exclude some traffic, including redirected media and VPN overhead. The frame counter measures server motion updates. The iPad's actual display rate and the duration of any visible interruption were not measured.

## Mobile test on 0.2.0

With experimental codecs set to `auto`, Windows App on iPad offered RDPGFX 11.3 with AVC disabled, no HEVC flag and no FreeRDP AV1 capability. Console RDP used Progressive over TCP. The same connection survived a switch from Wi-Fi to 5G. Frame delivery paused for roughly three seconds. The server reduced its target to 6.8 Mbps, drained the queue and returned to a 26 Mbps budget.

The last 28 seconds of the sample included 874 server frames (about 31 per second), with an average sampled send rate of 7.3 Mbps and median round trip of 103 ms. These are server readings from one session. Workloads and network conditions differed from the 0.1.0 test.

A separate Linux FreeRDP client received HEVC420 encoded with VAAPI and AV1 encoded with libaom. See the [benchmark notes](../../README.md#test-the-fork) for repeatable local and simulated network tests.
