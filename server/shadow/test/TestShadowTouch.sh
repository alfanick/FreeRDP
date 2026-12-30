#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Linux. Supply a FreeRDP shared build with CHANNEL_RDPEI_SERVER enabled.
set -eu
src=$(cd "$(dirname "$0")"/../../.. && pwd)
build=$(cd "${1:?usage: TestShadowTouch.sh build_dir}" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
"${CC:-cc}" -std=gnu11 -Wall -Wextra -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I"$build/include" -I"$build/winpr/include" -I"$src/include" -I"$src/winpr/include" \
    "$src/server/shadow/test/TestShadowTouch.c" "$src/server/shadow/shadow_pen.c" \
    -L"$build/server/common" -lfreerdp-server3 \
    -L"$build/libfreerdp" -lfreerdp3 -L"$build/winpr/libwinpr" -lwinpr3 -o "$tmp/check"
if nm -u "$tmp/check" | grep -E ' (open|open64|ioctl|access|write)(@|$)'; then
    echo "Unexpected device access symbol in fake sink test" >&2
    exit 1
fi
LD_LIBRARY_PATH="$build/libfreerdp:$build/winpr/libwinpr:$build/server/common:${LD_LIBRARY_PATH-}" \
    "$tmp/check"
