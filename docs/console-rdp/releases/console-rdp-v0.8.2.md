# Console RDP 0.8.2

Console RDP now groups the chunks of a large virtual channel message into
one buffered TCP write. This reduces the number of writes for transfers
such as pasting a large image. Your settings, credentials, ports and
default graphics profile stay the same. No migration is required.

- Optional AVC444 and AVC444v2 sessions use FreeRDP's updated handling of
  frames where only the color changes. Console RDP continues to count the
  encoded bytes in its live session statistics.
- WinPR advertises a larger maximum token size for Negotiate authentication.

**Before upgrading**, finish file transfers. Upgrade the server, any installed
Web client and desktop backend packages together. Native package upgrades
restart active user services. Reconnect to the same desktop and relaunch
any temporary Web shares.

Run `console-rdp --version` and, if installed, `console-rdp-web --version`.
Both should report `0.8.2`. Check the installation with `console-rdp doctor --json`
and the connected session with `rdpctl status`.

[Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.8.2/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.8.2/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `6484471`](https://github.com/FreeRDP/FreeRDP/tree/6484471e5240988f2e3e29d040e5d2d0d60dee56) (`3.35.1-dev0`).
