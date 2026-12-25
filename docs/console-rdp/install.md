# Install Console RDP

Share one monitor in an existing Linux X11 or Wayland session with one RDP client at a time. You stay signed in on Linux. Anyone at the monitor can see your work, and your remote input controls that same desktop.

## Before you install

- Use Ubuntu 24.04 or 26.04, Linux Mint 22 or 27, Debian 13, Fedora 44 or 45, [NixOS 26.11](../../nix/README.md), Arch Linux or Omarchy stable. Ubuntu, Debian, Fedora and NixOS have x86-64 and ARM64 builds. Mint uses its matching Ubuntu base. Arch and Omarchy require x86-64. [Raspberry Pi OS](#raspberry-pi-os) uses Debian ARM64 packages.
- Log in to **X11** or **KDE Plasma, GNOME or Hyprland on Wayland**. Wayland needs PipeWire and the matching desktop portal. Plasma and GNOME also need the RemoteDesktop portal and a working screen lock service. For GNOME use GDM if your session lacks that service.
- The RDP server runs as **your own user** through `systemd --user`. Administrator access is needed for package installation or upgrades and optional system changes such as the GeoClue bridge. PipeWire camera sharing works without adding kernel modules. A preconfigured v4l2loopback device is an alternative for manual setups.
- Choose a private LAN or VPN reachable from both devices. Limit access to trusted devices. Avoid exposing the listener to the public internet. Setup leaves firewall rules alone.
- Have Bash, curl, GnuPG, Python 3, coreutils and sudo available. Optional features depend on PipeWire, a PulseAudio-compatible output, FUSE 3, uinput or GPU access. Missing optional devices do not prevent screen sharing.

## Raspberry Pi OS

Follow the [Raspberry Pi OS guide](raspberry-pi.md) to check your architecture and select X11 with Openbox on the 64-bit Trixie desktop before running setup.

## Run setup

In a terminal on the desktop you want to share, run the installer as your regular user.

```bash
curl -fsSL https://alfanick.github.io/FreeRDP/setup.sh | bash
```

Connecting over SSH? Setup offers your own local session only if logind identifies one active, unlocked graphical desktop and its display agrees with the user manager. Confirm the selection in your terminal. Grant any screen, keyboard or clipboard permissions at the computer. If setup cannot identify a unique desktop, run it there instead. No display exports are needed.

The [bootstrap](../../setup.sh) downloads a versioned installer and checks its signed manifest against a pinned key. Running a piped command trusts the website to serve that bootstrap. To inspect it first or verify the key independently, follow the [manual instructions](repositories.md).

On Arch and Omarchy, review the pacman transaction. Setup locally trusts the project signing key for pacman, refreshes the signed Console RDP index and selects the matching backend. If dependencies are stale, perform a normal system update and retry. On NixOS the installer builds the verified source in a dedicated profile without sudo. A module-managed installation follows the system configuration.

1. Review the compatibility report. Approve the package manager operation to add the signed repository and install or update `console-rdp`. Run `bash setup.sh doctor` on a downloaded script for the report alone.
2. Choose an interface and local IP address. If only one address of that family exists on the interface, setup can follow changes to it. A fixed address pins both the device and the address. The default port is 3389. Pick a different free port if another service uses it.
3. Select the monitor and sharing preset below. Start with native display fit unless your tablet needs [aspect or pointer correction](ipad.md#display-and-input).
4. Decide whether to allow location. The optional GeoClue integration changes system settings and can provide a fix to other authorized applications. The [location notes](../../README.md#request-location-on-linux) explain client limitations.
5. Decide independently whether to try reliable UDP and VAAPI acceleration. Each defaults to automatic use where supported. Select **No** for TCP-only operation or software codecs, respectively. Leave experimental desktop codecs **Off** unless you want to test HEVC or AV1.
6. On Wayland, choose the connector to share. Read [Wayland approval](#wayland-approval) before starting the service.
7. Review the summary. Set a unique RDP password twice when prompted. Setup uses a separate credential and a self-signed TLS certificate. It enables the user service and prints the address, username, SHA-256 certificate fingerprint and settings paths.

| Preset | What it shares |
| --- | --- |
| Desktop | Screen, keyboard and pointer |
| Full iPad | Desktop plus rich clipboard, read/write drives and a shortcut, speakers, on-demand microphone and cameras, touch and X11 pen support |
| Custom | Choose individual features, including read-only drives and text-only clipboard |

**Read/write access changes original client files.** An application on the Linux desktop can overwrite or delete them. Close files before disconnecting. The clipboard and desktop sound can share sensitive content. Enable only the devices and data you intend to share in the client too.

## Wayland approval

Setup lists the desktop's output connectors and logical dimensions. Select one monitor, for example `DP-1`. Approve screen sharing, keyboard and pointer control on that desktop. Setup waits up to two minutes for the listener. If the desktop is still locked or awaiting approval, the user service keeps waiting after setup exits. If your desktop asks which screen to share, select the same single monitor.

- **Hyprland** needs the Hyprland ScreenCast portal, virtual keyboard and pointer protocols, and lock notifications. Approve desktop-wide input locally and grant clipboard text separately if desired. Select the chosen physical monitor in the screen picker. Look for `input=virtual`. Touch and pen are unavailable. Run `console-rdp reauthorize` to clear the saved grants and request them again.
- **GNOME** can leave **Allow Remote Interaction** off by default. Turn it on to grant keyboard and pointer control. Enable **Allow Clipboard Access** if you chose clipboard sharing. Select **Remember This Selection** to let the portal reuse your approval where supported.
- **KDE Plasma** may approve multiple outputs together. Console RDP shares only the chosen monitor. If that output disappears or cannot be identified, rerun setup to choose another.
- An approved session stays open between RDP connections. The desktop can keep its sharing indicator visible. Use the [service controls](#settings-and-updates) to end sharing or start it again.
- Older portals may ask again at each login, service restart or package upgrade. Cancelling or revoking access stops the listener without repeated prompts. Run `console-rdp reauthorize` locally to request access again after disconnecting.
- Locking the Wayland desktop disconnects clients and releases redirected devices. GNOME can close the screen-sharing session on lock. Console RDP keeps a saved approval in that case and waits for local unlock before requesting access again. A locked desktop cannot be unlocked through RDP. Reconnect after `console-rdp status` shows `state=ready`. Logging out ends sharing.

Run `console-rdp status` for the approved monitor, pixel and logical sizes, input method and grants. `input=eis` uses the compositor’s input service. `input=portal` sends input through the portal directly. With multiple monitors and touch enabled, older libei releases use that path for compatibility. Keyboard text input is limited to characters available through the active layout. Check for `clipboard=1` and `touch=1` if you enabled them. A portal can omit either feature while still allowing desktop control. Pen support on Wayland requires a separate opt-in, a single connected monitor, touch permission and existing write access to `/dev/uinput`.

## Connect

Follow the [Windows App on iPad walkthrough](ipad.md) or enter the address and RDP login in another compatible client. Use Network Level Authentication (NLA). Verify the certificate fingerprint through a trusted channel before trusting a new certificate. An unexpected change warrants checking the desktop and saved address before reconnecting.

## Settings and updates

Run the following commands from the Linux desktop. The package installs a user unit under `/usr/lib/systemd/user/console-rdp.service`. It starts with the graphical session on desktops that activate `graphical-session.target`. It does not offer a remote login screen after logout.

| Command | Purpose |
| --- | --- |
| `console-rdp setup` | Reconfigure the current user. Keep existing choices and credentials unless you change them. |
| `console-rdp status` | Show the user service state and Wayland portal information |
| `systemctl --user stop console-rdp.service` | Stop sharing now, including any connected client |
| `systemctl --user start console-rdp.service` | Resume sharing as your desktop user |
| `systemctl --user disable --now console-rdp.service` | Stop sharing and turn off automatic startup until setup enables it again |
| `console-rdp reauthorize` | Forget the local Wayland restore token and request fresh approval |
| `console-rdp doctor` | Check the local environment, configuration and listener. Add `--json` for scripts. |
| `console-rdp password` | Set a new RDP password for subsequent logins |
| `rdpctl status` or `rdpctl watch` | Inspect the desktop, input method, capture and logical dimensions, actual transport, codecs and pending frames |
| `rdpctl dynamic yes` | Enable [Dynamic Desktop](dynamic.md) at the same address on the next port. Optionally specify an IP and port. |
| `rdpctl dynamic status` | Check the extra listener, requested size, fallback or restoration |
| `rdpctl dynamic no` | Disconnect a dynamic session, restore the desktop and remove the extra listener |
| `rdpctl quality sharp` | Favor detail. Other modes are `responsive` and `auto`. |
| `rdpctl bandwidth 250000` | Allow up to 250 Mbps for graphics until reset or disconnect |
| `rdpctl fps auto` | Restore adaptive frame pacing after a fixed target |
| `rdpctl reset` | Reset quality, bandwidth and pacing for this connection |
| `rdpctl codec auto` | Try HEVC420, then AV1, then standard graphics on the next connection |
| `rdpctl codec default` | Clear the codec override and use the saved preference next time |

### Graphics bandwidth

New installations use a 100 Mbps graphics ceiling. The server adjusts its target to the connection and screen activity. Existing settings survive upgrades.

For a permanent change, set `FREERDP_SHADOW_KBPS=250000` in `~/.config/console-rdp/performance.conf` and run `systemctl --user restart console-rdp.service`. This disconnects an active client. Both the file and the live command accept 500 through 4294967 kbit/s, the largest whole-kilobit rate that fits the server’s 32-bit bit/s field. Check `rdpctl status` for the actual send rate, adaptive target and configured limit. Device traffic and protocol overhead can exceed the graphics budget.

### Upgrading

An APT, DNF or pacman upgrade immediately restarts running Console RDP user services, including those of other logged-in users. Clients disconnect and shared drives unmount. Reconnect to the same desktop after the upgrade. Stopped units stay stopped. A first installation still requires setup.

System updates include Console RDP where your package manager enables the repository. For a Nix user profile run the new setup script again. For the module update the flake input and rebuild. Your settings, RDP password and certificate carry over from 0.1.x and 0.2.x. Existing X11 installs need no reconfiguration. If you switch to Wayland, run `console-rdp setup` in that session. The package includes separate X11 and Wayland servers. Setup can install missing libraries for the selected desktop. If a system policy prevented a restart, check `console-rdp status` and run `systemctl --user restart console-rdp.service` from that desktop after transfers have finished.

User settings are private under `~/.config/console-rdp/`.

| File | Contents |
| --- | --- |
| `network.conf` | Interface, address policy, port and X11 monitor index |
| `desktop.conf` | Optional backend selection (`auto` by default), Wayland connector and pen opt-in |
| `wayland/` | Private portal approval tokens, when supported. Keep this directory private. |
| `dynamic.conf` | Optional second listener. Absent by default. |
| `sharing.conf` | Display fit, input options and sharing choices |
| `performance.conf` | Quality, bandwidth and frame targets, UDP, hardware acceleration and the desktop codec preference |
| `SAM` | Password verifier. Protect this like the password itself. |
| `freerdp/shadow/shadow.crt` and `shadow.key` | TLS certificate and private key |

### Try a different codec

Run `rdpctl codec auto` from the Linux desktop and reconnect. You can also use `rdpctl codec hevc` or `rdpctl codec av1` to try just one experimental codec. The server chooses a format supported by both endpoints. Automatic mode tries HEVC420 first, then AV1, then AVC or tiles. VAAPI can accelerate HEVC on compatible hardware. AV1 uses the CPU through libaom.

The codec override applies to new connections until logout or `rdpctl codec default`. Use `rdpctl codec off` to temporarily disable both experimental codecs. Other live settings such as quality and frame rate expire when you disconnect. No service restart is needed to try a codec.

For a persistent preference, use `console-rdp setup`. For a non-default choice it writes `FREERDP_SHADOW_EXPERIMENTAL_CODEC` in `~/.config/console-rdp/performance.conf`. Accepted values are `off` (the default, also used for 0.1.0 configurations), `auto`, `hevc` and `av1`. A local override takes precedence until cleared.

Check `rdpctl status --json` during motion. Compare `requested_codec` with `negotiated_codec`, check `encoder` for the active implementation and read `fallback_reason` if another codec was selected. See the [graphics reference](../../README.md#automatic-graphics-and-local-controls) for other settings.

## Troubleshooting

```sh
console-rdp doctor
console-rdp status
journalctl --user -u console-rdp.service -b -n 60 --no-pager
```

- **No listener.** Confirm your graphical session is active and the selected interface has its expected address. At login, the service waits up to 20 seconds for the desktop to publish its display socket. It retries transient startup errors after ten seconds. Declined or revoked Wayland approvals require local action. It never switches to a different interface. If the address changed, rerun setup or restart the service to resolve a followed address. Check for another listener on the same address and port.
- **Wayland permission or monitor error.** Check `console-rdp doctor` in the desktop session. Use `console-rdp setup` after changing output names. If the monitor is correct, run `console-rdp reauthorize` and [allow remote interaction](#wayland-approval).
- **Login fails.** Use the username shown by setup and the separate RDP password. Clear stale saved credentials in the client. If needed, run `console-rdp password`.
- **No automatic start.** Check `systemctl --user is-active graphical-session.target` and `systemctl --user is-enabled console-rdp.service`. Some desktop environments omit the graphical session target.
- **No connected-session statistics.** `rdpctl` needs an authenticated client with live controls enabled. Check service readiness with `console-rdp doctor` before connecting.
- **No UDP or hardware encoding.** Check `rdpctl status --json` during motion. A client can decline UDP or AVC desktop graphics. Hardware camera decoding can still operate separately. Missing codecs or a restricted render device can limit acceleration.
- **“Transport endpoint is not connected” in `~/RDP-Drives`.** A service restart can leave a disconnected FUSE mount behind. Upgrade to [0.2.1](releases/console-rdp-v0.2.1.md) or later, reconnect with storage sharing enabled, then reopen the shortcut. An old file manager tab may still point at the previous session.
- **Missing drive, sound, camera or touch.** Check [device permissions and client settings](ipad.md#sharing-devices). FUSE mounts require a working `fusermount3` helper and access to `/dev/fuse`. X11 touch and all pen input need permission to write to `/dev/uinput`. Keep that permission restricted to trusted users.

Review logs before sharing them. Remove private addresses, account names and client details. Never send the SAM file, password, private key or Wayland restore tokens.

## Removal

Disconnect the client, then run `console-rdp uninstall` as your desktop user. This disables the user service and removes its managed drive shortcut and optional GeoClue integration. You can also remove the shared package and repository if nobody else uses them.

The uninstaller preserves user settings, portal tokens, SAM and TLS files in `~/.config/console-rdp/`. Move this private directory to a secure backup after uninstalling if you want the next setup to start fresh. New credentials and a new certificate require updating the client.
