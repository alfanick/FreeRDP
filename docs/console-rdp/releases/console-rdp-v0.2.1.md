# Console RDP 0.2.1

This patch fixes a drive shortcut that could stop working after a service restart. If an old FUSE mount returned “Transport endpoint is not connected”, `~/RDP-Drives` could still point at the previous session. The packaged service now checks for disconnected Console RDP mounts so the shortcut can reach the new session. Live mounts stay in place.

## Upgrade

**Finish file transfers and close files on redirected drives first.** Upgrade through APT or DNF. The package manager restarts running Console RDP services and disconnects clients. Your settings, password and certificate carry over.

Reconnect to the same desktop with storage sharing enabled. Open `~/RDP-Drives` again from your Linux home folder. An existing file manager tab may still point at the old mount.

The upstream base remains [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658). See the [installation guide](https://alfanick.github.io/FreeRDP/#install), [package verification instructions](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.2.1/docs/console-rdp/repositories.md) and [distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.2.1/packaging/console-rdp/NOTICE).
