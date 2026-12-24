#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Usage: server/shadow/Portal/test/run.sh [FreeRDP-build-directory]
# Requires cc, pkg-config, wayland-scanner, wayland-protocols, libwayland
# client/server, libsystemd, libei, dbus-run-session, Python 3 and PyGObject (Gio).
# Without a build directory, winpr3 must be available through pkg-config.
set -euo pipefail
ulimit -c 0

tests=$(cd "$(dirname "$0")" && pwd)
src=$(cd "$tests/../../../.." && pwd)
tmp=$(mktemp -d)
trap 'rm -rf -- "$tmp"' EXIT
flags=(-std=gnu11 -D_GNU_SOURCE -Wall -Wextra -I"$tests/.." -I"$tmp" -I"$src/include")
if [[ $# == 1 ]]; then
    build=$(cd "$1" && pwd)
    flags+=(-I"$src/winpr/include" -I"$build/winpr/include" -I"$build/include" -I"$build")
    libs=(-L"$build/winpr/libwinpr" -Wl,-rpath,"$build/winpr/libwinpr" -lwinpr3)
else
    read -ra libs <<< "$(pkg-config --cflags --libs winpr3)"
fi
if [[ ${SANITIZE:-0} == 1 ]]; then
    flags+=(-fsanitize=address,undefined -fno-omit-frame-pointer)
fi

protocol=xdg-output-unstable-v1
xml=$(pkg-config --variable=pkgdatadir wayland-protocols)/unstable/xdg-output/$protocol.xml
cd "$tmp"
wayland-scanner client-header "$xml" "$protocol-client-protocol.h"
wayland-scanner server-header "$xml" "$protocol-server-protocol.h"
wayland-scanner private-code "$xml" protocol.c
${CC:-cc} "${flags[@]}" "$tests/MockDisplay.c" protocol.c \
    $(pkg-config --cflags --libs wayland-server) -o MockDisplay
${CC:-cc} "${flags[@]}" "$tests/TestPortalSession.c" "$tests/../portal_session.c" \
    protocol.c "${libs[@]}" $(pkg-config --cflags --libs libsystemd wayland-client) \
    -Wl,--no-as-needed $(pkg-config --libs libei-1.0) -Wl,--as-needed -ldl -o TestPortalSession

unset DISPLAY WAYLAND_SOCKET DBUS_SESSION_BUS_ADDRESS PYTHONOPTIMIZE
export XDG_RUNTIME_DIR="$tmp" WAYLAND_DISPLAY=wayland-mock0
dbus-run-session -- python3 "$tests/MockPortal.py"
