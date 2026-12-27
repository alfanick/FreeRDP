# SPDX-License-Identifier: Apache-2.0
{
  description = "Console RDP, built on FreeRDP";
  inputs.nixpkgs.url = "github:NixOS/nixpkgs/nixos-26.11";

  outputs = { self, nixpkgs }:
    let
      systems = [ "x86_64-linux" "aarch64-linux" ];
      each = nixpkgs.lib.genAttrs systems;
    in {
      packages = each (system:
        let pkgs = nixpkgs.legacyPackages.${system};
        in rec {
          console-rdp = pkgs.callPackage ./nix/package.nix { };
          console-rdp-web = pkgs.callPackage ./nix/web.nix { inherit console-rdp; };
          default = console-rdp;
        });
      nixosModules.default = import ./nix/module.nix;
      checks = each (system:
        let
          pkgs = nixpkgs.legacyPackages.${system};
          package = self.packages.${system}.console-rdp;
        in { inherit package; } // import ./nix/tests.nix { inherit pkgs package; });
    };
}
