# Console RDP 0.4.1

**Setup now explains why Console RDP requires X11 on the standard Raspberry Pi OS desktop.** Stock labwc lacks the lock notifications Console RDP needs to stop sharing when the desktop locks. Setup leaves your desktop unchanged.

The [Raspberry Pi OS guide](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.4.1/docs/console-rdp/raspberry-pi.md) shows how to check for a 64-bit Trixie installation, switch to X11 with Openbox and connect. We tested desktop sharing under ARM64 emulation. Physical Pi hardware remains untested.

The website now links to the guide from the Raspberry Pi OS logo and keeps installation details in one place.

[Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.4.1/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.4.1/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
