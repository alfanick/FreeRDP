#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Same two stages as build.sh. No network inside the SDK container.
set -euo pipefail
cd "$(dirname "$0")/../.."
out=${WEB_OPUS_DIR:-$PWD/build-web/opus}
mkdir -p "$out"
archive=opus-1.6.1.tar.gz
digest=6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1
if [[ ${1:-} == --fetch && ! -f "$out/$archive" ]]; then
    curl -fLsS --retry 3 "https://downloads.xiph.org/releases/opus/$archive" -o "$out/$archive.tmp"
    mv "$out/$archive.tmp" "$out/$archive"
fi
echo "$digest  $out/$archive" | sha256sum --check
if [[ ${1:-} == --fetch ]]; then exit 0; fi
[[ ${1:-} == --inside ]] || { echo 'Use --fetch or --inside' >&2; exit 2; }

if [[ ! -f "$out/$digest" ]]; then
    mkdir -p "$out/src"
    tar xf "$out/$archive" --no-same-owner --strip-components=1 -C "$out/src"
    emcmake cmake -S "$out/src" -B "$out/build" -DCMAKE_BUILD_TYPE=MinSizeRel \
        -DCMAKE_C_FLAGS_MINSIZEREL="-Oz -DNDEBUG -flto" -DOPUS_DISABLE_INTRINSICS=ON \
        -DOPUS_BUILD_TESTING=OFF -DOPUS_BUILD_PROGRAMS=OFF -DOPUS_STACK_PROTECTOR=OFF
    cmake --build "$out/build" --target opus -j "${JOBS:-8}"
    cp "$out/src/COPYING" "$out/opus-LICENSE.txt"
    touch "$out/$digest"
fi
emcc -Oz -flto -I"$out/src/include" client/Web/opus.c "$out/build/libopus.a" \
    --no-entry -sFILESYSTEM=0 -sMALLOC=emmalloc -sINITIAL_MEMORY=4194304 -sSTACK_SIZE=1048576 \
    -o "$out/opus.wasm"
