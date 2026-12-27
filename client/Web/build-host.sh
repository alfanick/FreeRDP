#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
cd "$(dirname "$0")/../.."
source client/Web/profile.sh
out=${WEB_NATIVE_DIR:-$PWD/build-web}
cmake -S . -B "$out/host" -DCMAKE_BUILD_TYPE=Release \
    -DUSE_VERSION_FROM_GIT_TAG=OFF -DUSE_GIT_FOR_REVISION=OFF \
    -DCMAKE_EXE_LINKER_FLAGS="-Wl,-z,relro,-z,now" \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DWITH_WEB_NATIVE=ON \
    -DWITHOUT_WINPR_3x_DEPRECATED=ON -DWITHOUT_FREERDP_3x_DEPRECATED=ON \
    -DWITH_JSON_DISABLED=ON -DWITH_UNICODE_BUILTIN=ON -DUSE_UNWIND=OFF \
    -DCMAKE_DISABLE_FIND_PACKAGE_PAM=ON -DWITH_GFX_AZURE=ON -DWITH_RDPEUDP=OFF \
    -DWITH_INTERNAL_MD4=ON -DWITH_INTERNAL_RC4=ON "${options[@]}"
cmake --build "$out/host" --parallel "${JOBS:-10}" --target web-native
install -s -m755 "$out/host/client/Web/native/web-native" "$out/web-native"
