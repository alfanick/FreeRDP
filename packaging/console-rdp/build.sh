#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Run in the distribution of the package, from the top of the source tree.
set -euo pipefail
out=${1:-/tmp/console-build}
variant=${2:-baseline}
flags="-O2 -fstack-protector-strong -D_FORTIFY_SOURCE=2 -fno-omit-frame-pointer"
if [[ $variant == x86-64-v4 ]]; then
  flags+=" -march=x86-64-v4 -mprefer-vector-width=512"
elif [[ $variant != baseline ]]; then
  exit 2
fi
build="$out/$variant"
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
  -DCMAKE_INSTALL_PREFIX=/usr/lib/console-rdp -DCMAKE_EXPORT_COMPILE_COMMANDS=ON \
  -DCMAKE_C_FLAGS_RELEASE="$flags -DNDEBUG" -DCMAKE_CXX_FLAGS_RELEASE="$flags -DNDEBUG" \
  -DCMAKE_EXE_LINKER_FLAGS="-Wl,-z,relro,-z,now" -DCMAKE_SHARED_LINKER_FLAGS="-Wl,-z,relro,-z,now" \
  -DUSE_VERSION_FROM_GIT_TAG=OFF -DUSE_GIT_FOR_REVISION=OFF -DCMAKE_DISABLE_FIND_PACKAGE_PAM=ON \
  -DWITH_CLIENT_SDL=OFF -DWITH_SERVER=ON -DWITH_SHADOW=ON -DWITH_PLATFORM_SERVER=OFF \
  -DWITH_CLIENT=ON -DWITH_X11=ON -DWITH_FFMPEG=ON -DWITH_VIDEO_FFMPEG=ON \
  -DWITH_OPENH264=OFF -DWITH_FFMPEG_HWACCEL=ON -DWITH_DSP_FFMPEG=ON -DWITH_OPUS=ON \
  -DWITH_GFX_AZURE=ON -DWITH_GFX_AV1=ON -DWITH_AOM=ON \
  -DWITH_RDPEUDP=ON -DWITH_RDPEUDP_SERVER=ON -DWITH_OPENSSL=ON \
  -DWINPR_UTILS_IMAGE_PNG=ON -DWITH_PULSE=ON \
  -DWITH_PCSC=OFF -DWITH_CUPS=OFF -DWITH_ALSA=OFF -DWITH_WAYLAND=OFF -DWITH_MANPAGES=OFF \
  -DWITH_SAMPLE=OFF -DWITH_SERVER_INTERFACE=OFF -DWITH_KRB5=OFF -DWITH_URBDRC=OFF \
  -DCHANNEL_URBDRC=OFF -DCHANNEL_RDPECAM_CLIENT=OFF -DCHANNEL_RDPECAM_SERVER=ON \
  -DWITH_PROXY=OFF -DWITH_FUSE=OFF -DWITH_SWSCALE=ON -DBUILD_TESTING=ON \
  -DBUILD_TESTING_INTERNAL=ON -DWITH_LAME=OFF -DWITH_VERBOSE_WINPR_ASSERT=OFF
for feature in GFX_AZURE GFX_AV1 AOM RDPEUDP RDPEUDP_SERVER; do
  grep -q "^WITH_${feature}:BOOL=ON$" "$build/CMakeCache.txt" || {
    echo "Missing FreeRDP feature $feature" >&2; exit 1;
  }
done
grep -q -- '-DWITH_LIBAOM\b' "$build/compile_commands.json" || {
  echo "AV1 requested but libaom was not found" >&2; exit 1;
}
for bridge in TOUCH X11_CLIPBOARD X11_DRIVES MICROPHONE LOCATION CAMERA PIPEWIRE_CAMERA PULSE; do
  grep -q -- "-DWITH_SHADOW_$bridge\\b" "$build/compile_commands.json" || {
    echo "Missing Shadow bridge $bridge" >&2; exit 1;
  }
done
targets=(freerdp-shadow-cli)
if [[ $variant == baseline ]]; then
  targets+=(xfreerdp TestShadow TestCore TestFreeRDPCodec TestRdpsndServer)
fi
cmake --build "$build" --parallel "${BUILD_JOBS:-4}" --target "${targets[@]}"
if [[ $variant == baseline ]]; then
  tests='TestShadow.*|TestServerChannels|TestRdpUdp|TestClientStaticBridge|TestServerTunnel|TestUdpListener'
  tests+='|TestFreeRDPCodec.*|TestRdpsndServer.*'
  # The unshipped RD Gateway client test requires DTLS 1.0, unavailable
  # under Fedora's crypto policy. Keep server UDP tests on every distro.
  if [[ ! -f /etc/fedora-release ]]; then tests+='|TestRdgUdp'; fi
  ctest --test-dir "$build" --no-tests=error --output-on-failure -R "^($tests)$"
fi
