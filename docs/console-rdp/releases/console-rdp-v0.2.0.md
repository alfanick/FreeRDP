# Console RDP 0.2.0

**Finish file transfers before upgrading.** APT and DNF restart running Console RDP user services during the upgrade. Remote clients disconnect. Reconnect to the same Linux X11 desktop afterward. Stopped services stay stopped. Existing settings, RDP passwords and certificates carry over from 0.1.0.

## What changed

- The server now builds on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658) (`3.35.1-dev0`). Console RDP uses upstream’s reliable UDP tunnels and Soft-Sync. It keeps the selected interface, checks the TCP peer’s address, and moves graphics and eligible media channels. A failed setup stays on TCP. A lost tunnel after migration can require a reconnect, with TCP preferred for that peer for 30 seconds.
- Adaptive graphics still target 30 fps in motion, allow faster delivery up to 60 fps and restore detail when motion stops. Resolution stays fixed. Depth-30 X11 capture leaves your monitor settings unchanged.
- Experimental HEVC420 and AV1 are available on compatible clients. They are off by default, including on upgrades. VAAPI HEVC encoding was tested with a Linux FreeRDP client. AV1 uses libaom in software. In a direct PC test with both experiments enabled, Windows App on iPad offered neither codec and used Progressive over TCP.
- `rdpctl status --json` reports the requested and negotiated codecs, active encoder, graphics capabilities and fallback reason. The system FreeRDP and Remmina installations remain separate.

## Try a codec

Run `rdpctl codec auto` locally and reconnect. Automatic selection tries HEVC420, AV1 and then standard AVC or tile graphics in that order. You can also request `hevc`, `av1` or `off`. The override lasts until logout or `rdpctl codec default`. Use `console-rdp setup` to save a preference in `~/.config/console-rdp/performance.conf`.

## Install and verify

[Install on Linux](https://alfanick.github.io/FreeRDP/#install) or [verify the signed packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.2.0/docs/console-rdp/repositories.md). Use a private network and verify the certificate before trusting it. A first installation requires a logged-in X11 desktop and per-user setup.

The [comparison](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.2.0/docs/console-rdp/compare.md) distinguishes the fork’s X11 integration from upstream features and labels the earlier 0.1.0 iPad measurements. Review the [distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.2.0/packaging/console-rdp/NOTICE) alongside the source archive and dependency inventories.
