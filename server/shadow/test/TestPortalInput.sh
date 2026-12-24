#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Linux. Requires a shared WinPR build and the libeis development package.
set -eu
src=$(cd "$(dirname "$0")"/../../.. && pwd)
build=$(cd "${1:?usage: TestPortalInput.sh build_dir}" && pwd)
tmp=$(mktemp -d)
trap 'rm -rf "$tmp"' EXIT
flags=$(pkg-config --cflags --libs libei-1.0 libeis-1.0 xkbcommon libsystemd)
# shellcheck disable=SC2086
"${CC:-cc}" -std=gnu11 -Wall -Wextra -Wno-deprecated-declarations \
    -I"$build/include" -I"$build/winpr/include" -I"$src/include" -I"$src/winpr/include" \
    "$src/server/shadow/test/TestPortalInput.c" -L"$build/winpr/libwinpr" -lwinpr3 -pthread -ldl \
    $flags -o "$tmp/check"
LD_LIBRARY_PATH="$build/winpr/libwinpr:${LD_LIBRARY_PATH-}" "$tmp/check"
