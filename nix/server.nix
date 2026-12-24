# SPDX-License-Identifier: Apache-2.0
# Build both capture backends in one private server. The launcher explicitly
# selects the session backend. Nothing here exports FreeRDP development files.
{
  lib, stdenv, cmake, ninja, pkg-config, patchelf, wayland-scanner,
  wayland-protocols, systemd, libei, wayland, libxkbcommon, libx11, libxext,
  libxi, libxdmcp, libxtst, libxinerama, libxfixes, libxdamage, libxrandr, libxv, libxcursor,
  libxkbfile, libxcb, fuse3, pipewire, libpulseaudio, ffmpeg, libopus, libaom,
  libpng, libjpeg, zlib, openssl, libxml2, libuuid, icu, cjson, json_c, uriparser,
  python3, dbus, gobject-introspection, glib, xkeyboard-config,
}:
stdenv.mkDerivation {
  pname = "console-rdp-server";
  version = lib.removeSuffix "\n" (builtins.readFile ../packaging/console-rdp/VERSION);
  src = lib.cleanSourceWith {
    src = lib.cleanSource ../.;
    filter = path: _:
      dirOf path != toString ../. ||
      !(builtins.elem (baseNameOf path) [ "nix" "packaging" ".github" "docs" "setup.sh" "flake.lock" "flake.nix" ]);
  };
  strictDeps = true;
  nativeBuildInputs = [
    cmake ninja pkg-config patchelf wayland-scanner
    (python3.withPackages (p: [ p.pygobject3 ])) dbus gobject-introspection
  ];
  buildInputs = [
    wayland-protocols systemd libei wayland libxkbcommon libx11 libxext
    libxi libxdmcp libxtst libxinerama libxfixes libxdamage libxrandr libxv libxcursor
    libxkbfile libxcb fuse3 pipewire libpulseaudio ffmpeg libopus libaom
    libpng libjpeg zlib openssl libxml2 libuuid icu cjson json_c uriparser glib
  ];
  cmakeFlags = [
    "-DCMAKE_EXPORT_COMPILE_COMMANDS=ON" "-DUSE_VERSION_FROM_GIT_TAG=OFF"
    "-DUSE_GIT_FOR_REVISION=OFF" "-DCMAKE_DISABLE_FIND_PACKAGE_PAM=ON"
    "-DWINPR_UTILS_IMAGE_PNG=ON" "-DCHANNEL_URBDRC=OFF"
    "-DCHANNEL_RDPECAM_CLIENT=OFF" "-DCHANNEL_RDPECAM_SERVER=ON"
    "-DBUILD_TESTING=ON" "-DBUILD_TESTING_INTERNAL=ON"
  ] ++ map (flag: "-DWITH_${flag}=ON") [
    "SERVER" "SHADOW" "SHADOW_X11" "SHADOW_PORTAL" "CLIENT" "X11"
    "FFMPEG" "VIDEO_FFMPEG" "FFMPEG_HWACCEL" "DSP_FFMPEG" "OPUS"
    "GFX_AZURE" "GFX_AV1" "AOM" "RDPEUDP" "RDPEUDP_SERVER" "OPENSSL"
    "PULSE" "SWSCALE"
  ] ++ map (flag: "-DWITH_${flag}=OFF") [
    "CLIENT_SDL" "PLATFORM_SERVER" "OPENH264" "PCSC" "CUPS" "ALSA"
    "WAYLAND" "MANPAGES" "SAMPLE" "SERVER_INTERFACE" "KRB5" "URBDRC"
    "PROXY" "FUSE" "LAME" "VERBOSE_WINPR_ASSERT"
  ];
  postConfigure = ''
    for feature in LIBAOM SHADOW_{X11_CLIPBOARD,PORTAL_CLIPBOARD,TOUCH,X11_DRIVES,MICROPHONE,LOCATION,CAMERA,PIPEWIRE_CAMERA,PULSE}; do
      grep -qw -- "-DWITH_$feature" compile_commands.json || {
        echo "Missing $feature in the Console RDP build" >&2
        exit 1
      }
    done
  '';
  ninjaFlags = [ "freerdp-shadow-cli" ];
  doCheck = true;
  checkPhase = ''
    runHook preCheck
    export HOME="$TMPDIR/home"
    mkdir -p "$HOME"
    export XKB_CONFIG_ROOT=${xkeyboard-config}/share/X11/xkb
    export GI_TYPELIB_PATH=${lib.getLib glib}/lib/girepository-1.0
    substituteInPlace ../server/shadow/Portal/test/run.sh \
      --replace-fail "dbus-run-session -- " "dbus-run-session --config-file=${dbus}/share/dbus-1/session.conf -- "
    bash ../server/shadow/Portal/test/run.sh "$PWD"
    bash ../server/shadow/test/TestPortalInput.sh "$PWD"
    bash ../server/shadow/test/TestShadowTouch.sh "$PWD"
    bash ../libfreerdp/codec/test/TestVaapiFallback.sh "$PWD"
    runHook postCheck
  '';
  installPhase = ''
    runHook preInstall
    exe=server/shadow/cli/freerdp-shadow-cli
    mkdir -p "$out/lib"
    install -m755 "$exe" "$out/shadow"
    # Keep Nix's external dependency paths. Replace only the build tree's
    # FreeRDP/WinPR closure, which has no public SONAME or PATH exposure.
    ${lib.getBin stdenv.cc.libc}/bin/ldd "$exe" > closure
    while read -r name op file rest; do
      case "$name" in
        libfreerdp*.so.*|libwinpr*.so.*)
          [[ "$op" = '=>' && "$file" = "$PWD/"* ]]
          install -m755 "$file" "$out/lib/$name";;
      esac
    done < closure
    test -f "$out/lib/libwinpr3.so.3"
    ln -s libwinpr3.so.3 "$out/lib/libconsole-rdp-winpr3.so.3"
    for target in "$out/shadow" "$out"/lib/*.so.3; do
      if ! test -L "$target"; then
        patchelf --set-rpath "$out/lib:$(patchelf --print-rpath "$target")" "$target"
      fi
    done
    runHook postInstall
  '';
  doInstallCheck = true;
  installCheckPhase = ''
    ${lib.getBin stdenv.cc.libc}/bin/ldd "$out/shadow" > closure
    if grep -E 'not found|/build/' closure; then exit 1; fi
    "$out/shadow" /version > version.txt 2>&1 || true
    grep -F "FreeRDP version" version.txt
  '';
}
