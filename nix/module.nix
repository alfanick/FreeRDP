# SPDX-License-Identifier: Apache-2.0
{ config, lib, pkgs, ... }:
let
  cfg = config.services.console-rdp;
  program = "${cfg.package}/bin/console-rdp";
in {
  options.services.console-rdp = {
    enable = lib.mkEnableOption "Console RDP for existing graphical sessions";
    users = lib.mkOption {
      type = lib.types.listOf (lib.types.strMatching "[a-zA-Z_][a-zA-Z0-9_.-]*");
      default = [ ];
      example = [ "alice" ];
      description = "Desktop users allowed to start the managed unit after interactive setup.";
    };
    package = lib.mkOption {
      type = lib.types.package;
      default = pkgs.callPackage ./package.nix { };
      defaultText = lib.literalExpression "pkgs.callPackage ./package.nix { }";
      description = "Console RDP package used by the system and user unit.";
    };
    enableDriveMounts = lib.mkOption {
      type = lib.types.bool;
      default = true;
      description = "Enable the NixOS FUSE helper. Drive sharing still requires user opt-in.";
    };
  };

  config = lib.mkIf cfg.enable {
    assertions = [{
      assertion = cfg.users != [ ] && !(builtins.elem "root" cfg.users);
      message = "services.console-rdp.users must list regular desktop users.";
    }];
    environment.systemPackages = [ cfg.package ];
    environment.etc."console-rdp/module".text = "${cfg.package}\n";
    programs.fuse.enable = lib.mkIf cfg.enableDriveMounts true;
    systemd.user.services.console-rdp = {
      description = "Console RDP shared desktop";
      partOf = [ "graphical-session.target" ];
      wantedBy = [ "graphical-session.target" ];
      unitConfig = {
        ConditionUser = map (name: "|${name}") cfg.users;
        ConditionPathExists = [
          "%h/.config/console-rdp/network.conf"
          "!%h/.config/console-rdp/disabled"
        ];
        StartLimitIntervalSec = 0;
      };
      environment.CONSOLE_RDP_NIX_MODULE = "1";
      serviceConfig = {
        Type = "simple";
        UMask = "0077";
        LimitCORE = 0;
        ExecStart = "${program} serve";
        Restart = "on-failure";
        RestartPreventExitStatus = 77;
        RestartSec = 10;
        TimeoutStopSec = 5;
      };
    };
    # System switches also run in already active user managers. A version
    # change should release old mounts and pick up the new process promptly.
    system.userActivationScripts.consoleRdp = ''
      if ${pkgs.systemd}/bin/systemctl --user is-active --quiet console-rdp.service; then
        pid=$(${pkgs.systemd}/bin/systemctl --user show console-rdp.service -p MainPID --value)
        if [ -n "$pid" ] && [ "$pid" != 0 ] &&
           ! ${pkgs.gnugrep}/bin/grep -zFqx '${cfg.package}/lib/console-rdp/console-rdp-setup.py' "/proc/$pid/cmdline"; then
          ${pkgs.systemd}/bin/systemctl --user daemon-reload
          ${pkgs.systemd}/bin/systemctl --user --no-block try-restart console-rdp.service
        fi
      fi
    '';
  };
}
