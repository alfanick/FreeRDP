# Install Console RDP

Share one monitor in an existing Linux X11 session with one RDP client at a time. You stay signed in on Linux. Anyone at the monitor can see your work, and your remote input controls that same desktop.

## Before you install

- Use Ubuntu 24.04 or 26.04, Linux Mint 22 or 27, Debian 13, or Fedora 44 or 45. The Ubuntu, Debian and Fedora repositories cover x86-64 and ARM64. Mint uses its matching Ubuntu base.
- Log in to an **X11** desktop with systemd user services. A Wayland session with Xwayland cannot share its whole desktop this way. Desktop availability varies by distribution and desktop environment.
- Choose a private LAN or VPN reachable from both devices. Limit access to trusted devices. Avoid exposing the listener to the public internet. Setup leaves firewall rules alone.
- Have Bash, curl, GnuPG, Python 3, coreutils and sudo available. Optional features depend on PipeWire, a PulseAudio-compatible output, FUSE 3, uinput or GPU access. Missing optional devices do not prevent screen sharing.

## Run setup

In a terminal on the desktop you want to share, run the installer as your regular user.

```bash
curl -fsSL https://alfanick.github.io/FreeRDP/setup.sh | bash
```

The [bootstrap](../../setup.sh) downloads a versioned installer and checks its signed manifest against a pinned key. Running a piped command trusts the website to serve that bootstrap. To inspect it first or verify the key independently, follow the [manual instructions](repositories.md).

1. Review the compatibility report. Approve the package manager operation to add the signed repository and install or update `console-rdp`. Run `bash setup.sh doctor` on a downloaded script for the report alone.
2. Choose an interface and local IP address. If only one address of that family exists on the interface, setup can follow changes to it. A fixed address pins both the device and the address. The default port is 3389. Pick a different free port if another service uses it.
3. Select the monitor and sharing preset below. Start with native display fit unless your tablet needs [aspect or pointer correction](ipad.md#display-and-input).
4. Decide whether to allow location. The optional GeoClue integration changes system settings and can provide a fix to other authorized applications. The [location notes](../../README.md#request-location-on-linux) explain client limitations.
5. Decide independently whether to try reliable UDP and VAAPI acceleration. Each defaults to automatic use where supported. Select **No** for TCP-only operation or software codecs, respectively. Leave experimental desktop codecs **Off** unless you want to test HEVC or AV1.
6. Review the summary. Set a unique RDP password twice when prompted. Setup uses a separate credential and a self-signed TLS certificate. It enables the user service and prints the address, username, SHA-256 certificate fingerprint and settings paths.

| Preset | What it shares |
| --- | --- |
| Desktop | Screen, keyboard and pointer |
| Full iPad | Desktop plus rich clipboard, read/write drives and a shortcut, speakers, on-demand microphone and cameras, touch and pen |
| Custom | Choose individual features, including read-only drives and text-only clipboard |

**Read/write access changes original client files.** An application on the Linux desktop can overwrite or delete them. Close files before disconnecting. The clipboard and desktop sound can share sensitive content. Enable only the devices and data you intend to share in the client too.

## Connect

Follow the [Windows App on iPad walkthrough](ipad.md) or enter the address and RDP login in another compatible client. Use Network Level Authentication (NLA). Verify the certificate fingerprint through a trusted channel before trusting a new certificate. An unexpected change warrants checking the desktop and saved address before reconnecting.

## Settings and updates

Run the following commands from the Linux desktop. The package installs a user unit under `/usr/lib/systemd/user/console-rdp.service`. It starts with the graphical session on desktops that activate `graphical-session.target`. It does not offer a remote login screen after logout.

| Command | Purpose |
| --- | --- |
| `console-rdp setup` | Reconfigure the current user. Keep existing choices and credentials unless you change them. |
| `console-rdp status` | Show the user service state |
| `console-rdp doctor` | Check the local environment, configuration and listener. Add `--json` for scripts. |
| `console-rdp password` | Set a new RDP password for subsequent logins |
| `rdpctl status` or `rdpctl watch` | Inspect the authenticated session, including actual transport, codecs and pending frames |
| `rdpctl quality sharp` | Favor detail. Other modes are `responsive` and `auto`. |
| `rdpctl bandwidth 26000` | Change the target graphics budget in kbit/s |
| `rdpctl fps auto` | Restore adaptive frame pacing after a fixed target |
| `rdpctl reset` | Reset quality, bandwidth and pacing for this connection |
| `rdpctl codec auto` | Try HEVC420, then AV1, then standard graphics on the next connection |
| `rdpctl codec default` | Clear the codec override and use the saved preference next time |

### Upgrading

**Finish transfers and save any work on redirected drives first.** Starting with 0.2.0, an APT or DNF upgrade immediately restarts running Console RDP user services, including those of other logged-in users. Clients disconnect and shared drives unmount. Reconnect to the same X11 desktop after the upgrade. Stopped units stay stopped. A first installation still requires setup.

You can upgrade through your usual package manager. Your settings, RDP password and certificate carry over from 0.1.0 and 0.2.0. There is no need to rerun setup. If a system policy prevented a restart, check `console-rdp status` and run `systemctl --user restart console-rdp.service` from that desktop after transfers have finished.

User settings are private under `~/.config/console-rdp/`.

| File | Contents |
| --- | --- |
| `network.conf` | Interface, address policy, port and monitor |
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

- **No listener.** Confirm an X11 session is active and the selected interface has its expected address. The service retries a failed start every ten seconds. It never switches to a different interface. If the address changed, rerun setup or restart the service to resolve a followed address. Check for another listener on the same address and port.
- **Login fails.** Use the username shown by setup and the separate RDP password. Clear stale saved credentials in the client. If needed, run `console-rdp password`.
- **No automatic start.** Check `systemctl --user is-active graphical-session.target` and `systemctl --user is-enabled console-rdp.service`. Some desktop environments omit the graphical session target.
- **No connected-session statistics.** `rdpctl` needs an authenticated client with live controls enabled. Check service readiness with `console-rdp doctor` before connecting.
- **No UDP or hardware encoding.** Check `rdpctl status --json` during motion. A client can decline UDP or AVC desktop graphics. Hardware camera decoding can still operate separately. Missing codecs or a restricted render device can limit acceleration.
- **“Transport endpoint is not connected” in `~/RDP-Drives`.** A service restart can leave a disconnected FUSE mount behind. Upgrade to [0.2.1](releases/console-rdp-v0.2.1.md) or later, reconnect with storage sharing enabled, then reopen the shortcut. An old file manager tab may still point at the previous session.
- **Missing drive, sound, camera or touch.** Check [device permissions and client settings](ipad.md#sharing-devices). FUSE mounts require a working `fusermount3` helper and access to `/dev/fuse`. Direct touch and pen input need permission to write to `/dev/uinput`. Keep that permission restricted to trusted users.

Review logs before sharing them. Remove private addresses, account names and client details. Never send the SAM file, password or private key.

## Removal

Disconnect the client, then run `console-rdp uninstall` as your desktop user. This disables the user service and removes its managed drive shortcut and optional GeoClue integration. You can also remove the shared package and repository if nobody else uses them.

The uninstaller preserves user settings, SAM and TLS files in `~/.config/console-rdp/`. Move this private directory to a secure backup after uninstalling if you want the next setup to start fresh. New credentials and a new certificate require updating the client.
