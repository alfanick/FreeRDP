# Fit the desktop to your RDP client

Dynamic Desktop is **off by default**. It fits the logged-in desktop to one client's pixel dimensions. For example, connect at 2752 × 1976 to use the entire iPad screen. The regular address keeps your original display size and any padding or input correction you configured.

## Enable it

Run as the desktop user after [setup](install.md). On Wayland, disconnect first and approve the extra access on the local desktop.

```sh
rdpctl dynamic yes
rdpctl dynamic status
```

Add another PC in Windows App using the endpoint printed by the command. If the original address is `192.168.1.20:3389`, use `192.168.1.20:3390`. Use the same username, RDP password and verified certificate fingerprint. Choose the desired pixel size in the client. If it supports RDP Display Control, the desktop follows size changes after the requested layout has been stable for 250 ms. Repeating the same request does not restart the timer. Otherwise reconnect to request another size.

The same user process serves both sockets. Both use the same authentication, certificate, sharing preferences and optional UDP policy. There is still **one connection at a time**. The default follows the regular listener's local address and uses its port plus one. Protect the extra port with the same private network and firewall rules. No firewall changes are made for you.

To choose a different local address or port, supply one of these forms. The address must exist on a single interface. A wildcard is rejected. Use an explicit port if the regular port is 65535.

```sh
rdpctl dynamic yes 192.168.1.20:4400
rdpctl dynamic yes '[fd00::20]:4400'
```

`rdpctl dynamic no` removes the saved opt-in and closes the extra listener. An active dynamic peer disconnects and the layout is restored. A regular peer can stay connected. Settings live in `~/.config/console-rdp/dynamic.conf` and survive service restarts.

## Rotate a phone or tablet

Use the dynamic port. Console RDP needs the client to send the new pixel dimensions over RDP Display Control. It uses those dimensions directly, even when the client reports the same orientation angle for both sizes. A phone can report a different usable area after a turn because of its system bars.

- **Windows App on Android** — In the [Display settings](https://learn.microsoft.com/en-us/windows-app/display-settings), try **Match this device** and **Orientation → Auto-adjust**. Enable auto-rotate on the device. The app can rotate its own view without sending a new desktop size. Check the counters below to distinguish the two.
- **FreeRDP on Android** — Select **Fit screen** for the connection. The Android client requests an updated monitor layout when the device configuration changes.
- **Windows App on iPad** — The [iPad display settings](https://learn.microsoft.com/en-us/windows-app/display-settings) control the initial resolution and **Use Full Display**. During testing, Windows App opened Display Control but sent no new layout when the iPad turned. An updating-display message alone does not mean a resize was requested. If the image stretches, reconnect in the desired orientation.

## Phone sizes on X11

Console RDP tries the exact size first. For a temporary display mode, the width of the video signal must be a multiple of eight. In portrait, the server can rotate a landscape signal, so this rule applies to the phone’s **height**. When alignment is the only obstacle, Console RDP rounds that dimension down and centers the desktop in the requested frame. At most seven pixels of padding appear along one axis. Each desktop pixel maps to one RDP pixel.

For example, an iPhone can request **1004 × 1873**. With a compatible display, the server creates a 1872 × 1004 mode at 60 Hz and rotates it. The desktop is 1004 × 1872, and the iPhone receives 1004 × 1873 with a single black row at the bottom. If the display refuses the mode, the server restores the original desktop and scales it to fit.

## What changes locally

- **X11** uses RandR and a window manager supporting EWMH. The server looks for exact dimensions with a refresh rate close to the original and can create a temporary 60 Hz mode. The display may briefly blank during the switch. A second panel aligned below the right edge stays there and keeps its own mode and orientation.
- **Wayland** uses a temporary, separately approved output in your current session. Your physical monitor shows a live fullscreen copy with the cursor. Any bars needed to preserve the aspect ratio appear on that monitor. Closing the local copy can end the connection. Anyone at the computer can see your work.
- Floating windows move and scale with the usable work area. Tiled, maximized and fullscreen windows follow the window manager. Apps can impose minimum sizes or snap to character cells. GNOME with workspaces on the primary monitor shares the active workspace and leaves inactive workspaces in place.
- On clean disconnect, original floating windows return to their saved positions and sizes, including windows you moved remotely. New floating windows map back proportionally. Closed windows stay closed. After transport loss the layout is held for up to ten seconds for the same authenticated user. A regular connection restores the desktop first.

## Tiling with Muffin on X11

Snap a browser to the right half of the screen and two terminals to the top and bottom left corners. When the desktop resizes, the browser keeps half of the usable space and each terminal keeps a quarter. The desktop panel stays outside that space. Console RDP accounts for invisible window padding, such as a browser's drop shadow, when positioning the visible edges.

Console RDP detects the running Muffin window manager and reads its X11 tile constraints. This works across distributions without an extension or extra setup. Other X11 window managers keep their existing placement behavior.

- **Adjust a divider or snap a window to another edge.** Muffin keeps the new split and tile positions through later resizes and disconnect. This also applies to windows you snap during the session.
- **Drag an original tile free.** If you leave it floating, it returns to the area it occupied before the connection and stays floating.
- **Connect with a small screen.** If an app's minimum size prevents an exact split, the desktop keeps the requested resolution and Muffin adjusts the windows. A display mode the monitor cannot use can still trigger the usual fallback.

## Wayland approval

Select one named physical monitor during setup. Run `rdpctl dynamic yes` in that session. From an interactive SSH shell as the same user, you can also accept the offer to use a single verified active desktop. Approve window management and the separate virtual display **on the local desktop**, including remote control where offered. Allow the desktop to remember the selection. If access is revoked, repeat the command to grant it again. On desktops that cannot restore a virtual display grant, use the regular listener.

| Desktop | What to expect |
| --- | --- |
| GNOME | The command installs a per-user GNOME Shell extension. If Shell needs to discover it, log out, sign back in and repeat the command. Choose the virtual monitor in the desktop prompt. |
| KDE Plasma | Choose the virtual monitor in the portal. The selected [Plasma desktop and panels](#plasma-desktop-and-panels) follow your session. See [fixed-size virtual displays](#fixed-size-virtual-displays-on-kde-plasma) if approval succeeds but resizing fails. |
| Hyprland | Approve native input during setup. Use a numbered workspace, close special workspaces and unpin windows first. Select the temporary `CRDP-…` output in the additional screen picker. |

The helper uses Zenity or KDE's KDialog for local consent. GNOME and Plasma also need Python GObject bindings for Gio, PipeWire, and a portal with mapped keyboard and absolute pointer input through EIS. If recommended dependencies were skipped, install `python3-gi gir1.2-glib-2.0 zenity` on Debian or Ubuntu, or `python3-gobject-base zenity` on Fedora. Dynamic touch requires a compatible client, compositor and recent libei. Dynamic Wayland sessions disable the untargeted virtual pen. Hyprland uses keyboard and pointer only for input.

### Plasma desktop and panels

Plasma assigns desktops and panels by screen order. Moving application windows alone can leave you on a second desktop without your usual launcher, task manager or widgets.

Console RDP temporarily exchanges the selected monitor's place in KWin's screen order with the approved virtual display. Plasma moves the desktop and panels. Console RDP then fits applications into the space around the panels. The physical monitor keeps its resolution and shows a live copy. Disconnecting restores the screen order before applications move back.

The virtual display inherits the selected monitor's scale. For example, at 150% scaling, a 2752 × 2064 iPad connection uses about 1835 × 1376 logical pixels for desktop layout. The RDP image still has all 2752 × 2064 pixels. Pointer and touch input follow the scaled layout.

On a multi-monitor desktop, you get the panels belonging to the selected monitor. Console RDP leaves the other monitors in place. If it cannot verify the display identities and their order, it avoids rearranging them. The regular RDP port always uses the existing monitor directly.

### Fixed-size virtual displays on KDE Plasma

On Plasma systems such as KWin 6.6.7, the portal can grant a virtual display that initially offers only 1920 × 1080 through PipeWire. You can accept both dialogs and still see `Desktop approval unavailable` in older Console RDP versions. The extra listener opens only after the server checks that it can use the display and restore the desktop.

Starting in 0.6.5, Console RDP first asks PipeWire for the requested dimensions. If the stream starts at a fixed 1920 × 1080, it can ask KWin for a custom mode on **the approved virtual display only**. This leaves the physical monitor's mode alone. KWin must support custom modes and identify the new output unambiguously. Console RDP checks the resulting dimensions and input mapping and removes its temporary modes when the session ends.

If setup fails, check the service journal below for the failed step and use the regular RDP address. A successful setup can still leave a particular client size unavailable. In that case check `exact` and `reason` while connected to distinguish a native resize from a fitted picture.

## Check the result

```sh
rdpctl dynamic status --json
rdpctl watch
journalctl --user -u console-rdp.service -n 60
```

You can run `rdpctl dynamic status` over SSH as the desktop user, even if the shell has no `XDG_RUNTIME_DIR`. This reads the user service's management socket without prompting for desktop access. In JSON output, `enabled` means the preference is saved and `listening` means the extra port is open.

`exact` reports whether the desktop matches the requested size. On X11, `exact: false` with `reason: aligned` means the desktop resized successfully with a few pixels of padding. Compare `applied_width` and `applied_height` with `graphics_width` and `graphics_height` to see the difference. Check `requested_width`, `requested_height`, `resize_ms`, `pending` and `grace`. Optional [Prometheus metrics](../../telemetry/observability.md) include resize and restoration counters.

The listener accepts one display, 200–8192 pixels per side, even width and at most 16,777,216 pixels. If the desktop refuses a valid size, Console RDP restores the original layout and fits the picture inside the requested canvas. Bars can appear in this fallback. Pointer and touch coordinates follow the visible picture. An invalid size or an unavailable fit uses the regular display geometry. Check `reason` for `unsupported_size` or `provider_rejected`. A missing or ambiguous monitor, a refused mode or a revoked permission can prevent the change. If restoration itself fails, the server ends the attempt and keeps recovery state.

Private recovery files in `$XDG_RUNTIME_DIR` let the user service retry after a crash. If you see `restore_failed`, reconnect any missing displays, unlock locally if necessary, then restart `console-rdp.service` as your user. Inspect the journal before changing the layout again. Recovery is scoped to the original graphical session.

## X11 startup checks in 0.6.0

Some desktops put the saved monitor configuration back just after accepting a new mode. Console RDP checks for two matching reads 40 ms apart after the window manager settles. If the original layout returns during startup, it retries the same mode up to twice, after 80 ms and 160 ms. It rechecks ownership and the complete monitor configuration before each retry. Changing an output or moving another monitor stops retries.

Watch for `desktop reverted` in the user journal. A retry can still end with `exact: true`. If the original layout keeps coming back, the fitted fallback remains available. This includes legacy bitmap clients with a larger canvas than the captured desktop.

The isolated X11 test in [test_dynamic.py](../../server/shadow/X11/test/test_dynamic.py) takes `--settlement` to exercise a single rollback, repeated rollbacks and an independent monitor change. Add `--classic` to exercise legacy bitmap graphics. In a separate Windows App test, the desktop reverted once and the first retry matched the iPad's 2752×2064 request, including the capture and RDP image.

## Rotation diagnostics in 0.5.2

Run `rdpctl dynamic status --json` before and after rotating. Compare the following fields while connected.

| Field | Meaning |
| --- | --- |
| `layouts`, `duplicates` | Live layouts processed after grouping rapid changes, and how many reused the existing size. Both reset at connection. If `layouts` stays at zero, the server has processed no live resize. |
| `orientation` | Last valid angle from a live layout, or `null` when absent. Zero can accompany portrait coordinates. |
| `requested_width`, `requested_height` | Initial or last requested size in pixels. |
| `applied_width`, `applied_height` | Desktop size before alignment padding. If the server falls back to the original desktop, these fields include any padding configured for the regular port. |
| `graphics_width`, `graphics_height` | Size of the first frame sent for the last completed resize. They keep the previous size while output is suspended. |
| `pending`, `first_frame_ms` | A resize stays pending through the first repaint. The timer starts when the server begins applying the layout and ends when it sends that frame. It excludes the settling interval and client display time. |

For a temporary diagnostic run, set `FREERDP_SHADOW_ROTATION_TRACE=1` in the user service environment. The journal records Display Control setup, layout dimensions, angles and scale factors. Remove the setting after testing.

## Tested with 0.6.6

Windows App on an iPad connected to a running KWin 6.6.7 desktop at 2752 × 2064. The original Plasma desktop and bottom panel followed the connection at the physical monitor's 150% scale. The same Plasma desktop and panel IDs were present on the remote screen.

A Linux FreeRDP client exercised live transitions between 2752 × 2064 and 2064 × 2752 and between 1920 × 1080 and 2752 × 2064. Checks covered pointer positions near all four corners, full-resolution frames, panel space, scaling and the original output layout after disconnect. The physical display stayed at 3840 × 2160 throughout.

## Tested with 0.6.5

On Ubuntu 26.04 with KWin and the KDE portal at 6.6.7, a Linux FreeRDP client connected at 1600 × 1000 and completed two 2752 × 1976 → 1976 × 2752 → 2752 × 1976 cycles. A separate connection started at the portal's default 1920 × 1080, rotated to 1080 × 1920 and returned to landscape. KWin reported the requested sizes and the server sent a frame at each size. The physical monitor stayed at 3840 × 2160 with 150% scaling. On disconnect the temporary display disappeared and the original monitor layout matched the pre-test snapshot.

## Tested with 0.5.2

A Linux RDP client completed two 2752 × 1976 → 1976 × 2752 → 2752 × 1976 cycles on X11 and in Arch Linux VMs running Plasma 6.8.4, GNOME 51.2 and Hyprland 0.57.2. Checks covered asymmetric markers, a circle, clicks, keyboard input and restoration. X11 tests also exercised suspended output, classic RDP reactivation and fallback. A Linux test harness using FreeRDP’s native Android layout sender verified 2400 × 1080 → 1080 × 2400 → 2400 × 1080. Windows App on Android has not been tested on a device.

## Tested with 0.5.1

On Muffin 6.8.9, isolated tests covered side-by-side and stacked halves, four corners, all four arrangements of three tiles, 70/30 and 60/40 splits, and mixed window states. They checked native snap constraints and visible edges across landscape and portrait resizes, divider changes, detaching, minimum sizes and recovery after a crash.

A Linux FreeRDP client also exercised a physical 4K desktop with a 48-pixel panel. At 2752 × 1976, the two left tiles measured 1376 × 964 each and the right tile measured 1376 × 1928. The desktop returned to 3840 × 2160 at 240 Hz with all six managed windows, their stacking order, focus and the inverted secondary display restored.

## Tested with 0.5.0

Automated Linux FreeRDP connections exercised 2752 × 1976 → 1976 × 2752 → 2752 × 1976 on Cinnamon/X11, GNOME, Plasma and Hyprland VMs. Each test checked received pixels, pointer clicks, keyboard input and restoration. A physical X11 test used a depth-30 3840 × 2160 display at 240 Hz and an inverted 1920 × 480 panel. The main screen reached 2752 × 1976 at 59.97 Hz and returned to 240 Hz. Windows App on iPad was not used for these new resize tests.
