# Console RDP Web experiment

Open a link to control the desktop already running on the host. The packaged
launcher supports X11 and Wayland on Plasma, GNOME and Hyprland. It starts a
temporary server for one monitor and follows the browser viewport by default.
Run it as the logged-in user. It leaves the installed service, settings and
ports alone.

## Temporary sharing

The package and temporary launcher are available from 0.7.0. Start in a
terminal on the desktop you want to share. Sign in to Tailscale first and
check that your user can run Serve on this device.

```sh
# Private link
curl -fsSL https://alfanick.github.io/FreeRDP/share.sh | bash

# Check dependencies, signature, desktop access and network state without sharing
curl -fsSL https://alfanick.github.io/FreeRDP/share.sh | bash -s -- --check

# Public link with a 30-minute limit
curl -fsSL https://alfanick.github.io/FreeRDP/share.sh | bash -s -- --funnel
```

From 0.7.1 the four words after `#` are the whole access key. For example,
`https://desktop.example/#amber-fox-quiet-panda` opens the desktop in
automatic mode. You can also open the host address and type the words with
spaces or hyphens. The browser clears the fragment before connecting and
sends the words in the authorization header. **Keep the words, link and QR
code private.** The launcher limits incorrect guesses across all clients
to a burst of eight, then one more every five seconds.

Ctrl+C closes the share and removes the temporary download. Closing a
browser session lets you reconnect with the original link until the
launcher stops.

The script first checks for an installed web package of the matching
version. Otherwise it verifies the signed release manifest, downloads the web
client and checks the installed server files against release checksums.
It fetches only the selected X11 or Wayland backend if those files differ or
are missing. It fetches fallback copies of Opus, uriparser or json-c only for
unresolved libraries and only when the distribution provided license files.
With no installed backend, the launcher downloads the selected server and
web client in parallel. It chooses a single CPU build where available.
Each batch is verified before extraction.

| Host state | Example binary download on Ubuntu 26.04 x86-64 |
|---|---:|
| Matching web and server packages | 0 MB |
| Matching server only | 4.75 MB |
| Neither package, X11 | 6.33–6.38 MB |
| Neither package, Wayland | 6.35–6.39 MB |

These [local packaging measurements](bench/share-startup.md) use decimal MB and exclude verification metadata and
optional fallback libraries. The default gateway and `--mode viewer` skip
the full browser-side FreeRDP module. Select `--mode wasm`, `--mode udp` or
`--mode websocket` when starting the share to download it (1.3 MB extra).
The temporary download carries one gzip copy of each selected browser asset.
The script expands them locally. Installed packages include all modes and
Brotli. The launcher leaves no download cache behind.

Use Bash, curl, gpgv or gpg, Python 3 with XZ support, gzip, standard system tools
and a writable, executable temporary directory. Set `TMPDIR` if your usual
temporary mount forbids execution.

On APT and DNF systems, a missing shared library can also come from its native
package. The signed build inventory identifies the package that provided each
library. The launcher downloads each needed package once, extracts it without
running package scripts and exposes only the missing library names. It checks
again for indirect dependencies. APT uses the existing distribution-signed
indexes through gpgv and reuses a cached DEB if its digest matches. On
Fedora a cold repository cache can cost roughly 50 MiB, so the launcher asks
before fetching fresh metadata. Any temporary indexes leave with the share.

Working Tailscale, desktop services, drivers and the base system runtime remain
host prerequisites. Missing or unverifiable dependencies produce a diagnostic.
No package is installed, no service is registered and no tailnet policy changes.

Binary downloads follow the native package targets on x86-64 and ARM64.
Arch and Omarchy stable are x86-64 only. On [NixOS](../../nix/README.md#optional-browser-sharing)
use the flake output instead.

## Optional installed command

After configuring the project repository, install `console-rdp-web` with
APT, DNF or pacman. It depends on the exact matching Console RDP build.
On Fedora, run the updated setup once if your old managed repository only
allows `console-rdp`. On Arch and Omarchy, select the backend for your
desktop if pacman asks. The ordinary installer keeps web access opt-in.
Installing the add-on opens no listener.

```sh
console-rdp-web --check
console-rdp-web
console-rdp-web --funnel
```

The same options work with `share.sh`. Choose `--monitor 0` on X11 or
`--connector DP-1` on Wayland. Use `--fixed` to keep the current desktop
size. On Wayland approve screen and control access locally and select one
monitor. When the portal needs an application identity and none is installed,
the launcher temporarily links a hidden, non-launching descriptor into your
user applications directory. It removes its link on exit and recognizes its
own stale link after a crash. Hyprland asks separately about input and
clipboard. Window management and any virtual output need separate approval
for dynamic resizing.
Without a working GNOME extension, you can accept fixed-size sharing.
The temporary launcher does not install or enable the extension.
Plasma 6.8.4 in our test VM required fixed-size sharing because its output
registry differed from the one this server supports.

An active RDP session or a pending layout recovery blocks sharing. An idle
service may remain active if the desktop is free. An idle Wayland server can
still own the portal lease. If another client takes over the installed service,
the web share closes. If restoration is blocked, unlock locally and retry
the launcher from the same desktop.

## Development launcher for X11

From the root of this checkout in your X11 session, disconnect any existing
RDP client and run

```sh
./run_web
```

This builds a private X11 Shadow binary with browser feedback.

Scan the QR code or open the entire printed link, including the fragment.
The page connects immediately. Tap the small handle at the top for the
soft keyboard, volume, clipboard, connection details, fullscreen and disconnect. A single
finger controls the mouse. Use Disconnect for an orderly layout restore.
Ctrl+C in the launching terminal stops sharing and expires the link.
Use the original link to open another tab after disconnecting the first.
A plain page refresh loses the secret because the page clears its URL.

**The URL grants control of the real desktop, including sound and clipboard access.**
Treat the QR code like a password. Do not send terminal output to shared
logs. One browser may connect at a time. The secret is reusable during
that launcher run. Private mode uses Tailscale Serve on HTTPS 443 when
available and falls back to 7443 if occupied. Existing Serve and Funnel
mappings stay separate, including services mounted on a different path.
The site never asks you to enter the installed server password.

The launcher prints the private link and QR code, then a short connection
summary with the browser, OS, browser transport, RDP transport and graphics
encoding. Browser and OS names are best estimates. Some iPad browsers
identify themselves as Safari on macOS. The summary reports RDP over UDP
only after the server has sent graphics on that tunnel.

For diagnostics run `./run_web --mode udp --log-level debug`. The available
levels are `error`, `warn`, `info`, `debug` and `trace`. The relay uses short
failure categories and transport counters. Keep launch output private at
every level because the URL and QR code grant access to the session.

### Sound and sharing

All five modes expose the same controls. The optional public link uses the
gateway viewer. Anyone holding that link can hear desktop audio and request
desktop clipboard data. Only share it with someone you trust.

| Control | What to expect |
| --- | --- |
| Speaker | Tap the desktop or press a key to start playback. Use **Enable sound** if the browser needs a separate tap. Tap the speaker to mute or unmute. The top menu has a volume slider. |
| Microphone | Start recording from the remote microphone in a desktop app. Choose **Allow once** in the viewer, then grant browser access if prompted. |
| Camera | Open the remote camera in a desktop app. Choose **Allow once**. The front camera is preferred. **Flip** switches lenses on the same virtual camera when the device supports it. |
| Location | A desktop request offers one fresh fix. Repeated requests show a small **Share location once** button. Each tap permits one fix. A request expires in about 18 seconds. |
| Clipboard | Copy first, open the top menu, choose **To desktop** or **From desktop**, then paste in the receiving app. Recopy desktop content after connecting. Browser restrictions may require a manual text transfer. |

Microphone and camera requests follow desktop readers. Opening the link
doesn't ask for either device. Each start needs a tap even if the browser
remembers permission. Multiple desktop apps can share the active stream.
Use **Stop** at any time. When the last reader leaves, the server closes the
request. If you declined, close and reopen the device in the desktop app
to request it again.

Hiding the tab stops capture and outstanding location work. If a reader
is still open on return, open the menu and review its request to approve
again. Sound can continue if the browser allows background playback.
Disconnecting closes all devices. The expanded statistics panel shows
playback rate and queue, microphone rate, camera height, frame rate and bitrate.
**Media path** names the channels with recorded RDP-UDP bytes during the
session. The gateway viewer always carries browser media over WebSocket.

Clipboard limits are 64 KiB of Unicode text, 1 MiB of sanitized HTML and
8 MiB of PNG data up to 12 megapixels. Rich text keeps basic formatting and
drops scripts, attributes, styles and URLs. Browser offers expire after
two idle minutes or on tab hide. Copying never simulates a paste or
synchronizes future selections.

### Choosing a path

| Command | RDP endpoint | Desktop traffic between browser and host |
| --- | --- | --- |
| `./run_web` or `--mode auto` | Local FreeRDP worker | WebSocket first, WebRTC on private WebSocket setup failure |
| `./run_web --mode viewer-ws` | Local FreeRDP worker | WebSocket over HTTPS, lightweight viewer |
| `./run_web --mode viewer` | Local FreeRDP worker | WebRTC ordered data channel over UDP, WebSocket fallback |
| `./run_web --mode websocket` | Full FreeRDP in WASM | RDP stream over WebSocket |
| `./run_web --mode wasm` | Full FreeRDP in WASM | RDP stream over ordered WebRTC, WebSocket fallback |
| `./run_web --mode udp` | Full FreeRDP in WASM | RDP stream and a separate unordered, zero-retransmit WebRTC channel for RDP-UDP |

Try the default for a small download on Wi-Fi. For a difficult mobile link,
also try `--mode websocket`. See the [measured comparison](bench/README.md)
for typing delays, scrolling, bandwidth and video results. The launcher
omits the mode by default and adds it for explicit private overrides. Changing modes needs no iPad
configuration. If WebRTC setup fails, the relay can open a WebSocket.
RDP-UDP is negotiated independently and may stay on TCP. Loss of an
established channel can require reconnecting.
If the full client stops, **Use lightweight viewer** opens a new connection
with the native gateway and WebSocket. The page waits for a tap before
starting another RDP session. If the browser itself discarded the tab,
reopen the original private link.

Live resizing is automatic. On a tablet, the page waits for the visible
viewport to settle before its initial request. Small toolbar changes get
a longer delay than rotation. Opening the software keyboard fits the image
locally while keeping the desktop layout. A hardware keyboard can keep
typing after rotation. Tap the desktop to restore focus if the browser
has intercepted a shortcut.

If typing does nothing, open the top handle, choose the keyboard and tap
the field beside **Type on desktop**. This gives the browser an explicit
editing target. When the system keyboard stays hidden, an on-page keyboard
provides physical keys with US labels. The remote desktop applies its own
layout. Tap Ctrl, Shift, Alt or Super to arm a shortcut for the next key.
**Done** returns focus to the desktop.

The statistics button pins a compact readout above the upper-right corner
of the desktop. Keep typing with it open. The chevron expands additional
measurements and **×** dismisses it. **Input events** counts browser key downs, committed
edits and on-page strokes. **Sent · relay** counts key presses emitted by
the page and accepted for delivery to the native worker. Modifiers and
UTF-16 pairs can produce multiple presses. The relay count updates on the
next poll and is unavailable in full WASM mode. It does not confirm that
the focused application consumed the key. Diagnostics contain aggregate
counts without key values or text.

Compare the resolution in the header with **Desktop** in the expanded panel. The first
is the graphics surface. The second comes from the actual capture area.
An exact match means the desktop changed size. A scaled fallback may have
the right number of RDP pixels even while the physical desktop stayed at
its original resolution. With `--log-level debug` the launcher logs these dimensions and the
server's reason on changes, without logging keys or screen contents.

The connection panel distinguishes the browser transport from the RDP
transport. UDP readiness alone does not count as UDP graphics. Look for
graphics bytes on the UDP tunnel. **HTTP RTT** times a browser request
after subtracting the relay's local probe time. **RTT / ACK** pairs the
filtered path round trip with the server's smoothed frame acknowledgment
time. Check **RTT source** during startup or after feedback expires. A
local RDP reading covers only the worker to Shadow hop. Frame counts
describe client processing before display scanout. The encoder is reported
by Shadow. A hardware preference in WebCodecs cannot prove which decoder
the browser ultimately used.

### Estimating the browser link

**In / target** compares the payload arriving in the browser with the
server's current encoder target. The small history graph tracks the
latest 23 receive-rate observations relative to their peak. **Estimate**
shows the filtered delivery rate and the model's confidence score.
**≥** marks a lower-bound observation when the desktop appears to be
sending less than the link can carry. **≈** marks an estimate under
load. **Last** means no new payload arrived in the last report. A dash
means the model needs more data. The percentage reflects sample age and
variance. It is neither link utilization nor a measured error bound.
Traffic is entirely session-driven. There is no speed test.

The browser normally reports once per second and speeds up to about
350 ms during busy, delayed transfers. The relay checks cumulative delivery
against bytes that actually left the gateway. It counts outstanding ordered
data from the previous report, allows for an SCTP flight window and keeps
decode backlog separate. Missing unordered packets never accrue permanent
queue debt. In the native viewer, RDP graphics ACKs also carry the
browser's outstanding decode bytes. A four-frame window bounds how much
work can be committed ahead of the viewer.

The temporary Shadow opts into `FREERDP_SHADOW_RELAY_FEEDBACK=1`.
The relay sends a versioned `link1` datagram over the private Unix
control socket. No extra network port is opened. The active graphics
filter takes one observation per fresh report and discards the old
loopback model on transition. Under WebRTC, the relay prefers active
SCTP timing, followed by fresh ICE and then HTTP timing. It also supplies
congestion and receiver windows and buffered bytes. Arrival gaps, message
timing variation and the viewer's p90 frame-end to presentation callback
delay aid diagnosis. These values cannot measure physical scanout or
packet loss. Real RDP-UDP still contributes retransmits and pending bytes.
Samples expire after three seconds. Hidden tabs pause feedback.

**Budget** is a temporary limit on the private server. The relay reduces
it when delivery falls behind, leaves headroom for input and lets useful
desktop traffic explore capacity again. After sustained low latency and
a drained queue, it restores the original ceiling. The model can only
react to a bandwidth drop after observing it. Previously queued video may
still arrive late. See [the shaped-link tests](bench/README.md#relay-feedback).

### Optional public link

```sh
./run_web --funnel
```

This explicitly asks [Tailscale Funnel](https://tailscale.com/docs/features/tailscale-funnel)
to expose a public HTTPS endpoint for up to 30 minutes. It tries 443 first
and uses 10000 if 443 is occupied or disallowed. Anyone
on the internet with the complete URL can control the desktop. There is
no identity check on the recipient. Close the terminal process promptly
after use. This needs Funnel eligibility, host policy and an unused port.
The launcher never enables public sharing as a fallback. Only the
gateway viewer over WSS is accepted on this path. No RDP credentials,
ICE candidates, or full RDP binary are offered in Funnel mode. Tests
simulate the Funnel CLI and verify the HTTP restrictions locally.
A public desktop was never exposed during development.

Serve and Funnel terminate HTTPS on the host and proxy HTTP to a loopback
listener. They also handle the WebSocket upgrade. Funnel is a TCP proxy.
Private WebRTC traffic uses its own [DTLS-protected data channels](https://www.rfc-editor.org/rfc/rfc8831.html)
with tailnet IPv4 candidates, independent of the HTTPS signaling path.
No public STUN or TURN servers are configured. A tailnet may itself use a
relay, so WebRTC UDP does not prove a direct physical network route.

## Architecture

* The Go relay draws four independent words from a list of 7,772 entries
  for each launch. It creates a separate 256-bit session ID for each
  connection, a temporary NLA identity
  and a pinned certificate. It starts the selected Shadow backend in
  a private per-run directory. Both its ordinary and dynamic sockets bind
  to loopback. The browser cannot supply the RDP destination. The launcher
  holds the installed dynamic layout lock until shutdown. Avoid concurrent
  desktop sessions. Check stderr for the recovery journal path if layout
  recovery fails. A hard kill cannot guarantee cleanup.
* In viewer mode, a [native FreeRDP client](native/protocol.md) receives
  credentials over a local socket pair. NLA and TLS stay on loopback. The
  browser receives drawing commands, original HEVC or H.264 bitstreams and
  compressed Progressive tiles. No video transcoding is needed. A small
  WASM decoder starts during setup so the first text edit does not trigger
  a download. The viewer applies a frame's scroll copies, tile repairs and
  video together before acknowledging presentation. Planar updates and
  compatibility fallback use compressed RGBA rectangles.
* Console RDP produces full-range BT.709 video from sRGB pixels. If a
  sequence header omits the range or declares limited range, both clients
  repair the metadata before WebCodecs decodes the image. This preserves
  shadow and highlight detail without re-encoding the video.
* The full WASM client runs FreeRDP, WinPR and the required OpenSSL code
  inside the tab. It receives **only the disposable credentials** after
  the relay accepts the link. RDP security still runs inside the browser
  transport in these modes. The stream and datagram callbacks are separate.
  RDP-UDP keeps its own sequencing, reliability and tunnel security. The
  1132-byte RDP-UDP limit fits one SCTP data chunk in this setup.
* WebCodecs probes HEVC and H.264 support. If the browser rejects a video
  copy to shared WASM memory, the decoder retries with a reusable private
  buffer. A viewer decode failure offers another codec. Progressive and lossless updates work
  without WebCodecs. For diagnosis insert `&codec=h264`, `&codec=progressive`
  or `&tiles=off` before the # in a printed mode URL.
* Viewport size uses device pixel ratio within the server's supported
  range, with even width and an area limit. Rotation and size changes
  settle before display control sends a new layout. Pointer mapping
  accounts for scaling and any letterboxing during the transition.

### How device redirection works

The experimental launcher uses the existing Shadow configuration options for
RDPSND, AUDIN, RDPECAM, RDPELocation and CLIPRDR. It directs desktop media to
the user's PulseAudio socket and PipeWire runtime. For location, a same-user
Unix socket forwards a local request to the temporary server's private runtime.
The launcher leaves an existing location endpoint alone. If another session
owns it, this demo cannot provide the default location source.

The native gateway runs the RDP channels in the host worker. Three independent
WebSockets carry audio, camera, and clipboard with location. They use the same
origin and session as the main connection, even if the desktop uses WebRTC.
The WASM client runs the same channel code inside the tab. Its devices share the
negotiated RDP transport. The UDP indicator confirms the graphics route only.
[Worker framing and limits](native/protocol.md#browser-devices) describe the
handoff. There is still one pointer and no native multitouch.

Speakers use stereo Opus at 48 kHz. The existing server can select 96 or 48 kbps.
Voice uses mono Opus at about 32 kbps. A separate AudioWorklet primes playback
with 40 ms and caps queued audio at 150 ms. Browsers without working native
Opus load [libopus](./build-opus.sh) on demand. The build includes its license.
Muting stops browser playback. In full WASM mode the encrypted RDP stream can
still carry speaker packets.

Camera capture starts at a 720p target. The browser prefers H.264 and can send
MJPEG when it cannot encode H.264. With a capable camera and enough headroom,
H.264 targets up to 1080p30. The browser watches frame acknowledgements, pending
bytes, and reported network pressure. It sheds camera frames and lowers the
target before spending more bandwidth, then waits for sustained headroom to
increase detail. A neutral frame keeps the desktop reader alive while consent
is pending. The browser opens no camera for those frames.

## Build and verify

The source launcher targets a Linux X11 session with a private XDG runtime directory and
permission to run Tailscale Serve. Source builds need Go 1.26, CMake, a C
toolchain, pkg-config, OpenSSL and zlib development files, Bash, curl,
flock, Python 3 with Brotli, and rootless Podman. The first build downloads
Go modules, a digest-pinned Emscripten image and checksum-verified source
archives. The private server uses the Ubuntu 26.04 build dependencies
and needs the corresponding runtime libraries on the host. The launcher
verifies its loader and codec support. Compilation of the browser payload runs without networking.
No root privileges or installation into the system FreeRDP paths are needed.

```sh
./run_web --build-only
./run_web --help
(cd client/Web/relay && go test -race ./... && go vet ./...)
```

Build outputs live in `build-web/`. The launcher normally checks a source
fingerprint and rebuilds changed assets. Use `--no-build` only to reuse an
existing browser, worker and Shadow build. To compare an older server,
use `--shadow /usr/lib/console-rdp/x11/shadow`. It can take temporary budget
adjustments but lacks the direct filter input. The relay itself is rebuilt with Go's
cache. Delete the ignored build tree when changing SDKs. The `--local`
test option accepts only a selected test display or test target and binds
HTTP to loopback. It is for the isolated [test harness](bench/README.md).

Measured cold assets with this build, in bytes

| Client | Raw | Gzip | Brotli |
| --- | ---: | ---: | ---: |
| Viewer including tile decoder | 653,698 | 277,038 | 241,174 |
| Full FreeRDP including page | 3,549,737 | 1,491,859 | 1,238,428 |

Sizes include the optional Opus download and license. They exclude the host worker, relay, HTTP headers and session traffic.
The build checks each Brotli payload against 2 MiB. See `build-web/build.log`
for per-file sizes. The full client's graphics and input code is shared
with the viewer where possible. Desktop Chromium, Firefox and Linux WebKit
were exercised against synthetic displays. An iPad LAN session using
the default viewer negotiated hardware HEVC and changed the physical
desktop from 2752×1792 to 2064×2480 and back. This confirms the display
path on one device. Browser-specific input and color accuracy are covered
by the [focused tests](bench/README.md#ipad-regressions).
