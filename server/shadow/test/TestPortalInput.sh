#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Linux. Requires a shared WinPR build and the libeis development package.
set -eu
src=$(cd "$(dirname "$0")"/../../.. && pwd)
build=$(cd "${1:?usage: TestPortalInput.sh build_dir}" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags=$(pkg-config --cflags --libs libei-1.0 libeis-1.0 xkbcommon libsystemd wayland-client)
for protocol in virtual-keyboard-unstable-v1 wlr-virtual-pointer-unstable-v1; do
    xml="$src/server/shadow/Portal/protocols/$protocol.xml"
    wayland-scanner client-header "$xml" "$tmp/$protocol-client-protocol.h"
    wayland-scanner private-code "$xml" "$tmp/$protocol.c"
done
# shellcheck disable=SC2086
"${CC:-cc}" -std=gnu11 -D_GNU_SOURCE -Wall -Wextra -Wno-deprecated-declarations -I"$tmp" "$tmp"/*.c \
    -I"$build/include" -I"$build/winpr/include" -I"$src/include" -I"$src/winpr/include" \
    "$src/server/shadow/test/TestPortalInput.c" -L"$build/winpr/libwinpr" -lwinpr3 -pthread -ldl \
    $flags -o "$tmp/check"
LD_LIBRARY_PATH="$build/winpr/libwinpr:${LD_LIBRARY_PATH-}" "$tmp/check"
