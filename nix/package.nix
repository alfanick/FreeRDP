# SPDX-License-Identifier: Apache-2.0
{
  lib, callPackage, runCommandCC, pkg-config, json_c, python3, bash, systemd,
  coreutils, iproute2, openssl, libx11, zenity, glib,
}:
let
  info = import ./metadata.nix {
    inherit lib python3;
    inherit (engine) version;
    name = "console-rdp";
  };
  desktopPython = python3.withPackages (p: [ p.pygobject3 ]);
  engine = callPackage ./server.nix { };
  runtime = ../packaging/console-rdp/runtime;
  legal = ../packaging/console-rdp;
  tools = ../server/shadow/tools;
  path = "/run/wrappers/bin:" + lib.makeBinPath [ coreutils systemd iproute2 openssl zenity ];
in runCommandCC "console-rdp-${engine.version}" {
  inherit (engine) version;
  nativeBuildInputs = [ pkg-config ];
  buildInputs = [ json_c systemd ];
  pname = "console-rdp";
  inherit (info) meta;
} ''
  app="$out/lib/console-rdp"
  doc="$out/share/doc/console-rdp"
  mkdir -p "$out/bin" "$app" "$doc" "$out/share/applications" "$out/lib/systemd/user"
  ln -s ${engine} "$app/x11"
  ln -s ${engine} "$app/portal"
  substitute ${runtime}/console-rdp-setup.py "$app/console-rdp-setup.py" \
    --replace-fail 'NIX_PACKAGE = False' 'NIX_PACKAGE = True' \
    --replace-fail '/usr/lib/console-rdp' "$app" \
    --replace-fail '/usr/bin:/usr/sbin:/bin:/sbin' '${path}' \
    --replace-fail 'libX11.so.6' '${lib.getLib libx11}/lib/libX11.so.6' \
    --replace-fail '/usr/bin/console-rdp' "$out/bin/console-rdp" \
    --replace-fail '/usr/bin/python3' '${python3}/bin/python3'
  substitute ${runtime}/console-rdp "$out/bin/console-rdp" \
    --replace-fail '/bin/sh' '${bash}/bin/bash' \
    --replace-fail '/usr/bin/python3' '${python3}/bin/python3' \
    --replace-fail '/usr/lib/console-rdp' "$app"
  for tool in rdpctl rdp-location; do
    sed -e '1c #!${python3}/bin/python3 -I' -e "s|/usr/lib/console-rdp|$app|g" \
      "${tools}/$tool" > "$out/bin/$tool"
  done
  cp ${runtime}/telemetry.py "$app/"
  mkdir -p "$app/dynamic"
  cp -r ${legal}/dynamic/{gnome,kwin.js} "$app/dynamic/"
  sed -e '1c #!${desktopPython}/bin/python3 -I' \
      -e '/^import os$/a os.environ["GI_TYPELIB_PATH"] = "${lib.getLib glib}/lib/girepository-1.0"' \
      ${legal}/dynamic/desktop.py > "$app/dynamic/desktop.py"
  chmod 755 "$app/dynamic/desktop.py"
  mkdir -p packaging/console-rdp telemetry
  cp ${legal}/{build-telemetry,VERSION} packaging/console-rdp/
  cp ${../telemetry}/*.{c,h} telemetry/
  bash packaging/console-rdp/build-telemetry "$app/telemetry"
  substitute ${runtime}/console-rdp-telemetry.service "$out/lib/systemd/user/console-rdp-telemetry.service" \
    --replace-fail '/usr/lib/console-rdp' "$app"
  chmod 755 "$out"/bin/*
  for file in lib/systemd/user/console-rdp.service share/applications/io.github.alfanick.ConsoleRDP.desktop; do
    substitute "${runtime}/$(basename "$file")" "$out/$file" \
      --replace-fail /usr/bin/console-rdp "$out/bin/console-rdp"
  done
  cp ${../LICENSE} "$doc/LICENSE"
  cp ${legal}/{LICENSE.gpt-printer,NOTICE,GPL-3,LGPL-2.1,UPSTREAM} "$doc/"
  cp ${../server/shadow/Portal/protocols/NOTICE} "$doc/NOTICE.protocols"
  ${info.install}
  test "$("$out/bin/console-rdp" --version)" = "${engine.version}"
  "$out/bin/console-rdp" --help > /dev/null
  "$out/bin/rdpctl" telemetry --help > /dev/null
  grep -Fq "$app" "$out/bin/rdpctl"
''
