#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Linux. Supply a FreeRDP shared build with CHANNEL_DISP_SERVER enabled.
set -eu
src=$(cd "$(dirname "$0")"/../../.. && pwd)
build=$(cd "${1:?usage: TestShadowDisplayControl.sh build_dir}" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${CC:-cc}" -std=gnu11 -Wall -Wno-deprecated-declarations \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I"$build/include" -I"$build/winpr/include" -I"$src/include" -I"$src/winpr/include" \
    "$src/server/shadow/test/TestShadowDisplayControl.c" \
    -L"$build/libfreerdp" -lfreerdp3 -L"$build/winpr/libwinpr" -lwinpr3 -o "$tmp/check"
LD_LIBRARY_PATH="$build/libfreerdp:$build/winpr/libwinpr:${LD_LIBRARY_PATH-}" "$tmp/check"
