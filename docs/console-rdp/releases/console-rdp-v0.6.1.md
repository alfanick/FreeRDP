# Console RDP 0.6.1

**Give fast connections more bandwidth.** You can now set the adaptive graphics ceiling above 100 Mbps. New installations default to 100 Mbps. Upgrades preserve the limit in your existing configuration.

Run `rdpctl bandwidth 250000` during a session to allow up to 250 Mbps. Check `rdpctl status` to compare the ceiling with the current target and actual send rate. The server still reduces its target as the connection slows.

To use the same ceiling across connections, set `FREERDP_SHADOW_KBPS=250000` in `~/.config/console-rdp/performance.conf` and restart the user service with `systemctl --user restart console-rdp.service` when you are ready to reconnect.

[Adaptive graphics guide](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.1/docs/console-rdp/adaptive-graphics.md) · [Install Console RDP](https://alfanick.github.io/FreeRDP/#install) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.1/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.6.1/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
