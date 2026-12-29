# Maintaining Console RDP

Console RDP 0.8.2 targets X11 and Wayland Shadow on [FreeRDP master at `6484471`](https://github.com/FreeRDP/FreeRDP/tree/6484471e5240988f2e3e29d040e5d2d0d60dee56)
(`3.35.1-dev0`). [UPSTREAM](../../packaging/console-rdp/UPSTREAM) pins the
exact revision and library version. [VERSION](../../packaging/console-rdp/VERSION)
identifies the product release. Builds disable tag-derived library versions.

## Reproduce a package

Run from the repository root on a Linux host with Docker. Use one checkout
per build or an empty dist directory. Only use the dependency and package
installation helpers inside disposable containers.

```sh
python3 -B packaging/console-rdp/test_setup.py
packaging/console-rdp/test_upgrade
python3 -B docs/console-rdp/test_site.py
WEB_CONTAINER_ENGINE=docker packaging/console-rdp/web/prepare
packaging/console-rdp/ci-native resolute
```

The build accepts `noble`, `resolute`, `trixie`, `fc44` `fc45`, `arch` and `omarchy`.
Use a native ARM64 or x86-64 host. Mint follows its Ubuntu base. The
x86-64 package contains a portable build and glibc-selected x86-64-v4
libraries. Do not pass host-native CPU flags to distribution builds.

A single DEB or RPM contains the tools, user services and two independent
runtime trees under `/usr/lib/console-rdp/{x11,portal}/`. Each tree includes a
private Shadow executable and six libraries with renamed SONAMEs. The X11
build disables the portal. The portal build disables X11 and the RDP client.
[backend-deps.py](../../packaging/console-rdp/backend-deps.py) combines
the two native linker reports into mandatory common libraries plus a choice of
one complete backend. DEB uses pairwise alternatives and RPM uses a grouped
rich dependency. The installer asks for the libraries of the running desktop.
CI tries both installation orders in clean containers and checks coexistence
with the distribution’s FreeRDP or Remmina. Check both the
package file list and runtime dependencies when adding a new library.
The release's CycloneDX files record the actual dynamic loader closure
and distribution source package versions. System codecs and GPU drivers
come from the host. Test with the distribution's own FFmpeg build.

[build-telemetry](../../packaging/console-rdp/build-telemetry) compiles the
Prometheus exporter once for the distribution baseline using json-c and
libsystemd. The exporter and its user unit ship with the common tools on
every platform. Keep the unit disabled on fresh installs. Check that
`rdpctl telemetry on 127.0.0.1:9339` works with an active desktop and
that `rdpctl telemetry off` closes the listener without interrupting RDP.
For metrics and scrape examples see [Observability](../../telemetry/observability.md).

For a local TLS and authentication check use an extracted package, Xvfb,
xauth, iproute2, util-linux and a FreeRDP 3 client. The test needs private
user and network namespaces and uses temporary credentials.

```sh
dpkg-deb -x dist/*.deb build/native-check
unshare -Urn python3 -B packaging/console-rdp/test_setup_native.py build/native-check/usr/lib/console-rdp
```

## Integration tests

For CPU contention, scheduling policy and audio continuity comparisons, see
[reproducing the scheduling benchmarks](cpu-scheduling.md#reproduce-the-comparison).

The baseline portal build runs the [isolated session tests](../../server/shadow/Portal/test/run.sh)
with a private D-Bus, mock portal and mock compositor. To repeat these tests,
pass the portal CMake build directory to that script. The same directory is
the argument for [portal input tests](../../server/shadow/test/TestPortalInput.sh)
and [VAAPI fallback tests](../../libfreerdp/codec/test/TestVaapiFallback.sh).
The input tests use libeis in the builder. Packaged clients never need libeis.
The fallback test skips when the distribution’s FFmpeg lacks libx264 or
h264_vaapi and otherwise runs without requiring a GPU. For release testing,
use real KDE Plasma and GNOME Wayland sessions as well. Verify the chosen
monitor and scale, keyboard and pointer, revocation, lock and unlock, restore
after restart and the older-portal prompt. Check clipboard and touch grants
separately. Test media and a disposable drive over an authenticated session.
Do not archive credentials or portal tokens with test reports.

The package build compiles a private test client. It does not replace a
distribution client. Build a second client with the movie camera backend
to test RDPECAM without opening a physical camera. Run the
[README build configuration](../../README.md#build-from-source-on-linux)
first, then enable the extra targets in the same scratch build directory.

```sh
cmake -S . -B build -DWITH_CLIENT=ON -DWITH_WINPR_TOOLS=ON \
  -DBUILD_TESTING=ON -DBUILD_TESTING_INTERNAL=ON \
  -DCHANNEL_RDPECAM_CLIENT=ON -DWITH_RDPECAM_MOVIE=ON \
  -DCMAKE_DISABLE_FIND_PACKAGE_V4L=ON -DWITH_V4L=OFF
cmake --build build --parallel --target freerdp-shadow-cli xfreerdp winpr-hash \
  TestCore TestShadow TestFreeRDPCodec TestRdpsndServer
ctest --test-dir build --no-tests=error --output-on-failure \
  -R '^(TestShadow.*|TestServerChannels|TestRdpUdp|TestClientStaticBridge|TestServerTunnel|TestUdpListener|TestFreeRDPCodec.*|TestRdpsndServer.*)$'
```

Keep `WITH_WINPR_TOOLS` enabled to exercise a real TLS tunnel in
`TestUdpListener`. The native package matrix also runs `TestRdgUdp` except
on Fedora, whose crypto policy excludes the RD Gateway client test’s
DTLS 1.0 fallback. All distributions run the server UDP tests. For a
TCP-only build, set both `WITH_RDPEUDP` and `WITH_RDPEUDP_SERVER` to
`OFF` and verify that Shadow starts without a UDP listener.

The following scripts use disposable displays, network namespaces and
test credentials. They require a Linux host with unprivileged user
namespaces, Xvfb, xauth, iproute2, Python Xlib, NumPy and Pillow. Install
nftables for blocked UDP and FUSE 3 for the drive fixture. Media tests
also need private PulseAudio and PipeWire daemons, WirePlumber, GStreamer
with pipewiresrc and FFmpeg with x264. Each script lists its requirements.
Run hardware checks only on a host with a compatible VAAPI render node.

```sh
tests=server/shadow/test
python3 "$tests/TestShadowPerformance.py" build --transport udp --drives rw --telemetry
python3 "$tests/TestShadowPerformance.py" build --transport udp --network ipv6
python3 "$tests/TestShadowPerformance.py" build --transport blocked
python3 "$tests/TestShadowPerformance.py" build --codec progressive --prefer auto
python3 "$tests/TestShadowPerformance.py" build --codec hevc --vaapi
python3 "$tests/TestShadowPerformance.py" build --codec av1
python3 "$tests/TestShadowPerformance.py" build --codec auto
python3 "$tests/TestShadowCamera.py" build --front-hd --vaapi
python3 "$tests/TestShadowMicrophone.py" build
for transport in tcp udp; do
  python3 "$tests/TestShadowSpeaker.py" build --transport "$transport"
done
```

Verify the reported wire codec, active encoder and fallback reason.
During motion, `udp_gfx` should increase on UDP and remain zero on blocked
UDP. Check ingress and egress on the selected interface. The microphone
and camera tests verify start, idle, reopen and teardown with a private
tone and movie. Use `--codec opus`, `--codec aac` and `--codec pcm` for
individual microphone and speaker formats. Log the tested client,
FFmpeg build and GPU before attributing a result to a particular device.

### Upgrade checks

Exercise a 0.1.0 upgrade on a disposable graphical desktop. Verify that
active packaged units restart for all logged-in users, stopped units stay
stopped, and a fresh install requires setup. Check that clients reconnect
with the same password and certificate, old configurations default to
`off`, and no user preferences were rewritten. APT’s
[postinst](../../packaging/console-rdp/postinst) skips same-version
reinstalls and respects local service policy. Fedora’s systemd RPM macro
can also restart active units after a same-version reinstall.
`packaging/console-rdp/test_upgrade` checks the Debian hook against
simulated user managers. The native packages also need an upgrade test
with a running desktop to validate the distribution’s systemd behavior.

Run `python3 -B packaging/console-rdp/test_drive_restart.py` as a regular
user with FUSE 3 and unprivileged user namespaces enabled. This reproduces
a disconnected mount with an open directory handle in a private namespace.

The drive test with `--telemetry` reconnects to the same Shadow process.
After each disconnect, check that the mount, its shortcut and the service's
`fusermount3` helper are gone. Libfuse's `auto_unmount` keeps a helper and
socket until the server exits, even when a connection unmounts cleanly.
The user service uses its stop hook to recover disconnected mounts after
a crash. Test with the drive shortcut both enabled and disabled.

Also test a 0.2.0 upgrade with an idle redirected drive. After the
service restarts, reconnect with storage enabled and open `~/RDP-Drives`
again. Verify that it reaches the new session even if the old FUSE mount
returned `ENOTCONN`. Check that a live mount and unrelated user paths
remain untouched.

## Desktop and rolling release checks

The [build workflow](../../.github/workflows/console-rdp.yml) requires both pacman lanes, the [Arch and Omarchy VM tests](../../.github/workflows/console-rdp-vm.yml) and [Nix package and desktop tests](../../.github/workflows/console-rdp-nix.yml) before signing. Run the same [Nix tests](../../nix/README.md) with the pinned flake. Arch and Omarchy use a separate package per backend with an exact dependency on the core version. The isolated media tests use synthetic sources.

Run [arch-install](../../packaging/console-rdp/vm/arch-install) or [omarchy-install](../../packaging/console-rdp/vm/omarchy-install) with a directory containing that lane’s three pacman artifacts. Use [pi-install](../../packaging/console-rdp/vm/pi-install) with a Trixie ARM64 DEB for the emulated Raspberry Pi OS desktop. Give each test a fresh absolute `VM_DIR` with mode 0700 and a unique loopback `VM_PORT` and following port. These tests operate only on new guest disks. The software-only Arch and NixOS Hyprland guests use a local XDPH picker for their only output. Omarchy uses the stock ISO and picker. Shut down guests after a local run and discard their private test credentials with the VM directory.

The [daily rolling check](../../.github/workflows/console-rdp-rolling.yml) verifies immutable release assets against the pinned key and probes package compatibility. A library mismatch rebuilds both lanes at the same signed source revision with an incremented pacman pkgrel. Both VM checks, test signing and upstream security review must pass before publishing a separate signed packaging revision. The product version and Nix inputs stay fixed.

For the local Pi check, start with an empty private VM directory. The harness tests the stock labwc session, crashes and restores the guest’s screen locker, and unlocks through the guest’s virtual keyboard. It then selects Openbox inside the VM, verifies cursor position and RDP interaction, reboots and repeats the client checks. Keep the monitor socket, logs and test credentials private. Record the desktop and image version in the [Pi guide](raspberry-pi.md) when retesting.

## Review upstream and licensing

The [review ledger](../../packaging/console-rdp/reviewed.tsv) covers the
published upstream advisories tracked since the original 3.33.1 baseline.
It records the advisory ID, last update, published fixed versions and
review decision. Run
`packaging/console-rdp/review` with an authenticated GitHub CLI. New or
revised advisories block publication. Review affected components in this
fork, apply relevant fixes, exercise the affected paths and document
the decision before updating the timestamp in the ledger. Do not
automatically accept new entries. A master snapshot can contain fixes
ahead of a release. Verify the affected code at the pinned revision
before retiring a backport.

For each upstream refresh, update `UPSTREAM` and the package notice,
check the pinned commit is an ancestor of the release, and review the
X11, portal, codec, channel and transport changes together. Preserve upstream’s
reliable tunnel and Soft-Sync state machines. Check the fork’s interface
binding, peer address check, channel allowlist, retry window and counters
against both initial and late channel opens. Update the comparison and
test results for that revision.

Include modification notices on changed upstream files. Retain the
[distribution notices](../../packaging/console-rdp/NOTICE), third-party
licenses and the website's font and artwork credits. Review new links and
vendored code before distributing them. The signed source archive includes
the fork, recipes and scripts used for that exact tag. For the corresponding
system library sources use the source names and versions in the inventory
with the distribution's source archive, for example `apt-get source ffmpeg`
with deb-src enabled or `dnf download --srpm ffmpeg-free`. Source archives
are available from [Debian](https://sources.debian.org/src/ffmpeg/),
[Ubuntu](https://launchpad.net/ubuntu/+source/ffmpeg) and
[Fedora](https://packages.fedoraproject.org/pkgs/ffmpeg/ffmpeg-free/).
Keep the required sources available for the lifetime of the release.

## Muffin layout regression tests

The release workflow compiles and runs `TestShadowX11Layout` without a display. Before publishing changes to X11 placement, also run the real window manager in an isolated namespace on a host with Muffin, bubblewrap, Xorg, its dummy video driver, X11 and RandR development headers, a C compiler, xauth, xrandr, dbus-run-session and Python Xlib.

```sh
python3 -B server/shadow/X11/test/test_muffin.py
```

Pass `--dummy /path/to/dummy_drv.so` to use an extracted driver. The test creates a private X server and session bus, resizes two simulated displays and inspects window-manager messages and final frames. No active desktop session is required.

## Release

GitHub Actions runs on pull requests, pushes to x11-console, manual dispatch
and a weekly schedule. The original upstream-only workflows are retained
under ci/upstream-workflows. Keep default token permissions read-only.
Restrict the signing and github-pages environments to x11-console, review
changes to that branch and leave immutable releases enabled. Do not run
untrusted build scripts with signing secrets.

1. Bump packaging/console-rdp/VERSION and the versions pinned by setup.sh and share.sh.
   Add notes in docs/console-rdp/releases/console-rdp-vX.Y.Z.md. Lead with the user impact,
   changes to defaults, required migrations and how to verify the upgrade.
   Prepend the version, UTC release date and concise changes to
   `packaging/console-rdp/history.json`. Include a `migration` array for required actions.
   Use `packaging/console-rdp/catalog.json` for descriptions, contacts, links and
   license expressions. Check the [package outputs](packages.md) with
   `python3 -B packaging/console-rdp/test_metadata.py`,
   `python3 -B docs/console-rdp/man/test_man.py` and
   `python3 -B packaging/console-rdp/completions/test_completions.py`. Update
   installer documentation for any platform changes. Check the assembled
   source from a committed checkout with
   `packaging/console-rdp/archive /tmp/console-rdp-source.tar.gz`.
   Run `python3 -B docs/console-rdp/test_site.py`. With Playwright installed,
   run `node docs/console-rdp/test_browser.cjs` and
   `BROWSER=webkit node docs/console-rdp/test_browser.cjs` for the layout,
   installer copy button and preview dialog.
2. A version increase on x11-console starts publication after all native
   jobs and the disposable-key signing rehearsal pass. For initial
   publication dispatch **Console RDP → publish** on x11-console.
3. The signing job creates the signed tag, packages, manifest and
   provenance, then publishes a completed draft. The repository job
   verifies release assets, signs both repository formats and deploys
   the website, bootstrap, public key and package repositories together.
4. Verify the [public installer](repositories.md) and both repositories.
   A failed draft can be resumed on the same revision. Use **rebuild**
   to recreate Pages from published releases. Never replace published
   binaries. Increment the version to ship corrections. The six most
   recent versions stay in the repositories. Older packages and source
   remain on GitHub Releases.

## Signing

The public primary fingerprint is
`F74988044310FCCBF47A968253D3BEA044B61822`. Keep the certification key,
recovery material and revocation certificate outside GitHub. The signing
environment holds only the passphrase-protected signing subkey export in
GPG_PRIVATE_KEY, GPG_PASSPHRASE and a public GPG_FINGERPRINT variable.
Renew the signing subkey before expiry and keep old public subkeys for
verification. A different primary requires an explicit pin and installed
keyring transition. Suspend publication and investigate any failed
signature check or suspected compromise before resuming.
