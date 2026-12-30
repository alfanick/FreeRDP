<!-- Modified by the Console RDP project, 2026. -->
# Console RDP

**Use the Linux desktop you already have, right from your iPad.** Console RDP shares one monitor from your **X11 or Wayland** desktop over native RDP. Play Linux audio on your tablet, use the tablet camera and microphone in a call, edit files on redirected drives and share the clipboard. You and anyone at the computer see and control the same windows.

[Website](https://alfanick.github.io/FreeRDP/) · [Setup](docs/console-rdp/install.md) · [Windows App on iPad](docs/console-rdp/ipad.md) · [Adaptive graphics](docs/console-rdp/adaptive-graphics.md) · [Compare with FreeRDP and VNC](docs/console-rdp/compare.md) · [Signed packages](docs/console-rdp/repositories.md)

<p align="center"><img src="web/desktop.svg" width="490" alt="A monitor and tablet showing the same Linux desktop"></p>

**Prefer a browser?** [Console RDP Web](https://alfanick.github.io/FreeRDP/Web/) is an experimental client for temporary desktop sharing. [Try the one-liner or install the optional package](client/Web/README.md).

## Install

Run this in a terminal as the logged-in Linux desktop user.

```bash
curl -fsSL https://alfanick.github.io/FreeRDP/setup.sh | bash
```

[Inspect the installer](setup.sh) or [verify the packages](docs/console-rdp/repositories.md). Setup uses APT, DNF or pacman where available, so your usual system updates can also update Console RDP. On [NixOS](nix/README.md), choose a dedicated user profile or a declarative module.

Use an **X11 desktop** or **KDE Plasma, GNOME or Hyprland on Wayland**. The server runs as your desktop user through `systemd --user`. Check the [supported systems](docs/console-rdp/install.md#before-you-install) or follow the [Raspberry Pi OS guide](docs/console-rdp/raspberry-pi.md).

1. Pick a trusted interface, IP address and monitor. Choose **Desktop**, **Full iPad** or **Custom**. Set a separate RDP password when prompted. On Wayland, [approve screen and input access](docs/console-rdp/install.md#wayland-approval) on the local desktop.
2. In [Windows App on iPad](docs/console-rdp/ipad.md), tap **+ → PC**, enter the address from setup and choose which devices to share. Other native RDP clients can connect too.
3. Verify the server certificate fingerprint and sign in using the RDP username and password. Run `rdpctl watch` on Linux to see the active codec, frame rate and transport.

Setup enables `console-rdp.service` for your graphical login. It uses NLA, TLS and a single client connection. The user service binds only to the chosen interface and address. **Use a private network or VPN.** Setup leaves the firewall and your existing RDP clients alone. Locking the Wayland desktop disconnects the client. Unlock locally before reconnecting.

Full iPad enables read/write access to redirected drives, rich clipboard, speakers, on-demand microphone and cameras, and touch. On Plasma and GNOME, clipboard and touch depend on portal support. Hyprland supports separately approved clipboard text, keyboard and pointer. Touch and pen are unavailable on Hyprland. Other desktops require separate approval for pen input. Linux apps can modify or delete client files. Location sharing is a separate opt-in. Each device depends on client support and permissions.

## Everyday commands

The packages include Bash, Zsh and Fish completions. Start with `man console-rdp`,
`man rdpctl`, `man rdp-location` or `man 5 console-rdp.conf`.
See [package details and update history](docs/console-rdp/packages.md) for offline documentation and release data.

```sh
console-rdp --version   # Print the installed product version
console-rdp setup       # Reconfigure your user service
console-rdp doctor      # Check local requirements and listener
console-rdp status      # Inspect the service and Wayland portal state
console-rdp reauthorize # Request Wayland access again after disconnecting
console-rdp password    # Change the separate RDP password
rdpctl status           # Inspect the active RDP session
```

**Type over a slower connection.** In automatic mode, Console RDP watches for congestion. On compatible clients it sends changes around your typing ahead of background animation, then sharpens stable text before spending spare bandwidth on photos. [See how it works on mobile networks](docs/console-rdp/adaptive-graphics.md#what-changes-on-a-mobile-connection).

**Listen while you code.** When the connection gets busy, Console RDP reserves bandwidth for music and slows background animation. Compatible AAC and Opus encoders can adjust quality during playback. Check the speaker rate and queue with `rdpctl status`. [How audio and typing share the connection](docs/console-rdp/adaptive-graphics.md#coding-with-music).

**Fit your desktop to a phone or tablet.** Run `rdpctl dynamic yes` to enable [Dynamic Desktop](docs/console-rdp/dynamic.md) on a second port, usually 3390. For [phone screens on X11](docs/console-rdp/dynamic.md#phone-sizes-on-x11), the server can add a few pixels of padding to keep text sharp. Floating windows scale with the client and return to their original positions when you disconnect. With Muffin on X11, [snapped windows](docs/console-rdp/dynamic.md#tiling-with-muffin-on-x11) keep their layout, including custom splits. Wayland asks for additional local approval. The regular connection keeps its existing display settings.

For [Prometheus and Monitoring Hub](telemetry/observability.md), `rdpctl telemetry on` starts a separate user service on the RDP address at port 9339. It’s off by default. Restrict this unauthenticated HTTP endpoint to trusted hosts.

Preferences and credentials live under `~/.config/console-rdp/`. **Finish file transfers before an upgrade.** Starting with [0.2.0](docs/console-rdp/releases/console-rdp-v0.2.0.md), APT and DNF restart running Console RDP user services during the upgrade. Stopped services stay stopped. Reconnect to the same desktop afterward. [Version 0.2.1](docs/console-rdp/releases/console-rdp-v0.2.1.md) restores the drive shortcut when a previous session left a disconnected mount behind. See [updates and troubleshooting](docs/console-rdp/install.md#settings-and-updates).

## Why RDP on Linux?

A VNC server can share an existing X11 screen and handle keyboard and pointer input. Console RDP also gives Linux applications access to a compatible client's files and media devices through the RDP connection. For example, edit a document on an iPad drive, then select the iPad camera in a Linux browser. [Compare the protocols and see one measured 4K Wi-Fi to 5G handover](docs/console-rdp/compare.md).

[Console RDP 0.9.0](docs/console-rdp/releases/console-rdp-v0.9.0.md) builds on [FreeRDP master at `6484471`](https://github.com/FreeRDP/FreeRDP/tree/6484471e5240988f2e3e29d040e5d2d0d60dee56). This independent fork adds KDE Plasma, GNOME and Hyprland support, X11 depth-30 capture, adaptive graphics, live controls and device redirection. The package keeps FreeRDP and WinPR under `/usr/lib/console-rdp/` so clients such as Remmina can use their distribution libraries.

## What changed from upstream

The comparison covers the [X11 Shadow server](https://github.com/FreeRDP/FreeRDP/tree/6484471e5240988f2e3e29d040e5d2d0d60dee56/server/shadow) at that commit. Other FreeRDP backends and clients have their own capabilities. See the [implementation comparison](docs/console-rdp/compare.md#what-the-fork-adds) for source links.

| Area | Upstream X11 Shadow | This branch |
| --- | --- | --- |
| Wayland | The X11 backend captures X displays. Upstream also has a separate experimental [Mutter backend](server/shadow/Mutter/). | The new [portal backend](server/shadow/Portal/) shares one approved monitor through PipeWire. Plasma and GNOME use EIS or portal input. Hyprland uses locally approved virtual input. |
| Capture | X11 depths 24 and 32 with shared-memory capture | Adds little-endian XRGB2101010 at depth 30. Converts a private copy to 8 bits per channel and leaves the local display unchanged. |
| Display and input | X11 desktop sharing, keyboard scan codes, Unicode and pointer events | Adds optional aspect padding, downscaling, a composited cursor and client coordinate correction for tablets. |
| Compression | AVC, RemoteFX, Progressive and ZGFX, with optional HEVC and AV1 support | Adapts frame pacing, bitrate and tile quality to delivery feedback. Adds tile differences, idle upgrades, lossless UI patches, scrolling copies, solid fills and a bounded tile cache. |
| Transport | Experimental server UDP, Soft-Sync and network measurements | Pins UDP to the TCP listener’s interface and the client’s IP. Moves graphics and eligible media channels, reports traffic by channel and uses TCP on a quick retry after tunnel loss. |
| Hardware | FFmpeg and optional hardware acceleration | Adds low-latency VAAPI upload and bitrate control for compatible AVC420 and HEVC420 encoders. Can decode redirected H.264 and MJPEG camera frames via VAAPI. |
| Live controls | Startup settings | [rdpctl](server/shadow/tools/rdpctl) shows negotiated codecs, changes quality, bandwidth and frame rate during a session, and sets the next connection’s codec preference. |
| Touch and pen | Pointer and keyboard control | RDPEI touch through the Wayland portal or X11 uinput. Optional pen via uinput. [Drawing](docs/console-rdp/ipad.md#check-apple-pencil-in-gimp) prioritizes changed tiles at the tip and along recent strokes. |
| Clipboard | No X11 text bridge | Bidirectional CLIPRDR Unicode text, with opt-in HTML, RTF and PNG or DIB images. Wayland needs the Clipboard portal and permission. X11 PRIMARY and file lists stay separate. |
| Client files | No X11 drive mount | RDPDR drives mounted through FUSE 3 for the connection, with separate read-only and read/write modes. |
| Sound | No X11 desktop playback capture | Sends the default output monitor using RDPSND. Negotiates compressed or PCM playback, prefers the dynamic channel and falls back to static audio. |
| Microphone | No X11 virtual input device | Publishes **FreeRDP Microphone** through PipeWire, with on-demand Opus, AAC or PCM audio. Releases AUDIN after the last reader leaves. |
| Camera | No X11 virtual video source | Publishes **FreeRDP Camera** through PipeWire with on-demand RDPECAM capture and stalled-stream recovery. Also supports an existing writable v4l2loopback output. |
| Multiple cameras | No X11 camera selection | Can list client cameras separately, including front and rear lenses, with a 1920×1080 output option. |
| Location | No X11 location provider | Requests one MS-RDPEL fix on demand. Includes a command-line reader and an optional GeoClue adapter. Requires a client that accepts the location channel. |

Shadow on this branch does not redirect smart cards, YubiKeys, WebAuthn or general USB devices. The project reviews upstream updates against the pinned revision before release.

## Build from source on Linux

See [Maintaining Console RDP](docs/console-rdp/maintainers.md) for reproducible package builds, security review and signed releases.

Use the [native package recipe](packaging/console-rdp/dependencies) as a reference for distribution-specific package names. For X11, install the usual FreeRDP development dependencies, CMake, pkg-config, X11, XTest, Xinerama, XFixes and Xext. The Wayland server needs libsystemd, libei 1.1 or newer, libxkbcommon, PipeWire 0.3.49 or newer, libwayland-client, wayland-scanner and wayland-protocols. For all redirections, include the development files for XCB with XFixes, FUSE 3, PulseAudio, PipeWire 0.3.34 or newer, libavcodec, libavformat, libavutil, libswscale, libswresample, libaom, libopus, libpng and OpenSSL. Use an FFmpeg build with libx264 for live AVC rate control. CMake omits optional bridges when their libraries or server channels are unavailable.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DUSE_VERSION_FROM_GIT_TAG=OFF -DUSE_GIT_FOR_REVISION=OFF \
  -DWITH_SERVER=ON -DWITH_SHADOW=ON -DWITH_X11=ON -DWITH_CLIENT=ON \
  -DWITH_PCSC=OFF -DWITH_CUPS=OFF -DWITH_ALSA=OFF -DWITH_WAYLAND=OFF \
  -DWITH_PLATFORM_SERVER=OFF -DWITH_SERVER_INTERFACE=OFF -DWITH_PROXY=OFF \
  -DWITH_SAMPLE=OFF -DWITH_KRB5=OFF -DWITH_LAME=OFF -DWITH_MANPAGES=OFF \
  -DWITH_URBDRC=OFF -DCHANNEL_URBDRC=OFF -DCHANNEL_RDPECAM_CLIENT=OFF \
  -DWITH_FFMPEG=ON -DWITH_VIDEO_FFMPEG=ON -DWITH_SWSCALE=ON \
  -DWITH_RDPEUDP=ON -DWITH_RDPEUDP_SERVER=ON -DWITH_OPENSSL=ON \
  -DWITH_FFMPEG_HWACCEL=ON -DWITH_GFX_AZURE=ON -DWITH_GFX_AV1=ON -DWITH_AOM=ON \
  -DWITH_DSP_FFMPEG=ON -DWITH_OPUS=ON -DWINPR_UTILS_IMAGE_PNG=ON \
  -DCHANNEL_RDPEI_SERVER=ON -DCHANNEL_RDPEI_CLIENT=ON \
  -DWITH_OPENH264=OFF -DWITH_PULSE=ON -DCMAKE_DISABLE_FIND_PACKAGE_PAM=ON \
  -DCHANNEL_CLIPRDR_SERVER=ON -DCHANNEL_RDPDR_SERVER=ON \
  -DCHANNEL_RDPSND_SERVER=ON -DCHANNEL_AUDIN_SERVER=ON \
  -DCHANNEL_RDPECAM_SERVER=ON -DCHANNEL_LOCATION_SERVER=ON -DWITH_CLIENT_SDL=OFF
cmake --build build --parallel --target freerdp-shadow-cli
```

This example builds X11. To also compile the portal backend, add `-DWITH_SHADOW_PORTAL=ON`. For a standalone Wayland server, additionally set `-DWITH_X11=OFF -DWITH_SHADOW_X11=OFF -DWITH_CLIENT=OFF` in a fresh build directory. `WITH_WAYLAND` controls the FreeRDP client. The [native package build](packaging/console-rdp/build.sh) compiles separate servers, so installing either set of display libraries is sufficient.

For a build that will run on the same CPU, set `CFLAGS="-march=native -mtune=native"` and `CXXFLAGS="-march=native -mtune=native"` before configuring a fresh build directory. These flags can make the binaries incompatible with other processors.

## Run the source build in the logged-in X11 session

For a manual test, replace the example interface and IP with your own local address. The Linux server requires a specific unicast address. Set `FREERDP_SHADOW_INTERFACE` to pin the device explicitly. If omitted, the address must identify one active interface. A failed TCP bind prevents startup. The packaged service handles this for you.

Use a dedicated, private WinPR SAM file with a separate RDP credential. Keep it and the TLS private key readable only by the desktop user. Verify the server certificate on the client. This example enables graphics and input first. Redirection is opt-in on both ends.

```sh
umask 077
export FREERDP_SHADOW_INTERFACE=enp3s0
ip4=192.168.1.20
export XDG_CONFIG_HOME="$HOME/.config/console-rdp"
sam="$HOME/.config/console-rdp/SAM"
test -s "$sam" || exit 1
export FREERDP_SHADOW_ADAPTIVE=1 FREERDP_SHADOW_KBPS=100000
export FREERDP_SHADOW_CURSOR=1 FREERDP_SHADOW_CONTROL=1
export FREERDP_SHADOW_HWACCEL=auto FREERDP_SHADOW_UDP=1
exec ./build/server/shadow/cli/freerdp-shadow-cli \
  "/bind-address:$ip4" /port:3389 /monitors:0 /sec:nla +auth \
  "/sam-file:$sam" +may-view +may-interact /max-connections:1
```

For a Wayland build, install [the hidden desktop entry](packaging/console-rdp/runtime/io.github.alfanick.ConsoleRDP.desktop) in your applications directory with its original name. Run `./build/server/shadow/cli/freerdp-shadow-cli /portal-monitors` to list connectors. Use `/subsystem:portal` in place of `/monitors:0`. Before launching, create a private mode-0700 directory for `FREERDP_SHADOW_PORTAL_STATE`, set `FREERDP_SHADOW_PORTAL_MONITOR` to a connector such as `DP-1` and follow the [approval instructions](docs/console-rdp/install.md#wayland-approval). Use `auto` only with a single output. The packaged launcher handles this automatically.

In Windows App, add the selected address as a PC. Enable the desired devices and folders in its connection settings. Select the forwarded camera or microphone in the Linux application after connecting. PipeWire camera discovery depends on application and portal support.

### Automatic graphics and local controls

Adaptive mode keeps the monitor geometry fixed. The server respects the selected [RDP graphics capability set](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/487e57cc-cd16-44c4-add8-60b84bf6d9e4). A client can send H.264 camera frames while explicitly disabling AVC desktop graphics. On a capable client, sustained scrolling can switch from video to surface copies and tile corrections. The server restarts AVC with a keyframe when the scrolling stops and other motion resumes.

The controller combines local send queues, frame acknowledgements, client queue depth, UDP statistics and RDP network measurements. It coalesces pending updates when the client falls behind. With predictive scheduling inactive, automatic quality starts restoring detail after 350 ms of stillness. With scheduling active, compatible tile codecs can restore stable parts of the screen independently. A 30 fps target allows faster delivery up to 60 fps when motion, encoding time and available bandwidth permit. Large repaints can briefly exceed the configured budget.

The [sample configuration](server/shadow/tools/console-rdp-performance.conf) illustrates environment settings for manual builds. The packaged launcher reads its own validated configuration. Set environment options before launching the source build. With adaptive mode and control enabled, an authenticated session provides a mode-0600 local socket in the user's private `XDG_RUNTIME_DIR`. It accepts no network connections. Quality, bandwidth and frame rate overrides last until reset or disconnect.

```sh
rdpctl status
rdpctl watch
rdpctl status --json
rdpctl predictive auto
rdpctl quality responsive
rdpctl bandwidth 250000
rdpctl fps 30
rdpctl fps auto
rdpctl reset
```

[`rdpctl predictive`](docs/console-rdp/adaptive-graphics.md#controls-and-cpu-budget) accepts `auto` (default), `off`, `low`, `medium` or `high`. The packaged service remembers the setting across connections. With `quality auto`, it responds to both network congestion and [CPU contention on Linux](docs/console-rdp/cpu-scheduling.md). When the host gets busy, the server reduces background work to help preserve typing and music. With CPU and network headroom it keeps the usual rendering path. Use `off` to compare with the 0.5.2 scheduling policy. See [how we measured responsiveness and image quality](docs/console-rdp/adaptive-results.md).

`quality` accepts `auto`, `responsive` or `sharp`. The last mode adds lossless detail for text-like areas. `bandwidth` accepts 500 to 4294967 kbit/s. The example allows 250 Mbps until reset or disconnect. For a persistent ceiling, set `FREERDP_SHADOW_KBPS=250000` in `~/.config/console-rdp/performance.conf` and restart the user service. New setups default to 100 Mbps. Upgrades preserve saved settings. A numeric `fps` sets a fixed pacing target from 1 to 60. Use `fps auto` to restore the configured range. The reported fps counts server motion frames, excluding idle repairs. It cannot measure the final display rate on a remote tablet. JSON statistics include separate TCP and UDP counters, frame ACK timing, the current graphics codec, hardware use, cache hits, upgrades and redirected media bytes. Audio format IDs are WAVE format tags.

### Experimental desktop codecs

HEVC and AV1 are **off by default**. To try them without changing your saved settings, run `rdpctl codec auto` on Linux, then reconnect. The server prefers HEVC420, then AV1, then the usual AVC or tile codecs, depending on what both ends support. Use `rdpctl codec hevc` or `rdpctl codec av1` to try one experimental codec. Use `rdpctl codec off` to stay with the standard choices.

This override belongs to the local Linux user session. It applies to **new connections** until logout or `rdpctl codec default`. That command restores the saved preference for the next connection. For a lasting change, use `console-rdp setup` to set `FREERDP_SHADOW_EXPERIMENTAL_CODEC` in `~/.config/console-rdp/performance.conf`.

Run `rdpctl status --json` during motion to compare `requested_codec`, `negotiated_codec`, `encoder` and `fallback_reason`. A compatible Linux FreeRDP client was used to test VAAPI HEVC encoding and software AV1 with libaom. In a direct PC test with both experiments enabled, Windows App on iPad offered neither codec and used Progressive over TCP. Camera compression is negotiated separately.

### Reliable UDP

With `FREERDP_SHADOW_UDP=1`, Shadow attempts a TLS-protected reliable tunnel when both endpoints support [RDP multitransport](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpemt/) and channel synchronization. TCP remains responsible for the main RDP connection. The UDP socket uses the same local address, interface and port as the accepted TCP socket. A client must also enable UDP. The server validates the peer, request ID and connection cookie before moving channels. GFX and eligible dynamic audio, microphone and camera data can migrate after Soft-Sync. The lossy transport is disabled.

Setup allows one connected client. Unsupported clients, an unavailable UDP socket or failed tunnel setup leave the session on TCP. Once channels have moved, losing their tunnel can require reconnecting to the same desktop. The server suppresses a new UDP attempt from that peer for 30 seconds after a failed migration or tunnel loss. A ready UDP tunnel can have zero graphics bytes until the next repaint. Check `udp_gfx` while moving a window to verify delivery.

### Display options

| Environment variable | Effect |
| --- | --- |
| `FREERDP_SHADOW_ADAPTIVE=1` | Enable automatic quality and frame pacing. |
| `FREERDP_SHADOW_FPS=30` and `FREERDP_SHADOW_MAX_FPS=60` | Set the normal and maximum motion targets from 1 to 60. |
| `FREERDP_SHADOW_QUALITY=auto` | Set the initial quality preference. |
| `FREERDP_SHADOW_PREDICTIVE=auto` | Set the initial predictive scheduling level in an adaptive source build. The packaged service reads `~/.config/console-rdp/predictive.conf` when present. |
| `FREERDP_SHADOW_CONTROL=1` | Enable the local `rdpctl` interface for a single authenticated viewer. |
| `FREERDP_SHADOW_UDP=1` | Prefer reliable RDP-UDP if offered. Set to `0` for TCP only. |
| `FREERDP_SHADOW_HWACCEL=auto` | Try VAAPI for desktop AVC420, supported HEVC420 and compatible camera streams, including on supported AMD GPUs. Set to `0` for software processing. Set `FREERDP_VAAPI_DEVICE` to select a render node. Software codecs remain available. |
| `FREERDP_SHADOW_EXPERIMENTAL_CODEC=off` | Set the desktop codec preference to `off`, `hevc`, `av1` or `auto`. The default keeps experimental codecs disabled. |
| `FREERDP_SHADOW_AVC444=1` | Allow optional software AVC444 or AVC444v2 on compatible clients. The default adaptive profile prefers AVC420 and lossless detail for text. |
| `FREERDP_SHADOW_KBPS` | Adaptive graphics ceiling in kbit/s, from 500 to 4294967. The default is 100000 (100 Mbps). Frame complexity, protocol overhead and redirected data can push traffic above the target. |
| `FREERDP_SHADOW_ASPECT=2752x1976` | Center the depth-30 picture with black bars matching the requested aspect. For a 3840×2160 desktop this example sends 3840×2756 with 298 pixels above and below. |
| `FREERDP_SHADOW_INPUT=2752x1976` | Use when a client keeps sending input in its initial coordinate system. Only applies to that initial size. The value `client` enables it at any initial size. Leave unset if input already tracks the resized desktop. |
| `FREERDP_SHADOW_CURSOR=1` | Composite the XFixes pointer into the depth-30 stream for clients that hide the remote cursor. |
| `FREERDP_SHADOW_SCALE=2/3` or `FREERDP_SHADOW_HALF=1` | Downsample depth-30 content to 2560×1440 or 1920×1080 from 4K. Dimensions must be divisible by the denominator. Two-thirds takes priority. Leave both unset for native pixels. |
| `FREERDP_SHADOW_NO_SHM=1` or `FREERDP_SHADOW_NO_MOVE=1` | Disable shared-memory capture or scrolling-region copies for troubleshooting. |

### Redirection options

Only enable features for clients you trust. Desktop sound and selected clipboard formats can leave the computer. Forwarded microphones and cameras become available to local applications during the session.

| Environment variable | Effect |
| --- | --- |
| `FREERDP_SHADOW_CLIPBOARD=1` | Share text through the Wayland Clipboard portal or the X11 CLIPBOARD selection. |
| `FREERDP_SHADOW_CLIPBOARD=rich` | Add HTML, RTF and PNG or uncompressed DIB images on demand. Markup is limited to 1 MiB and PNG to 32 MiB. |
| `FREERDP_SHADOW_TOUCH=1` | Request RDPEI touch. Wayland requires a touch grant from the portal. X11 uses `/dev/uinput` for touch and pen. |
| `FREERDP_SHADOW_PEN=1` | On Wayland, additionally opt into pen input for one connected monitor. Requires touch enabled, a portal touch grant and write access to `/dev/uinput`. |
| `FREERDP_SHADOW_DRIVES=1` | Mount client drives read-only under `$XDG_RUNTIME_DIR/rdp-drives-XXXXXX/<label>-<id>`. |
| `FREERDP_SHADOW_DRIVES=rw` | Enable creating, editing, moving and deleting client files. Changes affect the original client files. Close files before disconnecting. |
| `FREERDP_SHADOW_DRIVE_LINK=1` | For a single connection, maintain a stable `$XDG_RUNTIME_DIR/rdp-drives` symlink while mounted. A home-directory shortcut can point to this path. |
| `FREERDP_SHADOW_AUDIO=1` | Capture the default output monitor after audio negotiation. Prefer AAC or Opus when compatible, with PCM fallback. |
| `FREERDP_SHADOW_MICROPHONE=1` | Create `freerdp.microphone` when the client offers compatible Opus, AAC or PCM audio. Use `FREERDP_SHADOW_MICROPHONE=pcm` for PCM only. |
| `FREERDP_SHADOW_CAMERA=pipewire` | Publish the first supported camera as `freerdp.camera`. Setting an explicit v4l2loopback output path instead enables continuous capture for that device. |
| `FREERDP_SHADOW_CAMERA_DEVICE=all` | Publish up to four PipeWire sources. Recognized lenses appear as **FreeRDP Front Camera** and **FreeRDP Rear Camera**. Unrecognized devices get generic labels. Select a single device with `front`, `rear` or its one-based announcement number. |
| `FREERDP_SHADOW_CAMERA_SIZE=1920x1080` | Request Full HD for PipeWire and prefer compressed modes at 25–30 fps. The output stays 1920×1080 even if the client sends a smaller frame. In multi-camera mode the default output is 1280×720. |
| `FREERDP_SHADOW_LOCATION=1` | Allow applications running as the desktop user to request a single client location through a private Unix socket. |

The server negotiates capabilities when the RDP session starts. The PipeWire sources remain visible while idle. Opening one source requests only that stream from the client. The last reader leaving stops the corresponding capture. A browser preview or a sound settings level meter counts as a reader. Muting inside an app can leave the device open.

In multi-camera mode, the server opens a device channel only after the application selects that camera. The client controls which cameras appear and whether they can operate simultaneously. If a tablet limits capture to one camera, close the first preview before switching. Front and rear labels come from client-provided names. Camera and site permissions still apply.

If the PipeWire camera stops receiving decoded frames for three seconds while in use, its worker closes the stalled camera channel and opens a fresh one within the existing RDP session. After three unsuccessful restarts, close all camera consumers and reopen the preview to try again. Camera and microphone control run on separate workers. For native depth-30 capture at 2560×1440 and above, the server splits pixel conversion across four horizontal bands.

Mounting requires a private runtime directory, `/dev/fuse` and a working `fusermount3` helper. A user service with `NoNewPrivileges=yes` may prevent the helper from mounting. Aggregate drive space reporting is limited. A client may restrict which directories and devices it shares.

### Request location on Linux

Enable location redirection in the RDP client and allow it to use the device's location. With `FREERDP_SHADOW_LOCATION=1` set on the server, run [rdp-location](server/shadow/tools/rdp-location) with `--check` to request a real fix without printing coordinates. Omit `--check` for JSON containing `location.lat` and `location.lng` in degrees and `accuracy` in metres, or `null` when the client omits accuracy. The command needs Python 3.

In Windows App on iPadOS, the [Location switch](https://learn.microsoft.com/en-us/windows-app/device-audio-folder-redirection-teams) is under **Settings → App Permissions** for all connections. Microsoft also documents [`redirectlocation:i:1`](https://learn.microsoft.com/en-us/azure/virtual-desktop/rdp-properties#redirectlocation) for connection profiles. **Client compatibility is limited.** During a direct Remote PC test, Windows App on iPadOS refused the channel with `0xc0000001` even with both permissions enabled. That failure precedes location acquisition. The status alone does not explain the refusal. Support for the profile setting on iPadOS is unverified.

Local applications can open the same stream socket at `$XDG_RUNTIME_DIR/freerdp-location.sock`, read one JSON line, then close it. Empty EOF means no fix was available. The socket accepts only peers with the desktop user's UID. **Any program running as that user can request a fix** while the session is connected. The server closes the RDP channel after a fix, reader cancellation or timeout. It neither logs nor caches coordinates. The reader can retain its own output.

The server reports changes in the negotiation outcome under `shadow.x11.location`. For example, a refusal to open the channel, a timeout waiting for the first fix and an invalid message are separate outcomes. No Firefox or GeoClue changes are needed to use the command.

### Optional GeoClue source for Firefox and other applications

On Linux systems where Firefox already uses GeoClue, [rdp-geoclue](server/shadow/tools/rdp-geoclue) can supply a client fix through GeoClue's NMEA Unix socket. Firefox keeps its usual provider and site permissions. GeoClue may also query its other sources, choose a different fix or return cached data. When RDP is unavailable the adapter stays silent. The adapter neither caches nor logs coordinates. Applications and GeoClue can retain them.

**This changes a system service.** Any application authorized by GeoClue, potentially including another local user's application, can benefit from this source. The adapter runs as the selected desktop user and accepts connections from the GeoClue service UID via a mode-0600 Unix socket. It opens no network port. It requests one fix when GeoClue connects, waits ten seconds between completed requests while the connection remains open and cancels pending work on disconnect. Accuracy is approximate because GeoClue 2.7 converts NMEA HDOP into discrete bands. Even unknown or very coarse values can appear as 300 metres.

For **packaged installations**, use `console-rdp setup` to manage this integration. The remaining commands in this section apply only to a manual source installation.

The [source installer](server/shadow/tools/install-rdp-geoclue) targets systemd, Python 3 and GeoClue with `network-nmea` Unix socket support, tested on Linux Mint with GeoClue 2.7.2. It expects a `geoclue` user, `/run/user/<uid>` for the desktop runtime directory and no existing custom NMEA socket. Review the script and run the preflight before installing from the repository root.

```sh
server/shadow/tools/install-rdp-geoclue --check "$(id -u)"
sudo /usr/bin/python3 -I "$PWD/server/shadow/tools/install-rdp-geoclue" "$(id -u)"
```

The installer enables `rdp-geoclue.socket`, adds a GeoClue configuration drop-in, updates the local AppArmor rule when applicable and restarts GeoClue if running. It refuses to overwrite an existing installation.

To remove the adapter, disable and stop `rdp-geoclue.socket`, then remove `/etc/systemd/system/rdp-geoclue.socket`, `/etc/systemd/system/rdp-geoclue@.service`, `/etc/geoclue/conf.d/90-rdp-location.conf` and `/usr/local/libexec/rdp-geoclue`. If the installer added `/run/rdp-geoclue.sock rw,` to `/etc/apparmor.d/local/usr.libexec.geoclue`, remove just that rule and reload the profile. Run `systemctl daemon-reload` and `systemctl try-restart geoclue.service` as administrator.

## Test the fork

Run `python3 server/shadow/test/TestShadowGeoClue.py` to check synthetic fixes, cancellation, access restrictions and the coordinate-free CLI output using isolated Unix sockets. This test never requests the device's location.

The [Shadow tests](server/shadow/test/) include a disposable X11 clipboard test, a read/write drive fixture and a [motion benchmark](server/shadow/test/TestShadowMotion.py). The [camera test](server/shadow/test/TestShadowCamera.py) uses a synthetic movie to check idle behavior, reopening and recovery after pausing the client. The [speaker test](server/shadow/test/TestShadowSpeaker.py) compares compressed and PCM playback through private audio sinks. The [microphone test](server/shadow/test/TestShadowMicrophone.py) uses a private test tone and checks capture from the first reader to the last. Each script describes its prerequisites. Use isolated test displays and disposable files.

[TestShadowPerformance.py](server/shadow/test/TestShadowPerformance.py) builds a disposable 3840×2160 depth-30 X11 session and a separate client display, with tablet padding, temporary credentials and an isolated network namespace. It verifies mode changes, idle queue drain and actual graphics traffic. The blocked case uses nftables inside the disposable namespace. The delayed case uses netem with a one-way delay. Use the [isolated client build and test matrix](docs/console-rdp/maintainers.md#integration-tests) for these tests. They leave installed RDP clients untouched.

```sh
cmake --build build --parallel --target freerdp-shadow-cli xfreerdp winpr-hash
python3 server/shadow/test/TestShadowPerformance.py build --transport udp
python3 server/shadow/test/TestShadowPerformance.py build --transport blocked
python3 server/shadow/test/TestShadowPerformance.py build --transport udp --rate 30 --delay 55
python3 server/shadow/test/TestShadowPerformance.py build --codec 420 --vaapi
python3 server/shadow/test/TestShadowPerformance.py build --codec 444
python3 server/shadow/test/TestShadowPerformance.py build --codec hevc --vaapi
python3 server/shadow/test/TestShadowPerformance.py build --codec av1
```

**Historical benchmark from Console RDP 0.1.0.** In one six-second run per scene on a Ryzen 7 9700X with a 26 Mbps budget, the private xfreerdp client disabled AVC and used Progressive over reliable UDP. The delayed link used a 30 Mbps netem rate and 55 ms of delay each way. These are motion averages, excluding the idle detail pass.

| Test link | Scrolling text | Panning texture |
| --- | --- | --- |
| Local | 31.8 fps at 9.8 Mbps | 32.8 fps at 14.9 Mbps |
| 110 ms simulated round trip | 27.7 fps at 4.5 Mbps | 29.8 fps at 6.3 Mbps |

The benchmark draws at 60 Hz and counts distinct frame markers on the viewer. With `--interface` it counts both directions and IP headers on the test loopback, including UDP. The results depend on content, decoder, CPU and link conditions. VPN overhead and other applications sharing the connection can further reduce real-world throughput.

## Source and licensing

This README and the Linux Shadow implementation were modified for Console RDP. FreeRDP and WinPR retain their [Apache 2.0 license](LICENSE) and contributors' notices. The [package notices](packaging/console-rdp/NOTICE) cover third-party components and applicable GPL terms for binaries linked against GPL-enabled system FFmpeg. See [website credits](web/assets/CREDITS.txt) for the GPT Printer design, Manrope font and icons.

[Product releases](https://github.com/alfanick/FreeRDP/releases) carry the corresponding source and build information. The product version is separate from the underlying FreeRDP library version. See the [upstream project](https://github.com/FreeRDP/FreeRDP) for the original client, library and cross-platform build documentation.
