# Inspect a Console RDP package or update

`console-rdp` shares the current Linux desktop. The optional `console-rdp-web`
adds temporary browser sharing. Installing a package alone does not enable a
listener. The [installer](install.md) configures the server for one desktop user.

## Before an upgrade

Check the candidate version and read the changes. Upgrade the server, Web
and any installed Arch or Omarchy backends together. Web requires the matching
server revision. A packaging rebuild can change that revision without changing
the product version.

| Package manager | Inspect package | Read changes |
| --- | --- | --- |
| APT | `apt show console-rdp` | `apt changelog console-rdp` for the candidate |
| DNF | `dnf info console-rdp` | `rpm -q --changelog console-rdp` for the installed RPM or `rpm -qp --changelog FILE.rpm` for a download |
| pacman | `pacman -Si console-rdp` | `pacman -Qc console-rdp` for the installed package |
| Nix | `nix eval --json .#console-rdp.meta` in a pinned checkout | Follow `meta.changelog` or open the packaged history |

Substitute `console-rdp-web` to inspect the browser package. APT uses a shared
source changelog for both packages. Pacman shows one short summary per package.
Its full descriptions are also available in the packaged AppStream and JSON files.

Native package upgrades request a restart of active user services. A restart
disconnects the client and interrupts transfers. Finish transfers before
upgrading, then reconnect to the existing desktop. Stopped services stay
stopped. Relaunch temporary Web shares to use the new binaries. For a rollback,
use matching revisions of all the installed components. On NixOS use the
[flake and system generation](../../nix/README.md).

Run these checks as the desktop user after an upgrade.

```sh
console-rdp --version
console-rdp doctor --json
rdpctl status
# If Web is installed
console-rdp-web --version
```

## Offline reference

| Manual | Contents |
| --- | --- |
| `man console-rdp` | Setup, desktop approval, service lifecycle, diagnostics and removal |
| `man 5 console-rdp.conf` | Network, desktop, devices, credentials and tuning files |
| `man rdpctl` | Live controls, persistent preferences, Dynamic Desktop and Prometheus |
| `man rdp-location` | Request a location fix, check availability and handle errors |
| `man console-rdp-web` | Share links, access, transports, display options and troubleshooting |

The packages install Bash, Zsh and Fish completions for their own commands.
Start a new shell with its usual completion support enabled. Try completing
`rdpctl predictive ` or `console-rdp-web --mode `. Completion does not contact
a running desktop or request access to devices.

Look under `/usr/share/doc/console-rdp/` and `/usr/share/doc/console-rdp-web/`
for the README, full Markdown changelog, license texts, notices and
`update.json`. The Web changelog starts with the first packaged Web release.
Release links in the installed READMEs point to the matching source tag.
RPM and pacman also put license files under `/usr/share/licenses/`. Nix uses
the corresponding directories below the package output. Minimal images and
local package manager rules can omit documentation. Temporary `share.sh`
downloads keep notices and skip installed manuals and changelogs.

## Monitoring Hub and other update readers

Use package manager versions for update detection and the release notes for
what changed. The existing Monitoring Hub APT reader checks versions and
holds. Reading the additional JSON requires a separate integration. For a
GitHub releases reader, use repository `alfanick/FreeRDP` with the tag pattern
`^console-rdp-v([0-9]+[.][0-9]+[.][0-9]+)$`. This excludes upstream FreeRDP
tags and pacman-only rebuilds.

The native packages and Nix ship the same JSON report for each product release.
For a machine without Web installed, this example shows what the installed
server provides and the changes for that release.

```sh
jq 'select(.schema == 1) | {version, upstream, release, upgrade,
    server: .packages["console-rdp"].summary, current: .releases[0]}' \
    /usr/share/doc/console-rdp/update.json
```

For the newest published report, read
`https://alfanick.github.io/FreeRDP/updates/latest.json`. For a specific
candidate use the GitHub release asset `console-rdp-VERSION-update.json` from
tag `console-rdp-vVERSION`. Older releases may lack this asset. Use the
[release verification steps](repositories.md#verify-the-bootstrap-or-release-assets)
to check its exact filename and digest against the signed `SHA256SUMS`.
The Pages copy is a convenience for discovery. Compare it to the verified
asset before trusting it. Check the expected version independently.

| Schema 1 field | Meaning |
| --- | --- |
| `version`, `tag`, `release`, `source`, `checksums` | Product version and matching GitHub links |
| `upstream` | FreeRDP base version and full source revision |
| `packages`, `pacman_backends` | Available components, descriptions, contact, SPDX expressions and commands |
| `upgrade` | Revision matching, service names, restart behavior, possible disruption and verification steps |
| `releases[]` | Newest first, with version, date, concise changes and full notes. An optional `migration` array lists actions for that release |

Compare versions numerically and include all releases newer than the installed
version up to the candidate. A missing migration field means no instructions
were recorded. Treat text and example commands as information for a human.
The report lists available features and cannot tell whether a host has an
active session. For live state use the [optional exporter](../../telemetry/observability.md).
For binary and dependency details use the matching distribution and CPU's
CycloneDX `.cdx.json` release inventory.
