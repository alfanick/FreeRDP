#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
set -euo pipefail
cd "$(dirname "$0")/../.."
source client/Web/profile.sh
cmake -S . -B build-web/host -DCMAKE_BUILD_TYPE=Release \
    -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF -DWITH_WEB_NATIVE=ON \
    -DWITHOUT_WINPR_3x_DEPRECATED=ON -DWITHOUT_FREERDP_3x_DEPRECATED=ON \
    -DWITH_JSON_DISABLED=ON -DWITH_UNICODE_BUILTIN=ON -DUSE_UNWIND=OFF \
    -DCMAKE_DISABLE_FIND_PACKAGE_PAM=ON -DWITH_GFX_AZURE=ON -DWITH_RDPEUDP=OFF \
    -DWITH_INTERNAL_MD4=ON -DWITH_INTERNAL_RC4=ON "${options[@]}"
cmake --build build-web/host --parallel "${JOBS:-10}" --target web-native
install -s -m755 build-web/host/client/Web/native/web-native build-web/web-native
