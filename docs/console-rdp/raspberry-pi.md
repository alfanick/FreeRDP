# Console RDP on Raspberry Pi OS

Use **Raspberry Pi OS Trixie (64-bit) with the X11/Openbox desktop**. Console RDP shares the desktop you sign in to. Raspberry Pi OS Lite needs a graphical desktop first.

## Check the desktop

Run these commands in a terminal on the Pi’s desktop.

```sh
dpkg --print-architecture
echo "$XDG_SESSION_TYPE"
```

- **`arm64` and `x11`** — [run setup](#run-setup).
- **`arm64` and `wayland`** — check [why labwc is blocked](#why-labwc-is-blocked) before changing desktops.
- **`armhf`** — the installed system uses 32-bit packages. Console RDP requires 64-bit packages even if `uname -m` reports `aarch64`.

## Select X11

Raspberry Pi OS [defaults to Wayland with labwc](https://www.raspberrypi.com/documentation/computers/configuration.html). Changing the desktop affects local logins and requires a reboot. Save your work first. Console RDP leaves this choice to you.

1. Run `sudo raspi-config`.
2. Choose **Advanced Options → Wayland → W1 X11** (Openbox).
3. Select **Finish**, reboot and sign in to the graphical desktop.
4. Check `echo "$XDG_SESSION_TYPE"` again. It should say `x11`.

To return to the default desktop later, choose **W2 Labwc** in the same menu and reboot. Console RDP cannot share that session.

## Run setup

As your regular desktop user, run the installer. It adds the [signed Debian 13 ARM64 package repository](repositories.md#manual-apt-installation) to APT, so you can update Console RDP with your other packages.

```bash
curl -fsSL https://alfanick.github.io/FreeRDP/setup.sh | bash
```

Choose a private network interface, a monitor and a sharing preset. Set a separate RDP password. In [Windows App on iPad](ipad.md) or another native RDP client, enter the address and username from setup. Verify the certificate fingerprint before signing in.

The service runs as your user after graphical login. To check it from the desktop, run `console-rdp doctor` and `console-rdp status`. If setup still reports Wayland, check the session type in a new desktop terminal after reboot. An X11 app running through XWayland can set `DISPLAY` while the desktop still uses Wayland. See [troubleshooting](install.md#troubleshooting) for network and service checks.

## Why labwc is blocked

The stock [wlroots portal](https://github.com/emersion/xdg-desktop-portal-wlr) can share a monitor, but it lacks the RemoteDesktop interface. labwc also supports virtual keyboards and pointers. Using those interfaces directly would require a reliable signal to stop sharing and disconnect remote input when the desktop locks.

The [Wayland session lock protocol](https://wayland.app/protocols/ext-session-lock-v1) lets a lock screen take control. It does not notify other applications when someone locks or unlocks the desktop. [labwc keeps the desktop locked](https://github.com/labwc/labwc/blob/0.20.2/src/session-lock.c#L289-L301) if the lock screen crashes. Watching for a running `swaylock` process would therefore give the wrong result. Console RDP blocks sharing on stock labwc.

## What we tested

We used the [official 64-bit Trixie desktop image](https://downloads.raspberrypi.com/raspios_arm64/images/raspios_arm64-2026-12-24/) in an [ARM64 QEMU guest](../../packaging/console-rdp/vm/pi-install) with a generic Debian kernel.

- **Wayland** — On labwc 0.20.2 with the Pi’s own `swaylock -p`, the login manager reported `LockedHint=no` before locking, while locked and after a simulated locker crash. The screen stayed blanked after the crash. We restarted the locker and unlocked locally. Console RDP refused setup and kept its listener closed throughout.
- **X11** — With Openbox and a native FreeRDP client, we checked screen updates, keyboard input, a visible cursor and matching pointer coordinates, clipboard transfers in both directions, read/write drives and reconnection after reboot.

These checks exercise the Pi OS desktop under emulation. We haven’t tested physical boards, VideoCore acceleration, attached peripherals or performance on Pi hardware.
