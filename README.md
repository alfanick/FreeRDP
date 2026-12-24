# FreeRDP Shadow for an existing Linux X11 desktop

The **x11-console** branch shares the monitor you are already using over native RDP. It is based on [FreeRDP 3.33.1](https://github.com/FreeRDP/FreeRDP/tree/3.33.1). It targets Linux X11 desktops with 10-bit color and tablet clients such as Windows App on iPad. Local and remote users see and control the same session.

**Linux listener change** — The Shadow CLI on this branch requires an explicit Tailscale IPv4 address in `100.64.0.0/10` and binds TCP and optional per-connection UDP sockets to `tailscale0`. A failed TCP bind prevents startup. A failed UDP bind leaves the session on TCP. Tailnet policy and RDP authentication both apply. The launch example below requires NLA and limits access to one client at a time.

## What changed from upstream

This comparison covers the **X11 Shadow server** in the 3.33.1 release. FreeRDP already implements many of these protocols elsewhere in the project.

| Area | Upstream X11 Shadow | This branch |
| --- | --- | --- |
| Capture | X11 depths 24 and 32 | Adds little-endian XRGB2101010 at depth 30. Converts a private capture to 8 bits per channel and leaves the local display unchanged. Uses MIT-SHM when available. |
| Display and input | Shares the X11 desktop, handles scan codes | Adds optional aspect padding, downscaling, a pointer drawn into the stream, Unicode keyboard input and touch coordinate correction after a desktop resize. |
| Compression | Includes AVC, RemoteFX and Progressive support | Adapts frame pacing, bitrate and tile quality to delivery feedback. Adds progressive first passes, tile differences, idle upgrades, lossless UI patches, scrolling copies, solid fills, a bounded tile cache and selective ZGFX compression. |
| Transport | Client-side UDP support | Adds authenticated reliable RDP-UDP and RDP-UDP2 on the server, with dynamic channel migration and TCP fallback. |
| Hardware | FFmpeg backend | Adds low-latency VAAPI AVC420 upload, live rate changes and software fallback. Can decode redirected H.264 and MJPEG camera frames via VAAPI. |
| Live controls | Startup settings | [rdpctl](server/shadow/tools/rdpctl) inspects a session and changes its quality, bandwidth budget and frame rate. |
| Touch and pen | Pointer and keyboard control | Adds optional RDPEI multitouch and pen input through Linux uinput. |
| Clipboard | No X11 text bridge | Bidirectional CLIPRDR Unicode text, with opt-in HTML, RTF and PNG or DIB images. The X11 PRIMARY selection and file lists stay separate. |
| Client files | No X11 drive mount | RDPDR drives mounted through FUSE 3 for the connection, with separate read-only and read/write modes. |
| Sound | No X11 desktop playback capture | Sends the default output monitor using RDPSND. Negotiates compressed or PCM playback, prefers the dynamic channel and falls back to static audio. |
| Microphone | No X11 virtual input device | Publishes **FreeRDP Microphone** through PipeWire, with on-demand Opus, AAC or PCM audio. Releases AUDIN after the last reader leaves. |
| Camera | No X11 virtual video source | Publishes **FreeRDP Camera** through PipeWire with on-demand RDPECAM capture and stalled-stream recovery. Also supports an existing writable v4l2loopback output. |
| Multiple cameras | No X11 camera selection | Can list client cameras separately, including front and rear lenses, with a 1920×1080 output option. |
| Location | No X11 location provider | Requests one MS-RDPEL fix on demand. Includes a command-line reader and an optional GeoClue adapter. Requires a client that accepts the location channel. |

This branch adds no smart card, YubiKey, WebAuthn or general USB redirection to Shadow. It follows a release tag and needs explicit upstream security updates.

## Build on Linux

Install the usual FreeRDP development dependencies, CMake, pkg-config, X11, XTest, Xinerama, XFixes and Xext. For all redirections, include the development files for XCB with XFixes, FUSE 3, PulseAudio, PipeWire 0.3.34 or newer, libavcodec, libavutil, libswscale, libswresample, libopus, libpng and OpenSSL. Use an FFmpeg build with libx264 for live AVC rate control. CMake omits optional bridges when their libraries or server channels are unavailable.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DWITH_SERVER=ON -DWITH_SHADOW=ON -DWITH_X11=ON \
  -DWITH_FFMPEG=ON -DWITH_VIDEO_FFMPEG=ON -DWITH_SWSCALE=ON \
  -DWITH_RDPEUDP=ON -DWITH_OPENSSL=ON -DWITH_FFMPEG_HWACCEL=ON \
  -DWITH_DSP_FFMPEG=ON -DWITH_OPUS=ON -DWINPR_UTILS_IMAGE_PNG=ON \
  -DCHANNEL_RDPEI_SERVER=ON -DCHANNEL_RDPEI_CLIENT=ON \
  -DWITH_OPENH264=OFF -DWITH_PULSE=ON -DWITH_PAM=OFF \
  -DCHANNEL_CLIPRDR_SERVER=ON -DCHANNEL_RDPDR_SERVER=ON \
  -DCHANNEL_RDPSND_SERVER=ON -DCHANNEL_AUDIN_SERVER=ON \
  -DCHANNEL_RDPECAM_SERVER=ON -DCHANNEL_LOCATION_SERVER=ON -DWITH_CLIENT_SDL=OFF
cmake --build build --parallel --target freerdp-shadow-cli
```

For a build that will run on the same CPU, set `CFLAGS="-march=native -mtune=native"` and `CXXFLAGS="-march=native -mtune=native"` before configuring a fresh build directory. These flags can make the binaries incompatible with other processors.

## Run in the logged-in X11 session

Use a dedicated, private WinPR SAM file with a separate RDP credential. Keep it and the TLS private key readable only by the desktop user. Verify the server certificate on the client. This example enables graphics and input first. Redirection is opt-in on both ends.

```sh
umask 077
ip4="$(tailscale ip -4)" || exit 1
sam="$HOME/.config/console-rdp/SAM"
test -s "$sam" || exit 1
export FREERDP_SHADOW_ADAPTIVE=1 FREERDP_SHADOW_KBPS=26000
export FREERDP_SHADOW_CURSOR=1 FREERDP_SHADOW_CONTROL=1
export FREERDP_SHADOW_HWACCEL=auto FREERDP_SHADOW_UDP=1
exec ./build/server/shadow/cli/freerdp-shadow-cli \
  "/bind-address:$ip4" /port:3389 /monitors:0 /sec:nla +auth \
  "/sam-file:$sam" +may-view +may-interact /max-connections:1
```

In Windows App, add the Tailscale address as a PC. Enable the desired devices and folders in its connection settings. Select the forwarded camera or microphone in the Linux application after connecting. PipeWire camera discovery depends on application and portal support.

### Automatic graphics and local controls

Adaptive mode keeps the monitor geometry fixed. The server respects the selected [RDP graphics capability set](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpegfx/487e57cc-cd16-44c4-add8-60b84bf6d9e4). A client can send H.264 camera frames while explicitly disabling AVC desktop graphics. On a capable client, sustained scrolling can switch from video to surface copies and tile corrections. The server restarts AVC with a keyframe when the scrolling stops and other motion resumes.

The controller samples local send queues, frame acknowledgements and client queue depth, UDP delivery statistics and negotiated RDP network measurements. It uses existing session traffic for bandwidth sampling. It coalesces pending changes when the peer falls behind. Normal mode starts restoring detail after 350 ms of stillness. Fresh damage takes priority. A 30 fps target allows faster delivery up to 60 fps when motion, encoding time and available bandwidth permit. Large repaints can briefly exceed the configured budget.

Use the [sample configuration](server/shadow/tools/console-rdp-performance.conf) as an optional systemd user service `EnvironmentFile=%h/.config/console-rdp/performance.conf` under `[Service]`. Set environment options before launch. With adaptive mode and control enabled, an authenticated session provides a mode-0600 local socket in the user's private `XDG_RUNTIME_DIR`. It accepts no network connections. Live overrides last until reset or disconnect.

```sh
install -Dm755 server/shadow/tools/rdpctl "$HOME/.local/bin/rdpctl"
rdpctl status
rdpctl watch
rdpctl status --json
rdpctl quality responsive
rdpctl bandwidth 12000
rdpctl fps 30
rdpctl fps auto
rdpctl reset
```

`quality` accepts `auto`, `responsive` or `sharp`. The last mode adds lossless detail for text-like areas. `bandwidth` takes 500 to 100000 kbit/s. A numeric `fps` sets a fixed pacing target from 1 to 60. Use `fps auto` to restore the configured range. The reported fps counts server motion frames, excluding idle repairs. It cannot measure the final display rate on a remote tablet. JSON statistics include separate TCP and UDP counters, frame ACK timing, the current graphics codec, hardware use, cache hits, upgrades and redirected media bytes. Audio format IDs are WAVE format tags.

### Reliable UDP

With `FREERDP_SHADOW_UDP=1`, Shadow attempts a TLS-protected reliable tunnel when both endpoints support [RDP multitransport](https://learn.microsoft.com/en-us/openspecs/windows_protocols/ms-rdpemt/) and channel synchronization. TCP remains responsible for the main RDP connection. The UDP socket uses the same numeric Tailscale IPv4 address, device and port as the accepted TCP socket. A client must also enable UDP. The server validates the peer, request ID and connection cookie before moving channels. GFX and eligible dynamic audio, microphone and camera data can migrate after Soft-Sync. The lossy transport is disabled.

One peer can own the UDP port at a time. Unsupported clients, unavailable UDP, failed setup and an explicit migration refusal leave the session on TCP. An established tunnel failure can require reconnecting to the same desktop. The server suppresses a new UDP attempt from that peer for 30 seconds after a failed migration or tunnel loss. A ready UDP tunnel can have zero graphics bytes until the next repaint. Check `udp_gfx` while moving a window to verify delivery.

### Display options

| Environment variable | Effect |
| --- | --- |
| `FREERDP_SHADOW_ADAPTIVE=1` | Enable automatic quality and frame pacing. |
| `FREERDP_SHADOW_FPS=30` and `FREERDP_SHADOW_MAX_FPS=60` | Set the normal and maximum motion targets from 1 to 60. |
| `FREERDP_SHADOW_QUALITY=auto` | Set the initial quality preference. |
| `FREERDP_SHADOW_CONTROL=1` | Enable the local `rdpctl` interface for a single authenticated viewer. |
| `FREERDP_SHADOW_HWACCEL=auto` | Try VAAPI for desktop AVC420 and compatible camera streams. Set `FREERDP_VAAPI_DEVICE` to select a render node. Software codecs remain available. |
| `FREERDP_SHADOW_AVC444=1` | Allow optional software AVC444 or AVC444v2 on compatible clients. The default adaptive profile prefers AVC420 and lossless detail for text. |
| `FREERDP_SHADOW_KBPS` | Target budget in kbit/s, from 500 to 100000. The default is 10000. Frame complexity, protocol overhead and redirected data can push traffic above the target. |
| `FREERDP_SHADOW_ASPECT=2752x1976` | Center the depth-30 picture with black bars matching the requested aspect. For a 3840×2160 desktop this example sends 3840×2756 with 298 pixels above and below. |
| `FREERDP_SHADOW_INPUT=2752x1976` | Use when a client keeps sending input in its initial coordinate system. Only applies to that initial size. The value `client` enables it at any initial size. Leave unset if input already tracks the resized desktop. |
| `FREERDP_SHADOW_CURSOR=1` | Composite the XFixes pointer into the depth-30 stream for clients that hide the remote cursor. |
| `FREERDP_SHADOW_SCALE=2/3` or `FREERDP_SHADOW_HALF=1` | Downsample depth-30 content to 2560×1440 or 1920×1080 from 4K. Dimensions must be divisible by the denominator. Two-thirds takes priority. Leave both unset for native pixels. |
| `FREERDP_SHADOW_NO_SHM=1` or `FREERDP_SHADOW_NO_MOVE=1` | Disable shared-memory capture or scrolling-region copies for troubleshooting. |

### Redirection options

Only enable features for clients you trust. Desktop sound and selected clipboard formats can leave the computer. Forwarded microphones and cameras become available to local applications during the session.

| Environment variable | Effect |
| --- | --- |
| `FREERDP_SHADOW_CLIPBOARD=1` | Share the X11 CLIPBOARD selection as text, up to 64 KiB of UTF-8. |
| `FREERDP_SHADOW_CLIPBOARD=rich` | Add HTML, RTF and PNG or uncompressed DIB images on demand. Markup is limited to 1 MiB and PNG to 32 MiB. |
| `FREERDP_SHADOW_TOUCH=1` | Enable up to 16 concurrent contacts and one pen when the client offers RDPEI and the desktop user can write `/dev/uinput`. This grants remote input to the existing session. The normal pointer and keyboard remain available. |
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

The [installer](server/shadow/tools/install-rdp-geoclue) targets systemd, Python 3 and GeoClue with `network-nmea` Unix socket support, tested on Linux Mint with GeoClue 2.7.2. It expects a `geoclue` user, `/run/user/<uid>` for the desktop runtime directory and no existing custom NMEA socket. Review the script and run the preflight before installing from the repository root.

```sh
server/shadow/tools/install-rdp-geoclue --check "$(id -u)"
sudo /usr/bin/python3 -I "$PWD/server/shadow/tools/install-rdp-geoclue" "$(id -u)"
```

The installer enables `rdp-geoclue.socket`, adds a GeoClue configuration drop-in, updates the local AppArmor rule when applicable and restarts GeoClue if running. It refuses to overwrite an existing installation.

To remove the adapter, disable and stop `rdp-geoclue.socket`, then remove `/etc/systemd/system/rdp-geoclue.socket`, `/etc/systemd/system/rdp-geoclue@.service`, `/etc/geoclue/conf.d/90-rdp-location.conf` and `/usr/local/libexec/rdp-geoclue`. If the installer added `/run/rdp-geoclue.sock rw,` to `/etc/apparmor.d/local/usr.libexec.geoclue`, remove just that rule and reload the profile. Run `systemctl daemon-reload` and `systemctl try-restart geoclue.service` as administrator.

## Test the fork

Run `python3 server/shadow/test/TestShadowGeoClue.py` to check synthetic fixes, cancellation, access restrictions and the coordinate-free CLI output using isolated Unix sockets. This test never requests the device's location.

The [Shadow tests](server/shadow/test/) include a disposable X11 clipboard test, a read/write drive fixture and a [motion benchmark](server/shadow/test/TestShadowMotion.py). The [camera test](server/shadow/test/TestShadowCamera.py) uses a synthetic movie to check idle behavior, reopening and recovery after pausing the client. The [speaker test](server/shadow/test/TestShadowSpeaker.py) compares compressed and PCM playback through private audio sinks. The [microphone test](server/shadow/test/TestShadowMicrophone.py) uses a private test tone and checks capture from the first reader to the last. Each script describes its prerequisites. Use isolated test displays and disposable files.

[TestShadowPerformance.py](server/shadow/test/TestShadowPerformance.py) builds a disposable 3840×2160 depth-30 X11 session and a separate client display, with tablet padding, temporary credentials and an isolated network namespace. It verifies mode changes, idle queue drain and actual graphics traffic. The blocked case uses nftables inside the disposable namespace. The delayed case uses netem with a one-way delay. These tests need a separate capable client build. They leave installed RDP clients untouched.

```sh
cmake --build build --parallel --target freerdp-shadow-cli xfreerdp winpr-hash
python3 server/shadow/test/TestShadowPerformance.py build --transport udp
python3 server/shadow/test/TestShadowPerformance.py build --transport blocked
python3 server/shadow/test/TestShadowPerformance.py build --transport udp --rate 30 --delay 55
python3 server/shadow/test/TestShadowPerformance.py build --codec 420 --vaapi
python3 server/shadow/test/TestShadowPerformance.py build --codec 444
```

In one six-second run per scene on a Ryzen 7 9700X with a 26 Mbps budget, the private xfreerdp client disabled AVC and used Progressive over reliable UDP. The delayed link used a 30 Mbps netem rate and 55 ms of delay each way. These are motion averages, excluding the idle detail pass.

| Test link | Scrolling text | Panning texture |
| --- | --- | --- |
| Local | 31.8 fps at 9.8 Mbps | 32.8 fps at 14.9 Mbps |
| 110 ms simulated round trip | 27.7 fps at 4.5 Mbps | 29.8 fps at 6.3 Mbps |

The benchmark draws at 60 Hz and counts distinct frame markers on the viewer. With `--interface` it counts both directions and IP headers on the test loopback, including UDP. The results depend on content, decoder, CPU and link conditions. VPN overhead and other applications sharing the connection can further reduce real-world throughput.

---

## Upstream README and build badges

# FreeRDP: A Remote Desktop Protocol Implementation

FreeRDP is a free implementation of the Remote Desktop Protocol (RDP), released under the Apache license.
Enjoy the freedom of using your software wherever you want, the way you want it, in a world where
interoperability can finally liberate your computing experience.

## Code Quality Status

[![abi-checker](https://github.com/FreeRDP/FreeRDP/actions/workflows/abi-checker.yml/badge.svg)](https://github.com/FreeRDP/FreeRDP/actions/workflows/abi-checker.yml)
[![clang-tidy-review](https://github.com/FreeRDP/FreeRDP/actions/workflows/clang-tidy.yml/badge.svg?event=pull_request_target)](https://github.com/FreeRDP/FreeRDP/actions/workflows/clang-tidy.yml)
[![CodeQL](https://github.com/FreeRDP/FreeRDP/actions/workflows/codeql-analysis.yml/badge.svg?branch=master)](https://github.com/FreeRDP/FreeRDP/actions/workflows/codeql-analysis.yml)
[![mingw-builder](https://github.com/FreeRDP/FreeRDP/actions/workflows/mingw.yml/badge.svg)](https://github.com/FreeRDP/FreeRDP/actions/workflows/mingw.yml)
[![macos-builder](https://github.com/FreeRDP/FreeRDP/actions/workflows/macos.yml/badge.svg)](https://github.com/FreeRDP/FreeRDP/actions/workflows/macos.yml)
[![[arm,ppc,ricsv] architecture builds](https://github.com/FreeRDP/FreeRDP/actions/workflows/alt-architectures.yml/badge.svg)](https://github.com/FreeRDP/FreeRDP/actions/workflows/alt-architectures.yml)
[![[freebsd] architecture builds](https://github.com/FreeRDP/FreeRDP/actions/workflows/freebsd.yml/badge.svg)](https://github.com/FreeRDP/FreeRDP/actions/workflows/freebsd.yml)
[![coverity](https://scan.coverity.com/projects/616/badge.svg)](https://scan.coverity.com/projects/freerdp)

## Resources

Project website: https://www.freerdp.com/

Issue tracker: https://github.com/FreeRDP/FreeRDP/issues

Sources: https://github.com/FreeRDP/FreeRDP/

Downloads: https://pub.freerdp.com/releases/

Wiki: https://github.com/FreeRDP/FreeRDP/wiki

API documentation: https://pub.freerdp.com/api/

Security policy: https://github.com/FreeRDP/FreeRDP/security/policy

FAQ: https://github.com/FreeRDP/FreeRDP/wiki/FAQ

### Contact

* Matrix room : `#FreeRDP:matrix.org` (main)
  * IRC channel : `#freerdp @ irc.oftc.net` (bridged)
* Mailing list: https://lists.sourceforge.net/lists/listinfo/freerdp-devel

## Microsoft Open Specifications

Information regarding the Microsoft Open Specifications can be found at:
https://www.microsoft.com/openspecifications/

A list of reference documentation is maintained here:
https://github.com/FreeRDP/FreeRDP/wiki/Reference-Documentation

## Compilation

Instructions on how to get started compiling FreeRDP can be found on the wiki:
https://github.com/FreeRDP/FreeRDP/wiki/Compilation
