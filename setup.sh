#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Adapted from GPT Printer, Copyright (c) 2026 Amadeus Juskowiak.
# Run from a terminal as the desktop user. All interactive input comes from /dev/tty.
# SPDX-License-Identifier: MIT
# Embedded in setup.sh. Use only the signed source archive and its locked inputs.
console_rdp_nix() (
    set -euo pipefail
    umask 077
    profile="$HOME/.local/state/console-rdp/profile"
    entry="$profile/bin/console-rdp"
    case ${1:-setup} in
        setup|doctor|-h|--help|uninstall|password|status|reauthorize) ;;
        *) echo 'Usage: setup.sh [setup|doctor [--json]|password|status|reauthorize|uninstall]' >&2; exit 2 ;;
    esac
    if [[ -e /etc/console-rdp/module ]]; then
        entry=/run/current-system/sw/bin/console-rdp
        echo 'Console RDP is managed by your NixOS configuration. Update it with nixos-rebuild.' >&2
    elif [[ ${1:-setup} == setup || ! -x $entry ]]; then
        if [[ ${1:-setup} != setup && ${1:-setup} != doctor && ${1:-setup} != --help && ${1:-setup} != -h ]]; then
            echo 'Console RDP is not installed for this user. Run setup first.' >&2
            exit 1
        fi
        if (( EUID == 0 )); then
            echo 'Run setup as your regular desktop user.' >&2
            exit 1
        fi
        case $(uname -m) in x86_64|aarch64) ;; *) echo 'NixOS requires x86-64 or ARM64.' >&2; exit 1 ;; esac
        if [[ ! -e /etc/NIXOS || ! -r /etc/os-release ]] ||
            ! grep -Eq '^VERSION_ID="?26\.11"?$' /etc/os-release; then
            echo 'This release supports NixOS 26.11.' >&2
            exit 1
        fi
        cmd=(nix --extra-experimental-features 'nix-command flakes')
        # Use Nix only for absent verification tools. This revision matches flake.lock.
        tools=()
        pinned=github:NixOS/nixpkgs/a70507a5bf7d2cf17e49402ec3da4471a4d2867d
        for spec in curl:curl gpg:gnupg awk:gawk sha256sum:coreutils tar:gnutar gzip:gzip; do
            if ! command -v "${spec%:*}" >/dev/null; then tools+=("$pinned#${spec#*:}"); fi
        done
        if (( ${#tools[@]} )); then
            PATH=$("${cmd[@]}" shell "${tools[@]}" --command printenv PATH)
            export PATH
        fi
        work=$(mktemp -d)
        trap 'rm -rf -- "$work"' EXIT
        (
            cd "$work"
            file="console-rdp-$version.tar.gz"
            echo "Verifying Console RDP $version source for NixOS…" >&2
            for asset in signing-key.asc SHA256SUMS SHA256SUMS.asc "$file"; do
                curl -qfsSL --proto '=https' --proto-redir '=https' --retry 3 \
                    --connect-timeout 10 --max-time 240 -o "$asset" "$base/$asset"
            done
            gpg_cmd=(gpg --no-options --homedir "$PWD" --batch --quiet --no-auto-key-retrieve)
            "${gpg_cmd[@]}" --dearmor -o release.gpg signing-key.asc
            gpg_cmd+=(--no-default-keyring --keyring "$PWD/release.gpg")
            if ! "${gpg_cmd[@]}" --status-fd 1 --verify SHA256SUMS.asc SHA256SUMS 2>verify.log |
                awk -v pin="$fingerprint" '$2=="VALIDSIG" && $NF==pin {ok=1} END {exit !ok}'; then
                echo "Invalid release signature. Expected key $fingerprint." >&2
                exit 1
            fi
            awk -v file="$file" '$2==file {print $1 "  " file; n++} END {exit n!=1}' SHA256SUMS |
                sha256sum --check --strict --quiet
            tar -xzf "$file"
            test -s "console-rdp-$version/flake.lock"
        ) </dev/null
        build=("${cmd[@]}" build --no-link --no-update-lock-file --no-write-lock-file
               "path:$work/console-rdp-$version#console-rdp")
        if [[ ${1:-setup} == setup ]]; then
            mkdir -p "${profile%/*}"
            "${build[@]}" --profile "$profile" </dev/null
        else
            result=$("${build[@]}" --print-out-paths </dev/null)
            entry="$result/bin/console-rdp"
        fi
    fi
    case ${1:-setup} in
        doctor|-h|--help) "$entry" "$@" </dev/null ;;
        *) "$entry" "$@" </dev/tty ;;
    esac
)

console_rdp_setup() (
    set -euo pipefail
    umask 077
    readonly fingerprint=F74988044310FCCBF47A968253D3BEA044B61822
    readonly version=0.8.1
    if [[ ${1:-} == --version ]]; then
        printf '%s\n' "$version"
        exit
    fi
    readonly base="https://github.com/alfanick/FreeRDP/releases/download/console-rdp-v$version"
    if [[ -e /etc/NIXOS ]]; then
        console_rdp_nix "$@"
        exit
    fi
    PATH=/usr/bin:/usr/sbin:/bin:/sbin
    export PATH
    if [[ ${1:-setup} == setup && -x /usr/bin/pacman && -f /etc/arch-release && $EUID != 0 ]]; then
        missing=()
        for spec in curl:curl gpg:gnupg awk:gawk sha256sum:coreutils /usr/bin/python3:python; do
            command -v "${spec%:*}" >/dev/null || missing+=("${spec#*:}")
        done
        if (( ${#missing[@]} )); then
            printf 'Install missing setup tools with pacman (%s)? [y/N] ' "${missing[*]}" >&2
            read -r answer </dev/tty
            case $answer in
                y|Y|yes|YES) sudo pacman -S --needed -- "${missing[@]}" </dev/tty ;;
                *) echo "Install the missing tools before running setup." >&2; exit 1 ;;
            esac
        fi
    fi
    for tool in curl gpg awk sha256sum mktemp /usr/bin/python3; do
        command -v "$tool" >/dev/null || {
            echo "Console RDP needs $tool. Install it with your package manager first." >&2
            exit 1
        }
    done
    work=$(mktemp -d)
    trap 'rm -rf -- "$work"' EXIT
    (
        cd "$work"
        echo "Verifying the Console RDP $version installer…" >&2
        for asset in signing-key.asc SHA256SUMS SHA256SUMS.asc console-rdp-setup.py; do
            curl -qfsSL --proto '=https' --proto-redir '=https' --retry 3 \
                --connect-timeout 10 --max-time 60 -o "$asset" "$base/$asset"
        done
        gpg_cmd=(gpg --no-options --homedir "$PWD" --batch --quiet --no-auto-key-retrieve)
        "${gpg_cmd[@]}" --dearmor -o release.gpg signing-key.asc
        gpg_cmd+=(--no-default-keyring --keyring "$PWD/release.gpg")
        if ! "${gpg_cmd[@]}" --status-fd 1 --verify SHA256SUMS.asc SHA256SUMS 2>verify.log |
            awk -v pin="$fingerprint" '$2=="VALIDSIG" && $NF==pin {ok=1} END {exit !ok}'; then
            echo "Invalid release signature. Expected key $fingerprint." >&2
            exit 1
        fi
        awk '$2=="console-rdp-setup.py" {print $1 "  console-rdp-setup.py"; n++} END {exit n!=1}' SHA256SUMS |
            sha256sum --check --strict --quiet
    ) </dev/null
    case ${1:-setup} in
        doctor|-h|--help) /usr/bin/python3 -I "$work/console-rdp-setup.py" "$@" </dev/null ;;
        setup|uninstall|password|status|reauthorize)
            if ! { exec 3</dev/tty; } 2>/dev/null; then
                echo "Run setup from a desktop terminal to review the changes." >&2
                exit 1
            fi
            /usr/bin/python3 -I "$work/console-rdp-setup.py" "$@" <&3 3<&-
            ;;
        *) echo 'Usage: setup.sh [setup|doctor [--json]|password|status|reauthorize|uninstall]' >&2; exit 2 ;;
    esac
)
console_rdp_setup "$@"
