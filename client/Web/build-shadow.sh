#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Build the web demo's private X11 server. Keep FreeRDP and WinPR in the
# executable so it cannot load a different release from the host.
set -euo pipefail
cd "$(dirname "$0")/../.."
build=build-web/shadow
if [[ ${1:-} != --inside ]]; then
    mkdir -p "$build"
    image=${WEB_SHADOW_IMAGE:-localhost/rdp-web-shadow:26.04}
    if [[ -z ${WEB_SHADOW_IMAGE:-} ]]; then
        podman build --layers -t "$image" -f - packaging/console-rdp <<'CONTAINER'
FROM docker.io/library/ubuntu:26.04
COPY dependencies /tmp/dependencies
RUN bash /tmp/dependencies
CONTAINER
    fi
    podman run --rm --network=none --pull=never -w /src \
        -v "$PWD:/src:ro" -v "$PWD/$build:/src/$build:rw" \
        -e JOBS="${JOBS:-10}" "$image" bash client/Web/build-shadow.sh --inside
    # A successful /buildconfig returns COMMAND_LINE_STATUS_PRINT_BUILDCONFIG
    # (-2004, or 44 on Unix). Check the host loader and the actual binary.
    config=$(env -i "$build/server/shadow/cli/freerdp-shadow-cli" /buildconfig || [[ $? == 44 ]])
    for feature in SHADOW_X11 VIDEO_FFMPEG FFMPEG_HWACCEL GFX_H264 GFX_AZURE GFX_AV1 AOM RDPEUDP RDPEUDP_SERVER; do
        [[ " $config " == *" WITH_$feature=ON "* ]] || {
            echo "Missing Shadow feature $feature" >&2
            exit 1
        }
    done
    exit
fi

# Match packaging/console-rdp/build.sh's X11 codec, channel and UDP options.
cmake -S . -B "$build" -G Ninja -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DBUILD_TESTING_INTERNAL=OFF \
    -DCMAKE_C_FLAGS_RELEASE="-O2 -march=native -fstack-protector-strong -D_FORTIFY_SOURCE=2 -DNDEBUG" \
    -DCMAKE_EXE_LINKER_FLAGS="-Wl,-z,relro,-z,now" -DCMAKE_DISABLE_FIND_PACKAGE_PAM=ON \
    -DUSE_VERSION_FROM_GIT_TAG=OFF -DUSE_GIT_FOR_REVISION=OFF \
    -DWITH_SERVER=ON -DWITH_SHADOW=ON -DWITH_SHADOW_X11=ON -DWITH_SHADOW_PORTAL=OFF \
    -DWITH_X11=ON -DWITH_PLATFORM_SERVER=OFF -DWITH_SERVER_INTERFACE=OFF -DWITH_CLIENT_SDL=OFF \
    -DWITH_FFMPEG=ON -DWITH_VIDEO_FFMPEG=ON -DWITH_FFMPEG_HWACCEL=ON -DWITH_SWSCALE=ON \
    -DWITH_OPENH264=OFF -DWITH_DSP_FFMPEG=ON -DWITH_OPUS=ON -DWITH_PULSE=ON \
    -DWITH_GFX_AZURE=ON -DWITH_GFX_AV1=ON -DWITH_AOM=ON -DWINPR_UTILS_IMAGE_PNG=ON \
    -DWITH_RDPEUDP=ON -DWITH_RDPEUDP_SERVER=ON -DWITH_OPENSSL=ON \
    -DCHANNEL_URBDRC=OFF -DCHANNEL_RDPECAM_CLIENT=OFF -DCHANNEL_RDPECAM_SERVER=ON \
    -DWITH_PCSC=OFF -DWITH_CUPS=OFF -DWITH_ALSA=OFF -DWITH_WAYLAND=OFF -DWITH_MANPAGES=OFF \
    -DWITH_SAMPLE=OFF -DWITH_KRB5=OFF -DWITH_PROXY=OFF -DWITH_FUSE=OFF -DWITH_LAME=OFF
grep -q -- '-DWITH_LIBAOM\b' "$build/build.ninja" || {
    echo "AV1 requested but libaom was not found" >&2
    exit 1
}
# The isolated worker test uses the matching winpr-hash for disposable logins.
cmake --build "$build" --parallel "$JOBS" --target freerdp-shadow-cli winpr-hash
