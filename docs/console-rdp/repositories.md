# Verify and install Console RDP packages

The [interactive installer](install.md) sets up these repositories automatically. Use the manual method below if you want to check the release first or manage package sources yourself. Package installation alone leaves desktop sharing disabled for a new user.

Each DEB and RPM includes both X11 and Wayland backends. APT and DNF require a complete set of libraries for at least one backend. The interactive installer requests the libraries for the current desktop. On a manually installed system, `console-rdp setup` can add missing libraries if you switch desktop types. You do not need a second desktop environment.

Read the [package guide](packages.md) to inspect changes before upgrading, find offline manuals or consume release data in a monitoring tool.

## Check the signing key

Use a private temporary directory for the following commands. Compare the primary fingerprint with a trusted copy before installing the key. This repository also pins it in [setup.sh](../../setup.sh).

`F74988044310FCCBF47A968253D3BEA044B61822`

```bash
work=$(mktemp -d)
cd "$work"
base=https://alfanick.github.io/FreeRDP
curl -qfsSL --proto '=https' -o signing-key.asc "$base/signing-key.asc"
gpg --homedir "$work" --show-keys --fingerprint signing-key.asc
```

Expect exactly one primary key with the fingerprint above. Signing subkeys have their own fingerprints. Stop if the primary differs, extra keys appear or verification fails.

## Verify the bootstrap or release assets

To check the bootstrap independently, pick the desired version from [Console RDP releases](https://github.com/alfanick/FreeRDP/releases). The example uses 0.9.0. Choose a published tag when verifying an earlier build. Run this from the same temporary directory.

```bash
version=0.9.0
release="https://github.com/alfanick/FreeRDP/releases/download/console-rdp-v$version"
(
  set -euo pipefail
  for file in SHA256SUMS SHA256SUMS.asc setup.sh; do
    curl -qfsSL --proto '=https' -o "$file" "$release/$file"
  done
  gpg --homedir "$work" --dearmor -o release.gpg signing-key.asc
  gpg --homedir "$work" --batch --no-auto-key-retrieve --no-default-keyring \
    --keyring "$work/release.gpg" --status-fd=1 --verify SHA256SUMS.asc SHA256SUMS |
    awk '$2 == "VALIDSIG" && $NF == "F74988044310FCCBF47A968253D3BEA044B61822" {ok=1} END {exit !ok}'
  awk '$2 == "setup.sh" {print $1 "  setup.sh"; n++} END {exit n != 1}' SHA256SUMS |
    sha256sum --check --strict
)
```

Continue only if the commands succeeded and the checksum reports `setup.sh: OK`. Inspect the downloaded script and run `bash setup.sh` as your desktop user, or use the repository steps below. To verify another release asset, download it to the same directory, match its exact filename against the signed manifest and check the SHA-256 digest.

## Manual APT installation

Choose the entry matching the host's distribution. Mint tracks its Ubuntu base.

| Distribution | Suite |
| --- | --- |
| Ubuntu 24.04 or Mint 22.x | `noble` |
| Ubuntu 26.04 or Mint 27.x | `resolute` |
| Debian 13 or [Raspberry Pi OS Trixie](raspberry-pi.md) (64-bit X11) | `trixie` |

Run from the temporary directory with the verified key. Set `suite` to the value from the table. Inspect existing files with these names before replacing them.

```bash
suite=resolute
sudo install -Dm0644 signing-key.asc /etc/apt/keyrings/console-rdp.asc
cat > console-rdp.sources <<SOURCES
Types: deb
URIs: https://alfanick.github.io/FreeRDP/apt/$suite/
Suites: ./
Architectures: amd64 arm64
Signed-By: /etc/apt/keyrings/console-rdp.asc
SOURCES
sudo install -Dm0644 console-rdp.sources /etc/apt/sources.list.d/console-rdp.sources
sudo apt-get update && sudo apt-get --no-remove install console-rdp
```

APT checks the signed archive metadata using the specified key and verifies package digests against that metadata. See [Debian's guidance for third-party repositories](https://wiki.debian.org/DebianRepository/UseThirdParty).

## Manual DNF installation

Use `release=44` for Fedora 44 or `release=45` for Fedora 45. Leave the backslash before `$basearch` so DNF chooses the installed architecture. Inspect existing files with these names first.

```bash
release=45
sudo install -Dm0644 signing-key.asc /etc/pki/rpm-gpg/RPM-GPG-KEY-console-rdp
cat > console-rdp.repo <<REPO
[console-rdp]
name=Console RDP
baseurl=https://alfanick.github.io/FreeRDP/rpm/$release/\$basearch/
enabled=1
gpgcheck=1
repo_gpgcheck=1
gpgkey=file:///etc/pki/rpm-gpg/RPM-GPG-KEY-console-rdp
includepkgs=console-rdp
REPO
sudo install -Dm0644 console-rdp.repo /etc/yum.repos.d/console-rdp.repo
sudo dnf --refresh --setopt=obsoletes=False install console-rdp
```

Confirm the expected key when prompted. DNF verifies repository metadata and package signatures. Stop if the transaction proposes removing another RDP client, server or media library.

## Enable, update or remove

Run `console-rdp setup` in your graphical session to configure and start sharing. Your package manager handles future updates. Follow the [removal instructions](install.md#removal) to disable the user service and remove the repository.

**Starting with 0.2.0, upgrades restart running Console RDP user services.** Finish file transfers before updating. Connected clients must reconnect. Stopped units stay stopped. The APT hook skips a reinstall of the same version. Fedora’s systemd RPM integration can restart an active unit on an explicit reinstall as well. See [upgrading](install.md#upgrading) for service checks.

Each product release includes the matching source and dependency inventories. See the [source license](../../LICENSE) and [distribution notices](../../packaging/console-rdp/NOTICE) for terms covering the binaries, FFmpeg linkage and individual components.

## Arch Linux and Omarchy stable

Use the [verified installer](../../setup.sh) on x86-64. Arch and Omarchy use separate binary builds because their system libraries can differ. Setup adds one include to `/etc/pacman.conf` pointing to `/etc/pacman.d/console-rdp.conf`. The server is `https://alfanick.github.io/FreeRDP/pacman/arch/$arch` on Arch and `https://alfanick.github.io/FreeRDP/pacman/omarchy/$arch` on Omarchy stable. Both require trusted signatures on the repository database and packages. Other Omarchy channels and Arch Linux ARM are unsupported.

Setup verifies the primary fingerprint above, saves the key at `/etc/pacman.d/console-rdp.asc` and locally signs a new key in the system pacman keyring. Pacman trusts this key system-wide. If another administrator already installed the key, setup leaves its trust and ownership unchanged. On Omarchy the installer offers the stable repository through the `pre-refresh-pacman.d/console-rdp` hook when the distribution rewrites its configuration.

The base package `console-rdp` supplies the launcher and service. Install **at least one** matching `console-rdp-x11` or `console-rdp-wayland` backend. Both can coexist. Setup requests one for the active desktop and updates any already installed backend to the same revision. It refreshes only the project index. Use your normal system update for regular upgrades, including signed packaging revisions for library changes.

```bash
pacman -Si console-rdp/console-rdp
pacman -Q | grep '^console-rdp'
console-rdp doctor
```

## NixOS 26.11

Use [the dedicated user profile or the NixOS module](../../nix/README.md). The bootstrap verifies the signed source archive and builds with the locked Nix inputs. Profile updates use the latest installer. Module updates follow the system flake.
