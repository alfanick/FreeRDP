#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# No network, desktop, devices or audio daemon required.
set -eu
src=$(cd "$(dirname "$0")"/../../.. && pwd)
build=$(cd "${1:?usage: TestShadowMediaPressure.sh build_dir}" && pwd)
tmp=$(mktemp)
trap 'rm -f "$tmp"' EXIT
"${CC:-cc}" -std=gnu11 -Wall -Werror -Wno-deprecated-declarations \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I"$build/include" -I"$build/winpr/include" -I"$src/include" -I"$src/winpr/include" \
    "$src/server/shadow/test/TestShadowMediaPressure.c" \
    -L"$build/winpr/libwinpr" -lwinpr3 -o "$tmp"
LD_LIBRARY_PATH="$build/winpr/libwinpr:${LD_LIBRARY_PATH-}" "$tmp"
