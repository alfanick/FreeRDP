# Console RDP on NixOS

Console RDP shares your existing graphical session on NixOS 26.11 for x86-64
and ARM64. Choose one of the two installation methods. Run interactive commands
as your regular desktop user from inside that session.

## Install for one user

Run the [release installer](../setup.sh) from your desktop terminal.
The NixOS path verifies the release signature and source checksum, builds
the package from its locked flake, then starts interactive setup. The initial
build downloads dependencies from the configured Nix caches and compiles the
server locally. Run the new release's installer again to update.

The installer creates a dedicated profile under
`~/.local/state/console-rdp/profile`. It leaves your default Nix profile
alone. It links the launcher and tools in `~/.local/bin`, the application
entry in `~/.local/share/applications`, the desktop unit in
`~/.config/systemd/user` and the optional telemetry unit in
`~/.local/share/systemd/user`. If your shell omits that bin directory, use
`~/.local/bin/console-rdp` or set `environment.localBinInPath = true;` in
your NixOS configuration.

Run `~/.local/bin/console-rdp uninstall` before switching to the system module
to remove the old local links. Uninstall keeps your settings and credentials.

## Optional browser sharing

From a checkout or unpacked, verified source release that includes the web
package, run these commands in a desktop terminal.

```bash
nix run .#console-rdp-web -- --check
nix run .#console-rdp-web
```

The web flake output brings its matching server, independent of any installed
version. The default package and the NixOS module remain server-only. Nix can
build and cache the browser assets locally. The binary-only `share.sh` helper
directs NixOS users here.

The default private link requires Tailscale running and signed in. The launcher asks for local
desktop permissions where needed and prints a private link. For a public,
30-minute session use `nix run .#console-rdp-web -- --public`. Anyone with the
full link can control the desktop. For direct HTTPS without Tailscale use
`nix run .#console-rdp-web -- --no-tailscale 127.0.0.1:8443`. Replace the
loopback address only after checking your firewall. Keep the terminal open and press Ctrl+C
to stop. See the [web client guide](../client/Web/README.md) for details.

## Manage the package and unit with NixOS

Add the project to your existing flake inputs and import its module into
the machine's module list. Replace `alice` with the desktop user.

```nix
inputs.console-rdp.url = "github:alfanick/FreeRDP/console-rdp-v0.8.3";
```

```nix
modules = [
  inputs.console-rdp.nixosModules.default
  {
    services.console-rdp = {
      enable = true;
      users = [ "alice" ];
      # enableDriveMounts = false;
    };
  }
];
```

The default package uses the host's Nixpkgs. To select the project's pinned
package instead, set `services.console-rdp.package` to
`inputs.console-rdp.packages.${pkgs.stdenv.hostPlatform.system}.console-rdp`
in a module with `pkgs` in scope. Update the input and rebuild with your usual
NixOS workflow.

After switching, run `console-rdp setup` as each listed user. The unit is
gated on that user's network configuration. Password hashes, certificates
and Wayland grants live in the user's private `~/.config/console-rdp` tree.
Keep secrets out of all Nix expressions and the world-readable Nix store.
To opt out for this user, run `console-rdp uninstall`. This sets
`~/.config/console-rdp/disabled` until you run setup again. To remove access
from the managed unit, take the user out of the list or disable the module
and rebuild. Use `systemctl --user stop console-rdp` to stop a running session
immediately.

## Optional telemetry

Both installation methods leave the Prometheus exporter disabled by default.
Run `rdpctl telemetry on 127.0.0.1:9339` as a desktop user for a local
scraper. The module limits the exporter to the users listed above. Its
separate user service keeps running when the desktop service stops. Run
`rdpctl telemetry off` to stop and disable it. See
[Observability](../telemetry/observability.md) for remote scrape settings.

## Desktop integration

KDE Plasma and GNOME use the desktop's RemoteDesktop and ScreenCast portals.
Enable remote interaction when GNOME asks. Hyprland uses XDPH ScreenCast and a
separate local approval for the virtual keyboard and pointer. Xfce and i3 use
X11. Sway and niri report unsupported Wayland control in `console-rdp doctor`.
Setup offers login hooks for sessions without `graphical-session.target`.

For drive redirection the host needs `programs.fuse.enable = true;` and
the privileged NixOS `/run/wrappers/bin/fusermount3` helper. The module
enables the FUSE option by default. Users still opt into sharing in setup.
The module leaves firewall rules, device permissions and the portal
configuration to the host. Check the selected interface and firewall before
connecting.

## Build and validate

From this repository with the `nix-command` and `flakes` features enabled,
run the following commands. The desktop checks require Linux x86-64 with KVM.

```sh
nix build --no-update-lock-file .#console-rdp
nix flake check --no-build --all-systems --no-update-lock-file
nix build -L --no-link .#checks.x86_64-linux.plasma
```

Replace `plasma` with `gnome`, `hyprland`, `xfce`, `i3`, `sway` or `niri`.
The first five desktop tests use a second X server in the guest for the RDP
client, check graphics delivery and typed input, and read and write files
through FUSE. The i3 test uses the user profile layout. Both i3 and Plasma
exercise telemetry enablement, live scrapes and shutdown. The Hyprland VM uses
XDPH's custom picker hook with a local Zenity confirmation and shared-memory
capture because the default picker crashes on its software GPU. This override
exists only in the VM. Sway and niri check that setup diagnostics block control
and leave the service stopped.
