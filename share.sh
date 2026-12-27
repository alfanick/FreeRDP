#!/usr/bin/env bash
# SPDX-License-Identifier: MIT
# Temporary Console RDP Web sharing. Adapted from setup.sh (see LICENSE.gpt-printer).
# Keep the entry point last so a truncated pipe cannot start a partial script.
share_main() {
    set -euo pipefail
    umask 077
    readonly fingerprint=F74988044310FCCBF47A968253D3BEA044B61822
    readonly version=0.7.2
    readonly releases=https://github.com/alfanick/FreeRDP/releases/download
    readonly product=console-rdp-v$version
    case ${1:-} in
        --version) echo "$version"; return ;;
        --help|-h)
            cat <<'HELP'
Usage: share.sh [--funnel] [--check] [--fixed] [--monitor INDEX | --connector NAME]
                [--mode auto|viewer-ws|viewer|wasm|udp|websocket] [--log-level LEVEL]
Share an existing X11 or Wayland desktop until Ctrl+C. Private Tailscale by default.
--funnel makes the link public for up to 30 minutes (viewer-ws only).
--check verifies the download and prerequisites without opening any listener.
--fixed keeps the current desktop size. Dynamic resizing is preferred by default.
Keep the four words private. Anyone with the link can control your desktop, sound and clipboard.
HELP
            return ;;
    esac
    fail() { echo "console-rdp-web: $*" >&2; exit 1; }
    if [[ -e /etc/NIXOS ]]; then
        fail "From the matching source checkout run nix run .#console-rdp-web on NixOS."
    fi
    (( EUID != 0 )) || fail "Run from your desktop terminal as a regular user."
    local backend=x11 session=${XDG_SESSION_TYPE:-}
    if [[ ${session,,} == wayland || ( ${session,,} != x11 && -n ${WAYLAND_DISPLAY:-} ) ]]; then
        backend=portal
    fi
    # Use only the packaged entry point, never a command found on PATH.
    readonly installed=/usr/lib
    local existing="$installed/console-rdp-web/console-rdp-web"
    if [[ -x $existing && -x $installed/console-rdp/$backend/shadow ]] &&
        [[ $("$existing" --version) == "$version" ]]; then
        exec "$existing" "$@"
    fi
    for tool in tailscale curl sha256sum awk mktemp gzip python3 ldd uname timeout getconf realpath ln mkdir rm; do
        command -v "$tool" >/dev/null || fail "Missing $tool. Install it first and retry."
    done
    command -v gpgv >/dev/null || command -v gpg >/dev/null ||
        fail "Missing gpgv or gpg. Install a signature verifier first."
    [[ -n ${XDG_RUNTIME_DIR:-} && -d $XDG_RUNTIME_DIR && -O $XDG_RUNTIME_DIR ]] ||
        fail "A local desktop with a private XDG_RUNTIME_DIR is required."
    [[ -n ${DISPLAY:-}${WAYLAND_DISPLAY:-} ]] || fail "Open a terminal on the desktop to share."
    python3 -I -c "import tarfile, lzma" || fail "Python 3 with standard XZ support is required."
    local arch suite tag file channel manifest
    arch=$(uname -m)
    [[ $arch == x86_64 || $arch == aarch64 ]] || fail "Unsupported architecture $arch."
    # Match the native repository lanes in console-rdp-setup.py.
    source /etc/os-release
    case "$ID:${VERSION_ID:-}" in
        ubuntu:24.04) suite=noble ;;
        ubuntu:26.04) suite=resolute ;;
        linuxmint:22|linuxmint:22.*) suite=noble ;;
        linuxmint:27|linuxmint:27.*) suite=resolute ;;
        debian:13) suite=trixie ;;
        raspbian:13) [[ $arch == aarch64 ]] || fail "Use 64-bit Raspberry Pi OS."; suite=trixie ;;
        fedora:44|fedora:45) suite=fc$VERSION_ID ;;
        arch:*|omarchy:*)
            [[ $arch == x86_64 ]] || fail "Arch and Omarchy require x86-64."
            suite=arch
            if [[ $ID == omarchy || -d /usr/share/omarchy/bin || -e /usr/bin/omarchy ]]; then
                channel=/usr/share/omarchy/bin/omarchy-channel-current
                [[ -x $channel && $(OMARCHY_PATH=/usr/share/omarchy PATH=/usr/share/omarchy/bin:$PATH timeout 10 "$channel") == stable ]] ||
                    fail "Only Omarchy stable is supported."
                suite=omarchy
            fi ;;
        *) fail "No binary bundle for $ID ${VERSION_ID:-}." ;;
    esac
    if [[ $ID == linuxmint && ${UBUNTU_CODENAME:-$suite} != "$suite" ]]; then
        fail "Unsupported Ubuntu base."
    fi
    [[ $(getconf LONG_BIT) == 64 ]] || fail "A 64-bit userspace is required."
    timeout 10 tailscale status --self --peers=false --json | python3 -I -c '
import json, sys
s = json.load(sys.stdin)
node = s.get("Self") or {}
sys.exit(0 if s.get("BackendState") == "Running" and node.get("DNSName") else 1)
' || fail "Start Tailscale and sign in before sharing."
    timeout 10 tailscale serve status --json >/dev/null || fail "Check Tailscale Serve access for this user."

    work=$(mktemp -d "${TMPDIR:-/tmp}/console-rdp-share.XXXXXXXX")
    work=$(realpath "$work")
    child=
    cleanup_share() {
        trap - EXIT
        trap '' HUP INT TERM
        if [[ -n $child ]]; then
            kill -TERM "$child" 2>/dev/null || :
            wait "$child" || :
        fi
        rm -rf -- "$work"
    }
    trap cleanup_share EXIT
    trap 'exit 129' HUP
    trap 'exit 130' INT
    trap 'exit 143' TERM
    cd "$work"
    fetch() {
        # One curl process per batch. Bound concurrency even for a cold
        # browser-side RDP launch, and retry transient missing CDN objects.
        curl -qfsSL --proto '=https' --proto-redir '=https' --parallel --parallel-max 3 \
            --fail-early --retry 2 --retry-all-errors --connect-timeout 10 --max-time 240 "$@" ||
            fail "Cannot fetch $product components. Check the network and release availability."
    }
    echo "Verifying Console RDP Web $version · $suite $arch…" >&2
    manifest=$releases/$product
    if [[ $suite == arch || $suite == omarchy ]]; then
        # The signed manifest tracks ABI rebuilds of this exact product.
        manifest="https://alfanick.github.io/FreeRDP/share/$version"
    fi
    fetch -o signing-key.asc "$releases/$product/signing-key.asc" \
          -o SHA256SUMS "$manifest/SHA256SUMS" -o SHA256SUMS.asc "$manifest/SHA256SUMS.asc"
    verify_release() {
        if command -v gpgv >/dev/null; then
            # Minimal APT desktops already have gpgv. It needs a binary
            # keyring, while the release carries an ASCII-armored key.
            python3 -I -c 'import base64, pathlib
header, body = pathlib.Path("signing-key.asc").read_text("ascii").split("\n\n", 1)
assert header.splitlines()[0] == "-----BEGIN PGP PUBLIC KEY BLOCK-----"
data, end = body.split("-----END PGP PUBLIC KEY BLOCK-----")
assert not end.strip()
pathlib.Path("release.gpg").write_bytes(base64.b64decode("".join(
    line for line in data.splitlines() if not line.startswith("=")), validate=True))' || return 1
            gpgv --homedir "$work" --keyring "$work/release.gpg" --status-fd 1 SHA256SUMS.asc SHA256SUMS
        else
            local gpg_cmd=(gpg --no-options --homedir "$work" --batch --quiet --no-auto-key-retrieve)
            "${gpg_cmd[@]}" --dearmor -o release.gpg signing-key.asc || return 1
            "${gpg_cmd[@]}" --no-default-keyring --keyring "$work/release.gpg" --status-fd 1 \
                --verify SHA256SUMS.asc SHA256SUMS
        fi
    }
    if ! verify_release 2>verify.log | awk -v pin="$fingerprint" '
        $2=="VALIDSIG" && $NF==pin {ok=1}
        $2~/^(REVKEYSIG|EXPKEYSIG|EXPSIG|KEYREVOKED|KEYEXPIRED)$/ {bad=1}
        END {exit !(ok && !bad)}'; then
        fail "Invalid release signature. Expected $fingerprint."
    fi
    local prefix=console-rdp-share-$version-$suite- suffix=-$arch-web.tar.xz revision
    file=$(awk -v p="$prefix" -v s="$suffix" 'index($2,p)==1 && substr($2,length($2)-length(s)+1)==s {
        print $2; n++ } END {exit n!=1}' SHA256SUMS) || fail "Expected one matching signed bundle."
    revision=${file#"$prefix"}
    revision=${revision%"$suffix"}
    [[ $revision =~ ^[1-9][0-9]*$ ]] || fail "Invalid packaging revision."
    tag=$product
    if [[ $revision != 1 ]]; then
        [[ $suite == arch || $suite == omarchy ]] || fail "Unexpected revision."
        tag=console-rdp-pacman-v$version-$revision
    fi
    local stem=$prefix$revision-$arch lib
    unpack() {
        local part asset
        local -a args=() names=()
        : > expected
        for part in "$@"; do
            asset=$stem-$part.tar.xz
            awk -v name="$asset" '$2==name {print $1 "  " name; n++} END {exit n!=1}' SHA256SUMS >> expected ||
                fail "Missing signed $part component."
            names+=("$asset")
            args+=(-o "$asset" "$releases/$tag/$asset")
        done
        fetch "${args[@]}"
        # No component is extracted until all selected downloads pass.
        sha256sum --check --strict --quiet expected || fail "Bundle verification failed."
        python3 -I -c 'import sys, tarfile
for name in sys.argv[1:]:
    with tarfile.open(name, "r:xz") as archive:
        archive.extractall(filter="data")' "${names[@]}"
        rm -- "${names[@]}"
    }
    # The default native gateway and WebRTC viewer both use only the small
    # tile and audio modules. Pull the full client only for browser-side RDP.
    local mode=auto previous="" arg
    for arg in "$@"; do
        case "$previous" in
            -mode|--mode) mode=$arg ;;
            *) case "$arg" in -mode=*|--mode=*) mode=${arg#*=} ;; esac ;;
        esac
        previous=$arg
    done
    # Let glibc check OS and CPU support. Older signed releases carry both
    # variants in one backend. An unknown loader always gets the safe build.
    local variant=$backend
    if [[ $arch == x86_64 ]] &&
       awk -v name="$stem-$backend-v4.tar.xz" '$2==name {ok=1} END {exit !ok}' SHA256SUMS &&
       LC_ALL=C ld.so --help 2>/dev/null | awk '$1=="x86-64-v4" && $2=="(supported," && $3=="searched)" {ok=1} END {exit !ok}'; then
        variant=$backend-v4
    fi
    local -a parts=(web)
    case $mode in
        wasm|udp|websocket) parts+=(wasm) ;;
    esac
    # If a local backend is present the signed hashes in web may save
    # the entire server download. Otherwise start both in parallel.
    if [[ ! -x $installed/console-rdp/$backend/shadow ]]; then parts+=("$variant"); fi
    unpack "${parts[@]}"
    gzip -dk console-rdp-web/dist/*.gz
    local launcher=$work/console-rdp-web/console-rdp-web
    [[ -x $launcher ]] || fail "Cannot execute from $work. Choose an executable TMPDIR."
    if [[ ! -x console-rdp/$backend/shadow ]]; then
        if (cd "$installed" && sha256sum --check --strict --status "$work/$backend.sha256" 2>/dev/null); then
            ln -s "$installed/console-rdp" console-rdp
            echo "Reusing the matching installed server." >&2
        else
            unpack "$variant"
        fi
    fi
    # Download a fallback only for an unresolved soname. Never replace a
    # working system library or fetch a URL supplied by the loader.
    mkdir fallback
    mapfile -t missing < <(LC_ALL=C ldd "console-rdp/$backend/shadow" console-rdp-web/web-native |
        awk '$2=="=>" && $3=="not" && $4=="found" && !seen[$1]++ {print $1}')
    local -a extras=() unavailable=()
    for lib in "${missing[@]}"; do
        if [[ $lib =~ ^lib(opus|uriparser|json-c)\.so\.[0-9.]+$ ]] &&
           awk -v name="$stem-$lib.tar.xz" '$2==name {ok=1} END {exit !ok}' SHA256SUMS; then
            extras+=("$lib")
        elif [[ ! -f support/resolve.py ]]; then
            unavailable+=("$lib")
        fi
    done
    if (( ${#unavailable[@]} )); then
        fail "Missing host libraries on $suite. Install their distribution packages and retry: ${unavailable[*]}"
    fi
    if (( ${#extras[@]} )); then
        unpack "${extras[@]}"
        for lib in "${extras[@]}"; do ln -s "../optional/$lib" "fallback/$lib"; done
    fi
    if [[ ${#missing[@]} -gt 0 && -f support/resolve.py ]]; then
        python3 -I -B support/resolve.py "console-rdp/$backend/shadow" console-rdp-web/web-native
    fi
    LD_LIBRARY_PATH="$work/fallback${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" "$launcher" "$@" </dev/null &
    child=$!
    local status=0
    wait "$child" || status=$?
    child=
    exit "$status"
}
share_main "$@"
