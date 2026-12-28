# Console RDP 0.8.1

This update adds offline manuals, shell completions and upgrade information for
Console RDP and Console RDP Web. Existing configuration, credentials, listening
ports and telemetry stay unchanged. No configuration migration is required.

**Upgrade impact.** Upgrade the server and any installed Web and desktop backend
packages together. Native package upgrades restart active user services.
Finish transfers first and reconnect to the same desktop afterwards. Relaunch
temporary Web shares to pick up the new client. To roll back, select the
previous matching set of packages.

- Run `console-rdp --version`, `console-rdp doctor --json` and `rdpctl status`
  to check the installation. With Web installed, compare `console-rdp-web --version`.
- Use `man console-rdp`, `man 5 console-rdp.conf`, `man rdpctl`, `man rdp-location`
  or `man console-rdp-web`. Bash, Zsh and Fish can complete options and values.
- Inspect changes with `apt changelog console-rdp`, `rpm -q --changelog console-rdp`
  or `pacman -Qc console-rdp`. Each package includes its README, license and release history.
- Update readers can use the release JSON in the signed checksum manifest,
  AppStream metadata and the distribution-specific CycloneDX inventories.

[Package details and update data](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.8.1/docs/console-rdp/packages.md) · [Verify packages](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.8.1/docs/console-rdp/repositories.md) · [Distribution notices](https://github.com/alfanick/FreeRDP/blob/console-rdp-v0.8.1/packaging/console-rdp/NOTICE)

Built on [FreeRDP master at `8f9b706`](https://github.com/FreeRDP/FreeRDP/tree/8f9b706b36396b012128da5f82bdd4ef53b8a658).
