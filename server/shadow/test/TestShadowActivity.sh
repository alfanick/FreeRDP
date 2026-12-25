#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu
src=$(cd "$(dirname "$0")"/../../.. && pwd)
build=$(cd "${1:?usage: TestShadowActivity.sh build_dir}" && pwd)
tmp=$(mktemp)
trap 'unlink "$tmp"' EXIT
"${CC:-cc}" -std=gnu11 -Wall -Werror -Wno-deprecated-declarations \
    -ffunction-sections -fdata-sections -Wl,--gc-sections \
    -I"$build/include" -I"$build/winpr/include" -I"$src/include" -I"$src/winpr/include" \
    "$src/server/shadow/test/TestShadowActivity.c" "$src/server/shadow/shadow_telemetry.c" \
    "$src/server/shadow/shadow_predictive.c" -Wl,--wrap=clock_gettime -lm -o "$tmp"
"$tmp"
