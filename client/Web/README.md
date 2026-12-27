# Console RDP Web experiment

Open a link to control the desktop already running on the host. The demo
shares one X11 monitor, follows the browser viewport, and restores the local
layout after disconnect. It uses the installed Console RDP server without
replacing the service, editing its config or changing its listening ports.

## Run on Neptun

From the root of this checkout in your desktop session, disconnect any
existing RDP client and run

```sh
./run_web
```

Scan the QR code or open the entire printed link, including the fragment.
The page connects immediately. Tap the small handle at the top for the
soft keyboard, connection details, fullscreen and disconnect. A single
finger controls the mouse. Use Disconnect for an orderly layout restore.
Ctrl+C in the launching terminal stops sharing and expires the link.
Use the original link to open another tab after disconnecting the first.
A plain page refresh loses the secret because the page clears its URL.

**The URL grants keyboard, pointer and screen access to your actual desktop.**
Treat the QR code like a password. Do not send terminal output to shared
logs. One browser may connect at a time. The secret is reusable during
that launcher run. Private mode uses Tailscale Serve on HTTPS 7443,
requires tailnet connectivity and stops if the port is already configured.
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

### Choosing a path

| Command | RDP endpoint | Desktop traffic between browser and host |
| --- | --- | --- |
| `./run_web` or `--mode viewer-ws` | Local FreeRDP worker | WebSocket over HTTPS, lightweight viewer |
| `./run_web --mode viewer` | Local FreeRDP worker | WebRTC ordered data channel over UDP, WebSocket fallback |
| `./run_web --mode websocket` | Full FreeRDP in WASM | RDP stream over WebSocket |
| `./run_web --mode wasm` | Full FreeRDP in WASM | RDP stream over ordered WebRTC, WebSocket fallback |
| `./run_web --mode udp` | Full FreeRDP in WASM | RDP stream and a separate unordered, zero-retransmit WebRTC channel for RDP-UDP |

Try the default for a small download on Wi-Fi. For a difficult mobile link,
also try `--mode websocket`. See the [measured comparison](bench/README.md)
for typing delays, scrolling, bandwidth and video results. The launcher
writes the selected mode into the URL, so changing modes needs no iPad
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

The details panel shows **Input events** for browser key downs, committed
edits and on-page strokes. **Sent · relay** counts key presses emitted by
the page and accepted for delivery to the native worker. Modifiers and
UTF-16 pairs can produce multiple presses. The relay count updates on the
next poll and is unavailable in full WASM mode. It does not confirm that
the focused application consumed the key. Diagnostics contain aggregate
counts without key values or text.

Compare **RDP display** with **Desktop** in the connection panel. The first
is the graphics surface. The second comes from the actual capture area.
An exact match means the desktop changed size. A scaled fallback may have
the right number of RDP pixels even while the physical desktop stayed at
its original resolution. With `--log-level debug` the launcher logs these dimensions and the
server's reason on changes, without logging keys or screen contents.

The connection panel distinguishes the browser transport from the RDP
transport. UDP readiness alone does not count as UDP graphics. Look for
graphics bytes on the UDP tunnel. The browser round trip times the stats
request and includes HTTP processing and queueing. The RDP RTT in viewer
mode covers only the local worker to Shadow hop. Frame counts indicate
client processing, not physical display scanout. The encoder is reported
by Shadow. A hardware preference in WebCodecs cannot prove which decoder
the browser ultimately used.

### Optional public link

```sh
./run_web --funnel
```

This explicitly asks [Tailscale Funnel](https://tailscale.com/docs/features/tailscale-funnel)
to expose a public HTTPS endpoint on 10000 for up to 30 minutes. Anyone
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

* The Go relay creates a new 256-bit URL secret, a temporary NLA identity
  and a pinned certificate. It starts the installed X11 Shadow binary in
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

### Future devices

Only display control, graphics and their dynamic channel transport are
selected by the build profile. Speakers, microphone, camera, location,
clipboard and true multitouch are absent. Keep RDP channel negotiation in
FreeRDP for the next phase. The gateway can translate RDPSND, AUDIN,
RDPECAM, RDPELocation and CLIPRDR into separate browser streams. Each
needs explicit consent where applicable, independent flow control and
teardown on disconnect. The browser should request devices only when
needed. Do not put camera buffers or bulk clipboard transfers ahead of
input or audio. A public WSS connection will need a separate latency and
permission review for those channels.

## Build and verify

The experiment targets a Linux X11 session with Console RDP installed at
`/usr/lib/console-rdp/x11/shadow`, a private XDG runtime directory, and
permission to run Tailscale Serve. Source builds need Go 1.26, CMake, a C
toolchain, pkg-config, OpenSSL and zlib development files, Bash, curl,
flock, Python 3 with Brotli, and rootless Podman. The first build downloads
Go modules, a digest-pinned Emscripten image and checksum-verified source
archives. Compilation of the browser payload runs without networking.
No root privileges or installation into the system FreeRDP paths are needed.

```sh
./run_web --build-only
./run_web --help
(cd client/Web/relay && go test -race ./... && go vet ./...)
```

Build outputs live in `build-web/`. The launcher normally checks a source
fingerprint and rebuilds changed assets. Use `--no-build` only to reuse an
existing browser and worker build. The relay itself is rebuilt with Go's
cache. Delete the ignored build tree when changing SDKs. The `--local`
test option accepts only a selected test display or test target and binds
HTTP to loopback. It is for the isolated [test harness](bench/README.md).

Measured cold assets with this build, in bytes

| Client | Raw | Gzip | Brotli |
| --- | ---: | ---: | ---: |
| Viewer including tile decoder | 355,169 | 128,378 | 109,676 |
| Full FreeRDP including page | 3,144,501 | 1,296,264 | 1,069,243 |

Sizes exclude the host worker, relay, HTTP headers and session traffic.
The build checks each Brotli payload against 2 MiB. See `build-web/build.log`
for per-file sizes. The full client's graphics and input code is shared
with the viewer where possible. Desktop Chromium, Firefox and Linux WebKit
were exercised against synthetic displays. An iPad LAN session using
the default viewer negotiated hardware HEVC and changed the physical
desktop from 2752×1792 to 2064×2480 and back. This confirms the display
path on one device. Browser-specific input and color accuracy are covered
by the [focused tests](bench/README.md#ipad-regressions).
