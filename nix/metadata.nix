# SPDX-License-Identifier: Apache-2.0
# The native builds and both flake outputs share a catalog and the same docs.
{ lib, python3, name, version }:
let
  catalog = builtins.fromJSON (builtins.readFile ../packaging/console-rdp/catalog.json);
  package = catalog.packages.${name};
  licenses = with lib.licenses; {
    "Apache-2.0" = asl20;
    MIT = mit;
    ISC = isc;
    "BSD-2-Clause" = bsd2;
    "BSD-3-Clause" = bsd3;
    "GPL-3.0-or-later" = gpl3Plus;
    Zlib = zlib;
    "CC-BY-4.0" = cc-by-40;
  };
  docs = lib.fileset.toSource {
    root = ../.;
    fileset = lib.fileset.unions [
      ../README.md ../client/Web/README.md
      ../docs/console-rdp/man ../docs/console-rdp/releases
      ../packaging/console-rdp/VERSION ../packaging/console-rdp/UPSTREAM
      ../packaging/console-rdp/metadata.py ../packaging/console-rdp/appstream.py
      ../packaging/console-rdp/catalog.json ../packaging/console-rdp/history.json
      ../packaging/console-rdp/completions
    ];
  };
in {
  meta = {
    description = package.summary;
    longDescription = lib.concatStringsSep "\n\n" package.paragraphs;
    inherit (package) homepage;
    changelog = "${catalog.repository}/releases/tag/console-rdp-v${version}";
    maintainers = [ catalog.maintainer ];
    mainProgram = name;
    platforms = [ "x86_64-linux" "aarch64-linux" ];
    license = map (id: licenses.${id}) (lib.splitString " AND " package.license);
  };
  install = ''
    ${python3}/bin/python3 -B ${docs}/packaging/console-rdp/metadata.py stage nix ${name} "$out"
    test -s "$out/share/man/man1/${name}.1"
    test -s "$out/share/zsh/site-functions/_${name}"
  '';
}
