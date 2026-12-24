# FreeRDP Shadow for an existing Linux X11 desktop

The **x11-console** branch shares the monitor you are already using over native RDP. It is based on [FreeRDP 3.33.1](https://github.com/FreeRDP/FreeRDP/tree/3.33.1). It targets Linux X11 desktops with 10-bit color and tablet clients such as Windows App on iPad. Local and remote users see and control the same session.

**Linux listener change** — The Shadow CLI on this branch requires an explicit Tailscale IPv4 address in `100.64.0.0/10` and binds its TCP socket to `tailscale0`. Startup fails if that binding fails. Tailnet policy and RDP authentication both apply. The launch example below requires NLA and limits access to one client at a time.

## What changed from upstream

This comparison covers the **X11 Shadow server** in the 3.33.1 release. FreeRDP already implements many of these protocols elsewhere in the project.

| Area | Upstream X11 Shadow | This branch |
| --- | --- | --- |
| Capture | X11 depths 24 and 32 | Adds little-endian XRGB2101010 at depth 30. Converts a private capture to 8 bits per channel and leaves the local display unchanged. Uses MIT-SHM when available. |
| Display and input | Shares the X11 desktop, handles scan codes | Adds optional aspect padding, downscaling, a pointer drawn into the stream, Unicode keyboard input and touch coordinate correction after a desktop resize. |
| Compression | Includes AVC, RemoteFX and Progressive support | Adapts the libx264 bitrate to frame acknowledgements. Clients that disable AVC can reuse scrolling regions and send changed tiles with variable quantization. |
| Clipboard | No X11 text bridge | Bidirectional Unicode plain text via CLIPRDR, up to 64 KiB of UTF-8. File clipboard, X11 PRIMARY and rich formats are outside this bridge. |
| Client files | No X11 drive mount | RDPDR drives mounted through FUSE 3 for the connection, with separate read-only and read/write modes. |
| Sound | No X11 desktop playback capture | Redirects the default playback monitor to RDPSND through PulseAudio or pipewire-pulse. |
| Microphone | No X11 virtual input device | Publishes **FreeRDP Microphone** through PipeWire. Opens AUDIN capture on demand and closes the channel after the last reader leaves. |
| Camera | No X11 virtual video source | Publishes **FreeRDP Camera** through PipeWire with on-demand RDPECAM capture and stalled-stream recovery. Also supports an existing writable v4l2loopback output. |
| Multiple cameras | No X11 camera selection | Can list client cameras separately, including front and rear lenses, with a 1920×1080 output option. |
| Location | No X11 location provider | Requests one MS-RDPEL fix on demand. Includes a command-line reader and an optional GeoClue adapter. Requires a client that accepts the location channel. |

This branch adds no smart card, YubiKey, WebAuthn or general USB redirection to Shadow. It follows a release tag and needs explicit upstream security updates.

## Build on Linux

Install the usual FreeRDP development dependencies, CMake, pkg-config, X11, XTest, Xinerama, XFixes and Xext. For all redirections, include the development files for XCB with XFixes, FUSE 3, PulseAudio, PipeWire 0.3.34 or newer, libavcodec, libavutil and libswscale. Use an FFmpeg build with libx264 for live AVC rate control. CMake omits optional bridges when their libraries or server channels are unavailable.

```sh
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release \
  -DWITH_SERVER=ON -DWITH_SHADOW=ON -DWITH_X11=ON \
  -DWITH_FFMPEG=ON -DWITH_VIDEO_FFMPEG=ON -DWITH_SWSCALE=ON \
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
export FREERDP_SHADOW_CURSOR=1
exec ./build/server/shadow/cli/freerdp-shadow-cli \
  "/bind-address:$ip4" /port:3389 /monitors:0 /sec:nla +auth \
  "/sam-file:$sam" +may-view +may-interact /max-connections:1
```

In Windows App, add the Tailscale address as a PC. Enable the desired devices and folders in its connection settings. Select the forwarded camera or microphone in the Linux application after connecting. PipeWire camera discovery depends on application and portal support.

### Display options

| Environment variable | Effect |
| --- | --- |
| `FREERDP_SHADOW_ADAPTIVE=1` | Allows up to 40 captures per second on changing content. Prefers AVC420 when offered and adapts RemoteFX or Progressive tiles otherwise. |
| `FREERDP_SHADOW_KBPS` | Target budget in kbit/s, from 500 to 100000. The default is 10000. Frame complexity, protocol overhead and redirected data can push traffic above the target. |
| `FREERDP_SHADOW_ASPECT=2752x1976` | Center the depth-30 picture with black bars matching the requested aspect. For a 3840×2160 desktop this example sends 3840×2756 with 298 pixels above and below. |
| `FREERDP_SHADOW_INPUT=2752x1976` | Use when a client keeps sending input in its initial coordinate system. Only applies to that initial size. The value `client` enables it at any initial size. Leave unset if input already tracks the resized desktop. |
| `FREERDP_SHADOW_CURSOR=1` | Composite the XFixes pointer into the depth-30 stream for clients that hide the remote cursor. |
| `FREERDP_SHADOW_SCALE=2/3` or `FREERDP_SHADOW_HALF=1` | Downsample depth-30 content to 2560×1440 or 1920×1080 from 4K. Dimensions must be divisible by the denominator. Two-thirds takes priority. Leave both unset for native pixels. |
| `FREERDP_SHADOW_NO_SHM=1` or `FREERDP_SHADOW_NO_MOVE=1` | Disable shared-memory capture or scrolling-region copies for troubleshooting. |

### Redirection options

Only enable features for clients you trust. Desktop sound and clipboard text can leave the computer. Forwarded microphones and cameras become available to local applications during the session.

| Environment variable | Effect |
| --- | --- |
| `FREERDP_SHADOW_CLIPBOARD=1` | Share the X11 CLIPBOARD selection as text. |
| `FREERDP_SHADOW_DRIVES=1` | Mount client drives read-only under `$XDG_RUNTIME_DIR/rdp-drives-XXXXXX/<label>-<id>`. |
| `FREERDP_SHADOW_DRIVES=rw` | Enable creating, editing, moving and deleting client files. Changes affect the original client files. Close files before disconnecting. |
| `FREERDP_SHADOW_DRIVE_LINK=1` | For a single connection, maintain a stable `$XDG_RUNTIME_DIR/rdp-drives` symlink while mounted. A home-directory shortcut can point to this path. |
| `FREERDP_SHADOW_AUDIO=1` | Forward playback from the default output monitor. |
| `FREERDP_SHADOW_MICROPHONE=1` | Create `freerdp.microphone` when the client offers compatible PCM audio. |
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

The [Shadow tests](server/shadow/test/) include a disposable X11 clipboard test, a read/write drive fixture and a [motion benchmark](server/shadow/test/TestShadowMotion.py). The [camera test](server/shadow/test/TestShadowCamera.py) uses a synthetic movie to check idle behavior, reopening and recovery after pausing the client. The [microphone test](server/shadow/test/TestShadowMicrophone.py) uses a private test tone and checks capture from the first reader to the last. Each script describes its prerequisites. Use isolated test displays and disposable files.

The motion benchmark draws at 60 Hz, counts distinct frame markers seen by a second Xvfb display, and samples server TCP bytes. Scroll and pan measurements depend on scene content, CPU, negotiated codec, client decoding and network conditions. One local run used a Ryzen 7 9700X, two isolated Xvfb displays and an xfreerdp client with AVC disabled. The source was 3840×2160 at depth 30, padded to 3840×2756 for a tablet. The server used Progressive, native CPU flags and a 26000 kbit/s budget. Each scene ran for ten seconds.

| Synthetic scene | Mean visible fps | Lowest one-second fps | Mean TCP Mbps | Peak one-second TCP Mbps |
| --- | ---: | ---: | ---: | ---: |
| Scrolling text | 34.3 | 29 | 4.4 | 8.1 |
| Panning generated texture | 35.6 | 33 | 15.5 | 30.0 |

These local measurements exclude VPN overhead and redirected media. They do not predict an iPad's actual display rate. Video, non-translating changes and cold frames can use substantially more bandwidth.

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
