# Native FreeRDP reference

Run this comparison from the repository root on Linux. It measures the same
synthetic desktop used for the browser tests. The client here is the native
X11 FreeRDP client from this branch. The server is the Shadow CLI with the
software H.264 encoder, predictive quality set to auto, and a 250 Mbit/s
ceiling. It negotiates AVC420 and reliable RDP-UDP. Text and scrolling can
still use Progressive drawing commands.

## Requirements

* Linux with unprivileged user and network namespaces, veth, and netem.
  The harness runs `unshare -Urn`, creates a second private network namespace
  with `unshare -n`, then moves one end of a veth pair into it with `ip`.
  It verifies isolation before configuring either link. Run as a regular user.
* `iproute2` with netem seed support, `ethtool`, `util-linux`, `Xvfb`, `xauth`,
  XKB data, DejaVu Sans Mono and Python 3 with NumPy, Pillow and python-xlib.
  On Debian derivatives the Python packages are `python3-numpy`,
  `python3-pil` and `python3-xlib`.
* A build of `freerdp-shadow-cli`, `xfreerdp` and `winpr-hash` with X11,
  FFmpeg, software H.264 encoding and decoding, and client and server UDP.
  Use the same build for the browser's Shadow server. The commands below
  use rootless Podman with Ubuntu 26.04 build dependencies. Run the binaries
  on a compatible host with the matching libraries and FFmpeg's libx264
  encoder available.

## Build once

The build uses the repository's X11 release configuration and compiles only
the three required executables. If they already exist, set `build` below to
the directory containing `client`, `server` and `winpr`.

```bash
set -euo pipefail
mkdir -p build-web/native
podman build -t localhost/rdp-native-bench -f - packaging/console-rdp <<'CONTAINER'
FROM docker.io/library/ubuntu:26.04
COPY dependencies /tmp/dependencies
RUN bash /tmp/dependencies
CONTAINER
sed -e '/^targets=(/,$d' \
    -e 's/-DBUILD_TESTING=ON/-DBUILD_TESTING=OFF/' \
    -e 's/-DBUILD_TESTING_INTERNAL=ON/-DBUILD_TESTING_INTERNAL=OFF/' \
    packaging/console-rdp/build.sh >build-web/native/configure
echo 'cmake --build "$build" --parallel 4 --target freerdp-shadow-cli xfreerdp winpr-hash' \
    >>build-web/native/configure
podman run --rm --network=none -v "$PWD:/src:ro" -v "$PWD/build-web/native:/work:rw" \
    -w /src localhost/rdp-native-bench bash /work/configure /work baseline x11
```

## Run three trials

Each invocation creates two authenticated 1280×720, 24-bit Xvfb displays,
a temporary account for the test server, and isolated network namespaces.
The environment points at temporary X11, D-Bus and audio locations. Test
input targets the synthetic focused window. Each image test starts with a
fresh connection. The script keeps results and diagnostic logs under
`build-web/native`. No configuration on the installed server is changed.

```bash
set -euo pipefail
out="$PWD/build-web/native"
build="$out/baseline"
export LD_LIBRARY_PATH="$(find "$build" -name '*.so.3' -printf '%h:' | sed 's/:$//')"
bench=(python3 -B server/shadow/test/TestShadowPredictive.py "$build"
       --size 1280x720 --depth 24 --codec avc420 --udp --kbps 250000
       --mode auto --keys 32 --seconds 6)
for trial in 1 2 3; do
    for link in lan 5g unstable; do
        stem="$out/$link-$trial"
        "${bench[@]}" --link "$link" --scenes mixed scroll video --samples "$stem-samples.csv" \
            >"$stem.csv" 2>"$stem.log"
        "${bench[@]}" --link "$link" --scenes image >"$stem-image.csv" 2>"$stem-image.log"
    done
done
```

### Link profiles

| Link | RTT | Down / up | Jitter per direction | Loss per direction |
| --- | ---: | ---: | ---: | ---: |
| LAN | 2 ms | 1000 / 1000 Mbit/s | 0 | 0 |
| 5G | 150 ms | 8 / 3 Mbit/s | 4 ms | 0.1% |
| Unstable, initial and recovered | 80 ms | 20 / 5 Mbit/s | 4 ms | 0.1% |
| Unstable, congested | 400 ms | 2 / 0.5 Mbit/s | 12 ms | 0.4% |

In the unstable profile, each measured scene transitions into congestion
at about 1.1 s and returns to the initial link at about 2.7 s. The image
refinement loop checks every 200 ms. Both directions use MTU 1280 and
netem seed 716 for profiles with jitter. The link is an emulator, so
actual cellular behavior and routing can differ.

### Reading the CSV

* **Mixed** reports XTEST key press to first visible glyph in the viewer,
  including the input trip, drawing, encoding, network and display.
  The test types 32 characters at 120 ms intervals while another text
  pane redraws at 12 Hz. Every glyph must arrive in order.
* **Scroll and video** generate 30 source frames per second for six seconds.
  Distinct frame IDs must match in the top and bottom marker strips.
  FPS and frame age exclude the first second. Frame age starts at the
  scheduled source time. Low FPS can coexist with low age if many frames
  are dropped. The harness checks the final frame and scrolled text.
* **Image** measures RGB PSNR on a seeded 512×384 texture at first arrival
  and six seconds later, with a separate indicator changing at 5 Hz.
  Higher PSNR indicates a closer pixel match.
* **CPU and network** cover the server process and both directions of
  the shaped veth link. CPU of 100% corresponds to one core. Decimal
  kbytes include headers and retransmission. Divide kbytes by seconds
  and multiply by 0.008 to get Mbit/s. The server CPU excludes the client,
  browser and any relay.
* **Codec** records the last update observed at the end of a scene.
  With `--codec avc420`, the harness checks AVC negotiation separately.
  With `--udp`, it also requires UDP graphics traffic.

The per-scene p50 and p95 columns use one local monotonic clock. To compare
three trials, report the median of each per-run statistic and retain the
individual CSVs so stalls and run-to-run variation remain visible.
