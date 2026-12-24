#!/bin/bash
# SPDX-License-Identifier: Apache-2.0
# Use two disposable X servers already connected by RDP with clipboard enabled.
# This replaces the contents of both test clipboards.
set -eu

if [[ $# != 2 || ! $1 =~ ^:[0-9]+$ || ! $2 =~ ^:[0-9]+$ || $1 == "$2" ]]; then
    echo "Usage: $0 :server-display :client-display (two distinct test X servers)" >&2
    exit 2
fi
for command in xclip timeout xdpyinfo; do
    command -v "$command" >/dev/null || { echo "Missing $command" >&2; exit 1; }
done
for display in "$@"; do
    DISPLAY="$display" xdpyinfo >/dev/null || exit 1
done

# Track foreground selection owners so an interrupted test leaves no helper.
owner=
cleanup() {
    if [[ -n "$owner" ]]; then
        kill "$owner" 2>/dev/null || true
        wait "$owner" 2>/dev/null || true
        owner=
    fi
}
trap cleanup EXIT

transfer() {
    local from="$1" to="$2" payload="$3" result
    cleanup
    DISPLAY="$from" xclip -quiet -selection clipboard -in < <(printf '%s' "$payload") 2>/dev/null &
    owner=$!
    for ((attempt=0; attempt<30; attempt++)); do
        sleep 0.1
        if result=$(DISPLAY="$to" timeout 2 xclip -out -selection clipboard 2>/dev/null) &&
            [[ "$result" == "$payload" ]]; then
            echo "PASS Unicode clipboard $from -> $to"
            return 0
        fi
    done
    echo "FAIL Unicode clipboard $from -> $to" >&2
    exit 1
}

for round in 1 2; do
    transfer "$1" "$2" "$round"$' from host\nCześć 🌍 世界'
    transfer "$2" "$1" "$round"$' from client\nMünchen ☕ 你好'
done
