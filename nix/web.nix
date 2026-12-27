# SPDX-License-Identifier: Apache-2.0
{
  lib, runCommand, runCommandCC, go, buildGoModule, fetchurl, makeWrapper,
  emscripten, cmake, pkg-config, perl, python3, gnumake, openssl, zlib,
  zenity, console-rdp,
}:
let
  inherit (console-rdp) version;
  # Keep the native worker and browser client independent of changes to the
  # relay or release metadata. Both compile against this fork of FreeRDP.
  src = lib.cleanSourceWith {
    src = lib.cleanSource ../.;
    filter = path: _:
      path != toString ../client/Web/relay &&
      (dirOf path != toString ../. ||
       !(builtins.elem (baseNameOf path) [
         "nix" "packaging" ".github" "docs" "setup.sh" "share.sh" "flake.lock" "flake.nix"
       ]));
  };
  sslSrc = fetchurl {
    url = "https://github.com/openssl/openssl/releases/download/openssl-3.5.10/openssl-3.5.10.tar.gz";
    sha256 = "809c73022dfbda5dc7c6c6908cb838d59cbbace61c02f4e6b5cbf0b3c456ca03";
  };
  zlibSrc = fetchurl {
    url = "https://codeload.github.com/madler/zlib/tar.gz/refs/tags/v1.3.2";
    sha256 = "b99a0b86c0ba9360ec7e78c4f1e43b1cbdf1e6936c8fa0f6835c0cd694a495a1";
  };
  opusSrc = fetchurl {
    url = "https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz";
    sha256 = "6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1";
  };
  # The inner stage uses the locked Nix SDK, never a container or network.
  browser = runCommand "console-rdp-browser-${version}" {
    nativeBuildInputs = [
      emscripten cmake perl gnumake (python3.withPackages (p: [ p.brotli ]))
    ];
  } ''
    cp -R ${src} source
    chmod -R u+w source
    cd source
    export HOME="$TMPDIR" EM_CACHE="$TMPDIR/emcache"
    export JOBS="$NIX_BUILD_CORES" EMCC_CORES="$NIX_BUILD_CORES"
    cp -R ${emscripten}/share/emscripten/cache "$EM_CACHE"
    chmod -R u+w "$EM_CACHE"
    mkdir -p build-web/opus
    cp ${sslSrc} build-web/openssl-3.5.10.tar.gz
    cp ${zlibSrc} build-web/v1.3.2
    cp ${opusSrc} build-web/opus/opus-1.6.1.tar.gz
    substituteInPlace client/Web/build.sh --replace-fail './Configure ' 'perl ./Configure '
    bash client/Web/build.sh --inside
    cp client/Web/static/* build-web/dist/
    python3 client/Web/size.py build-web/dist
    mkdir -p "$out/licenses"
    cp -r build-web/dist "$out/dist"
    cp build-web/opus/opus-LICENSE.txt "$out/licenses/"
    cp build-web/openssl/LICENSE.txt "$out/licenses/OpenSSL-LICENSE.txt"
    cp build-web/zlib/LICENSE "$out/licenses/zlib-LICENSE.txt"
  '';
  worker = runCommandCC "console-rdp-web-native-${version}" {
    nativeBuildInputs = [ cmake pkg-config ];
    buildInputs = [ openssl zlib ];
  } ''
    cp -R ${src} source
    chmod -R u+w source
    cd source
    JOBS="$NIX_BUILD_CORES" bash client/Web/build-host.sh
    install -Dm755 build-web/web-native "$out/bin/web-native"
  '';
  relay = buildGoModule {
    pname = "console-rdp-web-relay";
    inherit version;
    src = ../client/Web/relay;
    vendorHash = "sha256-VJBNbrct/LzkcrtxrxZ/lhXxbIg7XTJwI/V6QuOnQSc=";
    env.CGO_ENABLED = 0;
    ldflags = [ "-s" "-w" "-X" "main.productVersion=${version}" ];
    # The shared web job runs relay tests with a local mock Tailscale CLI.
    doCheck = false;
    postInstall = ''
      mkdir -p "$out/licenses"
      shopt -s globstar
      for file in vendor/**/LICENSE*; do
        install -Dm644 "$file" "$out/licenses/$file"
      done
      tar -xOf ${go.src} go/LICENSE > "$out/licenses/Go-LICENSE.txt"
      cp vendor/modules.txt "$out/licenses/go-modules.txt"
      cp eff-words-NOTICE.txt "$out/licenses/"
    '';
  };
in runCommand "console-rdp-web-${version}" {
  pname = "console-rdp-web";
  inherit version;
  nativeBuildInputs = [ makeWrapper ];
  meta = {
    description = "Temporarily share an existing Console RDP desktop with a browser";
    inherit (console-rdp.meta) homepage platforms;
    mainProgram = "console-rdp-web";
    license = with lib.licenses; [ asl20 mit isc bsd3 lib.licenses.zlib cc-by-40 ];
  };
} ''
  app="$out/lib/console-rdp-web"
  doc="$out/share/doc/console-rdp-web"
  mkdir -p "$out/bin" "$app" "$doc"
  ln -s ${console-rdp}/lib/console-rdp "$out/lib/console-rdp"
  install -m755 ${relay}/bin/relay "$app/console-rdp-web"
  install -m755 ${worker}/bin/web-native "$app/web-native"
  cp -r ${browser}/dist "$app/"
  cp -r ${browser}/licenses/* ${relay}/licenses/* "$doc/"
  cp ${../LICENSE} "$doc/LICENSE"
  cp ${../packaging/console-rdp/NOTICE} "$doc/NOTICE"
  makeWrapper "$app/console-rdp-web" "$out/bin/console-rdp-web" \
    --prefix PATH : ${lib.makeBinPath [ python3 zenity ]}
  "$out/bin/console-rdp-web" --help
''
