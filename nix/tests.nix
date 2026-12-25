# SPDX-License-Identifier: Apache-2.0
{ pkgs, package }:
let
  inherit (pkgs) lib;
  test = desktop:
    let
      x11 = builtins.elem desktop [ "xfce" "i3" ];
      manager = x11 || builtins.elem desktop [ "gnome" "plasma" ];
      probe = builtins.elem desktop [ "niri" "sway" ];
      # The default Hyprland share picker needs DMA-BUF, unavailable on
      # the VM's software GPU. Use XDPH's documented custom picker hook
      # with a real local opt-in dialog and the VM's single display.
      picker = pkgs.writeShellScript "vm-share-picker" ''
        GSK_RENDERER=cairo ${pkgs.zenity}/bin/zenity --question --title="Share screen" \
          --default-cancel --ok-label=Share --text="Share Virtual-1?" &&
          echo '[SELECTION]r/screen:Virtual-1'
      '';
      xdph = pkgs.writeText "xdph.conf" ''
        screencopy {
            force_shm = true
            custom_picker_binary = ${picker}
        }
      '';
      compositor = {
        hyprland = "start-hyprland";
        niri = "niri-session -l"; # already in an interactive login shell
        sway = "sway";
      }.${desktop} or "";
    in pkgs.testers.runNixOSTest {
      name = "console-rdp-${desktop}";
      enableOCR = builtins.elem desktop [ "gnome" "plasma" "i3" ];
      nodes.machine = {
        imports = [ ./module.nix ];
        virtualisation = {
          cores = 4;
          memorySize = 4096;
          diskSize = 4096;
          qemu.options = lib.optionals (!manager) [ "-vga none -device virtio-gpu-pci" ];
        };
        users.users.alice = {
          uid = 1000;
          isNormalUser = true;
          description = "Console RDP test";
          initialPassword = "vm-only";
        };
        services.console-rdp = {
          enable = desktop != "i3";
          inherit package;
          users = [ "alice" ];
        };
        # Exercise a standalone per-user profile on i3, including local links.
        programs.fuse.enable = true;
        system.extraDependencies = lib.optionals (desktop == "i3") [ package ];
        environment.systemPackages = with pkgs; [
          python3 freerdp xdotool xvfb xterm xauth wayland-utils
        ];
        services.xserver.enable = x11 || desktop == "plasma";
        services.xserver.displayManager.lightdm.enable = x11;
        services.xserver.desktopManager.xfce.enable = desktop == "xfce";
        services.xserver.windowManager.i3.enable = desktop == "i3";
        services.displayManager.defaultSession = lib.mkIf (desktop == "i3") "none+i3";
        services.displayManager.gdm.enable = desktop == "gnome";
        services.desktopManager.gnome.enable = desktop == "gnome";
        services.displayManager.plasma-login-manager.enable = desktop == "plasma";
        services.desktopManager.plasma6.enable = desktop == "plasma";
        services.displayManager.autoLogin = lib.mkIf manager { enable = true; user = "alice"; };
        programs.hyprland.enable = desktop == "hyprland";
        environment.etc."check-hyprland-dialog.py" = lib.mkIf (desktop == "hyprland") {
          source = ./check-hyprland-dialog.py;
        };
        programs.niri.enable = desktop == "niri";
        programs.sway.enable = desktop == "sway";
        services.getty.autologinUser = lib.mkIf (!manager) "alice";
        programs.bash.loginShellInit = lib.mkIf (!manager) ''
          if [ "$(tty)" = "/dev/tty1" ]; then
            export LIBGL_ALWAYS_SOFTWARE=1 WLR_RENDERER=pixman WLR_NO_HARDWARE_CURSORS=1
            ${lib.optionalString (desktop == "hyprland") ''
              mkdir -p "$HOME/.config/hypr"
              # Suppress first-login onboarding on the software GPU.
              echo '-- VM defaults' > "$HOME/.config/hypr/hyprland.lua"
              ln -sf ${xdph} "$HOME/.config/hypr/xdph.conf"
            ''}
            exec ${compositor}
          fi
        '';
      };
      testScript = ''
        desktop = "${desktop}"
        package = "${package}"
        probe = ${if probe then "True" else "False"}
      '' + builtins.readFile ./test-vm.py;
    };
in
lib.optionalAttrs pkgs.stdenv.hostPlatform.isx86_64 (
  lib.genAttrs [ "xfce" "i3" "gnome" "plasma" "hyprland" "sway" "niri" ] test
)
