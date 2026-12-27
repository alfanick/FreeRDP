# What a temporary share downloads

A one-off test on 27 December 2026 measured downloads and startup on x86-64
Linux. A desktop with multimedia libraries already present used **7.43–7.90 MB**
with the published 0.7.1 launcher. The 0.7.2 packaging changes save another
**1.07–1.11 MB** on the Ubuntu 26.04 binaries we repacked. Missing FFmpeg
libraries and uncached distribution indexes can dominate the total.

## Repeat launches

On Linux Mint 27 x86-64 we piped the candidate launcher to Bash with
`--check`, a temporary X11 display and a simulated Tailscale CLI. The
launcher downloaded the signed Ubuntu 26.04 v4 components from the real
0.7.2 release. These four consecutive checks used one fresh temporary
directory. Each row is one observation. Times include verification and
extraction and exclude retrieving the script, starting a share and
painting the first frame.

| Check | HTTP downloads | Response bytes | Time |
|---|---:|---:|---:|
| Default, empty cache | 5 | 6,402,069 | 8.86 s |
| Default, repeat | 0 | 0 | 0.49 s |
| Switch to UDP | 1 | 1,319,044 | 4.32 s |
| UDP, repeat | 0 | 0 | 0.56 s |

The first check fetched the release key, manifest, signature, web archive
and X11 backend. Switching to UDP added only the full browser client.
The test used the desktop's existing system libraries. It did not measure
DEB or RPM downloads.

## Desktop results

The first command in each disposable rootless Podman guest was run by a
regular desktop user without either Console RDP package installed.

```sh
curl -fsSL https://alfanick.github.io/FreeRDP/share.sh | bash
```

| Guest | Extra files after web + server | Published MB | Published time | Parallel launcher |
|---|---|---:|---:|---:|
| Ubuntu 24.04.5 Xfce | uriparser, JSON-C, 2 DEBs | 7.70 | 10.33 s | 10.12 s |
| Ubuntu 26.04.1 Xfce | uriparser, 2 DEBs | 7.90 | 9.76 s | 6.76 s |
| Debian 13.8 with media | uriparser, JSON-C | 7.43 | ~8 s | ~5 s |
| Fedora 44 with media | uriparser | 7.58 | 9.91 s | 5.03 s |
| Fedora 45 with media | uriparser | 7.58 | 8.56 s | 5.31 s |
| Arch Linux, December image with media | uriparser | 7.61 | 7.81 s | 4.52 s |
| Ubuntu 26.04.1 KWin Wayland, preflight only | uriparser, 2 DEBs | 7.92 | 9.14 s | 6.97 s |

Times run to the first four-word URL on X11. For Wayland we appended
`-s -- --check` to Bash and timed successful output detection in a virtual
KWin session. The probe found `Virtual-0`. It did not request a capture
grant or test remote input. The two Ubuntu DEBs were FUSE and PipeWire,
335,322 bytes combined on 24.04 and 392,746 bytes on 26.04.

The parallel column uses a local copy of the revised script piped into Bash
against **the same signed 0.7.1 assets**, isolating the launcher change.
It excludes the initial script fetch (0.12–0.13 seconds on Ubuntu). Each
column is a single observation. CDN and mirror speed varied, including a
5.35-second web asset transfer on the second Ubuntu 24.04 run. Two Fedora
requests returned a transient 404 before successful retries. Measurements
are for the successful runs. MB means 1,000,000 response-body bytes, including
the public script, signature metadata, selected bundles and temporary packages.
Headers, transport overhead, mirror lists and preparing the desktops are excluded.

## Where the savings come from

The script verifies the signed manifest first. It can fetch up to three
components together and checks every selected checksum before extracting
the batch. The default viewer skips the full browser RDP module. A matching
installed server saves the backend transfer. A matching installed pair
skips all component downloads.

X11 and Wayland use different servers. The latter includes the dynamic
desktop helpers. Only the selected server and the native web worker are
checked for unresolved libraries. Either may still need shared media or
display libraries through distribution dependencies.

We repacked verified Ubuntu 26.04 release binaries using the new XZ filter
and separate x86-64-v4 builds. The figures below include the web client and
selected server only, with no distribution packages or metadata.

| Selected components | Original bytes | New baseline bytes | New v4 bytes |
|---|---:|---:|---:|
| Web only | 4,972,100 | 4,752,320 | 4,752,320 |
| Web + X11 | 7,448,028 | 6,333,920 | 6,379,308 |
| Web + Wayland | 7,465,696 | 6,351,296 | 6,386,368 |

The script chooses v4 only when the signed component exists and glibc
reports support. Other x86-64 systems use the baseline. ARM64 keeps a single
build. Native packages still include their normal CPU variants.
Locally signed test bundles selected just `x11-v4` or `portal-v4` as expected.
The X11 launcher also worked with only `gpgv` available for verification.
These are pre-release measurements. Actual release binaries can vary slightly.

## What happens on a lean system

On bare X11 images the public 0.7.1 script hit compatibility issues. We
retested using the revised resolver with verified release binaries and
real distribution packages. Debian used local helpers after verification.
Fedora used a test-signed repack over loopback HTTPS. These runs still
include the original dual-CPU archives. The totals below use the same
decimal units and exclude the local Debian script.

| Guest | 0.7.1 stopped at | Candidate | Temporary packages | Index MB | Total MB |
|---|---|---:|---:|---:|---:|
| Debian 13, bare Xvfb | Debian archive keyring alias | ~30 s | 71 DEBs, 45.40 MB | 0 | 55.68 |
| Fedora 44, thin Xfce | VA dispatcher | 24.75 s | 91 RPMs, 54.98 MB | 0 | 62.55 |
| Fedora 45, thin Xfce | Fedora release key location | 30.04 s | 88 RPMs, 55.94 MB | 43.95 | 107.46 |
| Arch, bare Xvfb | missing desktop and media libraries | stopped before extras | 0 | 0 | 7.55 |

- Debian now accepts the distribution's `.pgp` keyring path. APT checks
  signed indexes, queries each group of missing libraries together and
  transfers up to three packages at once. The first 13 packages took
  4.97 s versus 15.62 s serially for exactly 19,050,512 bytes. ICU,
  Codec2 and libavcodec alone accounted for about 23.7 MB overall.
- Fedora checks both distribution locations for the release key, runs DNF
  once per group and verifies each RPM before extracting libraries. The
  cold-cache run required one explicit approval for temporary indexes.
  The warm-cache guest reused local metadata. FFmpeg brought in speech
  codecs and Samba dependencies. Flite and LPCNet together added about
  20.8 MB. Both distributions can now supply specific userspace loaders
  while GPU drivers remain on the host.
- Arch has no automatic pacman fallback. The launcher reports missing host
  libraries before fetching optional bundles, saving 3,386,612 bytes in
  the bare preflight. Installing the media prerequisites in the test image
  added 115 packages including transitive dependencies (85.04 MB).

## Test boundaries and reproduction

Use the official Ubuntu, Debian, Fedora and Arch container images with an
unprivileged user, private runtime directory, working curl and certificates,
signature verification tools and Python 3. We used Xvfb and these fixtures.

- Ubuntu used Xfce, xfwm4, Parole and a session bus without recommended
  packages. We added KWin Wayland and Mesa for the virtual output check.
- Debian started with Xvfb, then a separate profile added the FFmpeg codec
  and scaling libraries, ICU, PulseAudio, PipeWire, FUSE and X11 extensions.
- Fedora used Xfce session tools, Thunar and PipeWire. The second profile
  added `ffmpeg-free` and `fuse3` with weak dependencies disabled.
- Arch used the 20261220 base image. The media profile added `ffmpeg`,
  `fuse3`, `libpipewire`, `libpulse`, `libxtst`, `libxinerama` and `libxdamage`.

The [Serve fixture](../../../packaging/console-rdp/web/mock_tailscale.py)
provided identity and loopback-only TLS forwarding. No real desktop was
published. We logged curl body sizes and time to readiness, counted temporary
DEBs or RPMs and tested the HTTPS page. Arch also received a 960×640 desktop
frame over authenticated WSS. The [signed bundle test](../../../packaging/console-rdp/web/test_share.py)
covered Chromium rendering, private and public proxy modes, tampering, CPU
selection, cache reuse and cleanup. Package inventories were unchanged after
the launcher exited. These tests do not measure real tailnet or Funnel
routing, tablet behavior, ARM64 startup or a full Wayland login.
