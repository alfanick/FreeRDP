# Console RDP 0.8.3

Reconnecting with drive sharing enabled no longer leaves a `fusermount3`
helper and an open socket behind for every session. This fixes the
leftover-process warnings that could appear when restarting Console RDP
on X11 or Wayland.

After a server crash, the user service can now detach a disconnected
drive even when the `~/RDP-Drives` shortcut is disabled. Live mounts stay
in place. Your settings and credentials carry over without migration.

**Before upgrading**, finish file transfers and close files on redirected
drives. Upgrade the server, any installed Web client and desktop backend
packages together. Native package upgrades restart active user services.
Reconnect to the same desktop and relaunch any temporary Web shares.

Run `console-rdp --version` and, if installed, `console-rdp-web --version`.
Both should report `0.8.3`. To check drive sharing, connect with a shared
folder, disconnect and reconnect. Verify that the folder opens again.

[Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.8.3/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.8.3/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `6484471`](https://github.com/FreeRDP/FreeRDP/tree/6484471e5240988f2e3e29d040e5d2d0d60dee56) (`3.35.1-dev0`).
