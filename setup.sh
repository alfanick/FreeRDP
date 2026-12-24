#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Adapted from GPT Printer, Copyright (c) 2026 Amadeus Juskowiak.
# Run from a terminal as the desktop user. All interactive input comes from /dev/tty.
console_rdp_setup() (
    set -euo pipefail
    umask 077
    PATH=/usr/bin:/usr/sbin:/bin:/sbin
    export PATH
    readonly fingerprint=F74988044310FCCBF47A968253D3BEA044B61822
    readonly version=0.3.1
    readonly base="https://github.com/alfanick/FreeRDP/releases/download/console-rdp-v$version"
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
