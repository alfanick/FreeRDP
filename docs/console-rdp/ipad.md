# Use your Linux desktop from an iPad

[Windows App Mobile](https://apps.apple.com/us/app/windows-app-mobile/id714464092) is the recommended iPad client. The direct PC connection works with Console RDP using your Linux desktop's dedicated RDP login.

## Add your PC

1. [Run setup](install.md) on Linux. Choose a trusted address reachable from the iPad. If you use a private VPN, connect both devices before starting.
2. Pick **Desktop** for screen and input only or **Full iPad** for device sharing. For [Wayland](install.md#wayland-approval), allow remote interaction on the Linux desktop. Save the address, username and certificate fingerprint shown at the end.
3. On the iPad, open Windows App, tap **+ → PC** and enter the address under **PC Name**. Include the port shown by setup, for example `192.168.1.20:3389`. Allow access to the local network when using a LAN.
4. Add the RDP username and password or let the app ask at connection time. Review **Device & audio redirection** before saving.
5. In **Devices**, tap the PC. Verify the server certificate against the desktop fingerprint before trusting it. If the client cannot show a fingerprint, verify the certificate independently before saving trust. You should see the same applications as on the Linux monitor.

Microsoft's [Remote PC connection guide](https://learn.microsoft.com/en-us/windows-app/get-started-connect-devices-desktops-apps?pivots=remote-pc) covers the iOS and iPadOS interface.

## Sharing devices

Enable each feature on both ends. In Windows App, press and hold the saved PC, choose **Edit** and open the device and audio settings. If camera or microphone controls are unavailable, first check **Settings → App Permissions** in Windows App and the relevant iPadOS privacy permissions. Reconnect after changing redirection settings.

| Windows App option | On the Linux desktop |
| --- | --- |
| Storage | Open `~/RDP-Drives` with the shortcut enabled. Windows App shares **Files → On My iPad → Windows**. Copy a test file there before connecting. |
| Clipboard | On Wayland, check for `clipboard=1` in `console-rdp status`. Rich text and image support depends on the apps at both ends. |
| Sound | Choose **Play on This Device** to hear the desktop on your iPad. |
| Microphone | Select **FreeRDP Microphone** in a PipeWire-aware app and grant the app permission to use it. |
| Camera | Choose **FreeRDP Camera** or one of the front and rear devices when offered. The app and browser must support camera discovery through PipeWire. |

The Full iPad preset allows **read/write** access to the shared folder. Edits and deletions affect the originals. Close open files before disconnecting. To prevent writes, select **Custom** and **Read only** in Linux setup.

The microphone and camera stream only while a Linux app opens them through PipeWire. A browser preview or audio level meter can keep a device open. The Full HD output setting requests 1920 × 1080. The iPad determines the available source formats and lenses.

Location is a separate opt-in. Windows App on iPad declined the location channel during the tested direct PC connection, even with permissions enabled. The [GeoClue bridge](../../README.md#optional-geoclue-source-for-firefox-and-other-applications) requires a client that shares location. Smart cards, passkeys and generic USB redirection are outside this server's feature set.

See Microsoft's [device, audio and folder redirection guide](https://learn.microsoft.com/en-us/windows-app/device-audio-folder-redirection-teams) for the controls available on each platform.

## Display and input

To use the entire tablet screen, enable [Dynamic Desktop](dynamic.md) with `rdpctl dynamic yes` on Linux. Add a second PC entry in Windows App using the printed address, usually port 3390. Choose the pixel size you want the desktop to use. Reconnect after rotating if the client does not send a live update.

The regular connection leaves your monitor's resolution fixed. Enable client-side scaling to fit the session. If your tablet stretches the picture or the pointer reaches one edge too early, run `console-rdp setup` after disconnecting. Choose a display fit matching the initial size requested by the client in landscape.

For the tested iPad profile, choose **2752 × 1976 with pointer correction**. On a 3840 × 2160 depth-30 desktop, the server keeps the full picture, adds 298 pixels of padding above and below, and translates absolute input to the desktop. The 2752 × 1976 setting describes the client's coordinate grid. Other iPad sizes can use a custom grid. Native fit is appropriate when scaling and input already match.

Hyprland supports keyboard, pointer and optional clipboard text. Touch and pen are unavailable there. On other supported desktops, touch and pen require RDPEI in the client. On Wayland, look for `touch=1` in `console-rdp status`. Pen is a separate opt-in for a single monitor and requires `/dev/uinput` access. On X11, both touch and pen use `/dev/uinput`. Pointer and keyboard input remain available independently.

## Check a connection

Run `rdpctl watch` on Linux while moving a window. In the [0.1.0 mobile test](compare.md#one-wi-fi-to-5g-handover), Windows App used TCP and Progressive graphics while Linux decoded the iPad camera in hardware. The desktop and camera choose codecs independently.

Leave experimental desktop codecs **Off** for a first connection. HEVC420 and AV1 have been tested with a Linux FreeRDP client. In our 0.2.0 test, Windows App advertised RDPGFX 11.3 with AVC disabled and offered neither HEVC nor AV1. Progressive over TCP survived a [Wi-Fi to 5G switch](compare.md#mobile-test-on-020) without reconnecting. To [try a codec](install.md#try-a-different-codec), change the preference on Linux and reconnect.

Finish file transfers before upgrading Console RDP. An upgrade restarts the running service and disconnects the iPad. Tap the same PC again to resume your desktop. If a file manager tab still shows the disconnected drive, reopen `~/RDP-Drives` from your home folder. [Version 0.2.1](releases/console-rdp-v0.2.1.md) recovers the shortcut when a disconnected mount remains from the old session.
