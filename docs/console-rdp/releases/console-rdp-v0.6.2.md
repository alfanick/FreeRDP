# Console RDP 0.6.2

**Make better use of a phone screen on X11.** Dynamic Desktop can now handle sizes that previously left a full desktop scaled down between large black bars.

For example, when an iPhone requests **1004 × 1873**, a compatible X11 display can use a 1004 × 1872 desktop. The phone receives the full requested frame with one black row at the bottom. Text stays at native detail.

Console RDP still tries the exact size first. If a temporary mode needs a width divisible by eight, the server rounds down and adds up to seven pixels of padding along one axis. If the display rejects the mode, the server fits the original desktop inside the requested frame.

Use your existing dynamic port, usually 3390. Run `rdpctl dynamic status --json` to check the result. A successful resize with padding reports `reason: aligned` and `exact: false`.

[Dynamic Desktop guide](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.2/docs/console-rdp/dynamic.md) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.2/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.2/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
