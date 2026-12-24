# Console RDP 0.3.2

**Share your existing X11 or Wayland desktop from Arch Linux, Omarchy, NixOS or Raspberry Pi OS.** The server runs as your user. Windows App on iPad and other native RDP clients can play desktop audio, forward cameras and microphones on demand, exchange clipboard content and open files on read/write drives. Choose what to share during setup.

- **Arch Linux and Omarchy stable** have separate signed x86-64 pacman repositories. Setup chooses the backend for your desktop. Normal system updates include Console RDP. Rolling library changes trigger a packaging revision only after compatibility and VM checks pass.
- **NixOS 26.11** supports a dedicated user profile and a [declarative module](https://github.com/alfanick/FreeRDP/tree/console-rdp-v0.3.2/nix) for x86-64 and ARM64.
- **Raspberry Pi OS Trixie** uses the Debian 13 ARM64 APT repository with X11 and Openbox. The default labwc Wayland session cannot provide the required input and lock protection. Use the [Pi setup instructions](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.3.2/docs/console-rdp/install.md#raspberry-pi-os).
- **Hyprland** joins Plasma and GNOME on Wayland. Approve one monitor locally, with separate permission for desktop-wide keyboard and pointer control and optional clipboard text. Locking disconnects the client. Touch and pen are unavailable on Hyprland.
- **Setup over SSH** can use one verified, active, unlocked local desktop for your user after you confirm. Display and input approvals stay on that desktop. The installer also recognizes the newer portal restore token format.

Automated RDP checks covered Xfce and i3 on X11 and Plasma, GNOME and Hyprland on Wayland in Arch and NixOS x86-64 VMs. The software-rendered Hyprland VMs used a local confirmation dialog in place of the GPU thumbnail picker. Stock Omarchy used its own picker. The Raspberry Pi OS desktop was tested under ARM64 emulation. Sway and niri were probed for protocol support and remain unsupported.

[Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.3.2/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.3.2/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
