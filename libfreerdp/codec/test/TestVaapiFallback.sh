#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Linux. Shared WinPR build with WITH_FFMPEG_HWACCEL and FFmpeg development
# headers. No GPU required. Returns 77 if libx264 or h264_vaapi is missing.
set -eu
src=$(cd "$(dirname "$0")"/../../.. && pwd)
build=$(cd "${1:?usage: TestVaapiFallback.sh build_dir}" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags=$(pkg-config --cflags --libs libavcodec libavutil)
# shellcheck disable=SC2086
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Wno-deprecated-declarations \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I"$build/include" -I"$build/winpr/include" -I"$src/include" -I"$src/winpr/include" \
    "$src/libfreerdp/codec/test/TestVaapiFallback.c" -L"$build/winpr/libwinpr" -lwinpr3 \
    $flags -o "$tmp/check"
LD_LIBRARY_PATH="$build/winpr/libwinpr:${LD_LIBRARY_PATH-}" "$tmp/check"
