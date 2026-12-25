#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
set -eu
src=$(cd "$(dirname "$0")"/../../.. && pwd)
build=$(cd "${1:?usage: shadow_predictive_test.sh build_dir}" && pwd)
tmp=$(mktemp -d)
trap 'if [ -f "$tmp/check" ]; then unlink "$tmp/check"; fi; rmdir "$tmp"' EXIT
"${CC:-cc}" -std=gnu11 -O2 -Wall -Wextra -Werror -Wno-deprecated-declarations \
    -I"$build/include" -I"$build/winpr/include" -I"$src/include" -I"$src/winpr/include" \
    "$src/server/shadow/test/shadow_predictive_test.c" -lm -o "$tmp/check"
"$tmp/check"
