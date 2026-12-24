# Console RDP, FreeRDP Shadow and VNC

**Choose Console RDP** when you want to control a running Linux X11 desktop from a tablet and use its files, speakers, cameras or microphone in Linux applications. A client must offer each device and the server must allow it. The [iPad walkthrough](ipad.md) uses Windows App.

## What the fork adds

Console RDP builds on [FreeRDP 3.33.1](https://github.com/FreeRDP/FreeRDP/releases/tag/3.33.1). The comparison below also checks the [upstream 3.35.0 X11 implementation](https://github.com/FreeRDP/FreeRDP/blob/3.35.0/server/shadow/X11/x11_shadow.c). It concerns the Linux X11 Shadow server specifically. FreeRDP clients, libraries and other capture backends have their own capabilities.

| Task | Upstream X11 Shadow | Console RDP |
| --- | --- | --- |
| Share a running desktop | Shares an X display | Also provides a per-user graphical-login service, a guided network configuration and signed packages |
| Keep a 10-bit monitor | The 3.35.0 X11 capture path accepts depths 24 and 32 | Adds little-endian XRGB2101010 capture at depth 30. Converts a copy for the client and leaves the monitor unchanged. |
| Use a tablet | Keyboard and pointer input | Adds optional aspect padding, pointer correction, a composited cursor, touch and pen |
| Keep scrolling responsive | FreeRDP includes multiple graphics codecs. Upstream 3.35.0 also adds a configurable frame rate cap. | Adjusts frame pacing and quality from delivery feedback, copies scrolling regions, and restores fine detail after motion. Inspect or change the session with `rdpctl`. |
| Copy data and edit files | 3.35.0 includes common clipboard channel code. The X11 backend lacks the desktop clipboard and FUSE integrations described here. | Shares the X11 clipboard and mounts client drives with read-only or read/write access |
| Join a call from a Linux browser | The X11 backend lacks these virtual media devices | Sends desktop sound and exposes the client microphone and cameras through PipeWire on demand |

See the [3.35.0 release notes](https://github.com/FreeRDP/FreeRDP/releases/tag/3.35.0), [shared upstream clipboard implementation](https://github.com/FreeRDP/FreeRDP/blob/3.35.0/server/shadow/shadow_cliprdr.c) and [fork implementation notes](../../README.md#what-changed-from-upstream). Later upstream releases can add features independently of this fork.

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

An iPad running Windows App controlled a 3840 × 2160 Linux X11 monitor over a private VPN. The iPad moved from Wi-Fi to 5G. The session stayed connected while the network path changed from a direct route to a relay. Frame acknowledgements paused for at least two seconds before delivery recovered.

| After the switch | Observed sample |
| --- | --- |
| Transport and graphics | TCP, Progressive, software desktop encoding |
| Network round trip | 73–106 ms |
| Motion frames sent by the server | 12–16 per second |
| Sampled graphics rate | About 1.3–2.7 Mbit/s |
| Media | AAC stereo sound, VAAPI camera decoding |

The client declined UDP and AVC desktop graphics in this connection. These short measurements exclude some traffic, including redirected media and VPN overhead. The frame counter measures server motion updates. The iPad's actual display rate and the duration of any visible interruption were not measured.

For repeatable local and simulated network tests, see the [benchmark notes](../../README.md#test-the-fork).
