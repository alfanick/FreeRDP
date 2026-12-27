#!/usr/bin/env bash
# Only the ignored build tree is writable in this unprivileged container.
set -euo pipefail
cd "$(dirname "$0")/../.."
mkdir -p build-web/dist
if [[ ${1:-} != --inside ]]; then
    fetch() {
        local file=build-web/${1##*/}
        if [[ ! -f $file ]]; then
            curl -fLsS --retry 3 "$1" -o "$file.tmp"
            mv "$file.tmp" "$file"
        fi
        echo "$2  $file" | sha256sum --check
    }
    fetch https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz \
        809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03
    fetch https://codeload.github.com/madler/zlib/tar.gz/refs/tags/v1.3.2 \
        b99a0b86c0ba9360ec7e78c4f1e43b1cbdf1e6936c8fa0f6835c0cd694a495a1
    podman run --rm --network=none -v "$PWD:/src:ro" -v "$PWD/build-web:/src/build-web:rw" \
        -w /src -e JOBS="${JOBS:-12}" docker.io/emscripten/emsdk@sha256:52549e68ad6dd0f3509ff378bc1a5d317d40030c8991919cada0dad95d85e00c \
        bash client/Web/build.sh --inside
    cp client/Web/static/* build-web/dist/
    python3 client/Web/size.py build-web/dist
    exit
fi
base="$PWD/build-web"
prefix="$base/deps"
export CFLAGS="-pthread -Oz -flto -ffunction-sections -fdata-sections"
export CXXFLAGS="$CFLAGS"
export LDFLAGS="-pthread -flto"
if [[ ! -e $prefix/lib/libssl.a ]]; then
    (
        mkdir -p "$base/openssl"
        cd "$base/openssl"
        tar xf ../openssl-3.5.10.tar.gz --strip-components=1
        CC=emcc AR=emar RANLIB=emranlib ./Configure linux-generic32 --prefix="$prefix" --libdir=lib \
            no-shared no-asm no-tests no-apps no-docs no-module no-dso no-legacy \
            no-engine no-comp no-srp no-idea no-aria no-camellia no-cast no-seed \
            no-bf no-rc2 no-rc5 no-ocb no-sm2 no-sm3 no-sm4 no-gost no-sctp \
            no-ml-dsa no-ml-kem no-slh-dsa no-quic no-tls1 no-tls1_1 no-ssl3 \
            no-err no-async no-ui-console no-afalgeng no-secure-memory
        make -j"$JOBS" build_libs
        make install_dev
    )
fi
if [[ ! -e $prefix/lib/libz.a ]]; then
    mkdir -p "$base/zlib"
    tar xf "$base/v1.3.2" --strip-components=1 -C "$base/zlib"
    emcmake cmake -G"Unix Makefiles" -S "$base/zlib" -B "$base/zlib-make" -DCMAKE_INSTALL_PREFIX="$prefix" \
        -DZLIB_BUILD_SHARED=OFF -DZLIB_BUILD_TESTING=OFF
    cmake --build "$base/zlib-make" --target install
fi
options=()
for ch in channels/*/ChannelOptions.cmake; do
    ch=${ch%/*}
    ch=${ch#*/}
    case "$ch" in
        drdynvc|disp|rdpgfx) options+=("-DCHANNEL_${ch^^}=ON");;
        *) options+=("-DCHANNEL_${ch^^}=OFF");;
    esac
done
for opt in SERVER SHADOW PROXY SAMPLE PLATFORM_SERVER CLIENT_SDL X11 WAYLAND ALSA PULSE OSS CUPS \
    PCSC KRB5 FUSE LIBSYSTEMD FFMPEG SWSCALE DSP_FFMPEG OPENH264 WEBVIEW MANPAGES TIMEZONE_ICU \
    LIBRESSL OPUS URIPARSER RDPEUDP_SERVER VERBOSE_WINPR_ASSERT; do
    options+=("-DWITH_$opt=OFF")
done
emcmake cmake -G"Unix Makefiles" -S . -B "$base/cmake" -DCMAKE_BUILD_TYPE=MinSizeRel \
    -DCMAKE_PREFIX_PATH="$prefix" -DCMAKE_FIND_ROOT_PATH="$prefix" -DOPENSSL_ROOT_DIR="$prefix" \
    -DCMAKE_C_FLAGS_MINSIZEREL="-Oz -DNDEBUG" -DBUILD_SHARED_LIBS=OFF -DBUILD_TESTING=OFF \
    -DWITHOUT_WINPR_3x_DEPRECATED=ON -DWITHOUT_FREERDP_3x_DEPRECATED=ON \
    -DWITH_JSON_DISABLED=ON -DWITH_UNICODE_BUILTIN=ON -DUSE_UNWIND=OFF \
    -DWITH_GFX_AZURE=ON -DWITH_CLIENT_WEB=ON -DWITH_RDPEUDP=ON -DWITH_H264_WEBCODECS=ON -DWITH_SIMD=ON \
    -DWITH_INTERNAL_MD4=ON -DWITH_INTERNAL_RC4=ON "${options[@]}"
cmake --build "$base/cmake" -j "$JOBS" --target web-client
cp "$base/cmake/client/Web/"freerdp.{js,wasm} "$base/dist/"
