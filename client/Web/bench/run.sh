#!/usr/bin/env bash
# SPDX-License-Identifier: Apache-2.0
# Use the baseline build and Xvfb described in native.md. Never targets a
# running desktop. Chromium is sandboxed by the harness's isolated netns.
set -euo pipefail
cd "$(dirname "$0")/../../.."
umask 077
out="$PWD/build-web"
baseline="${WEB_BASELINE:-$out/native/baseline}"
export WEB_CHROME="${WEB_CHROME:-chromium}"
test -x "$baseline/server/shadow/cli/freerdp-shadow-cli"
command -v "$WEB_CHROME" >/dev/null
command -v Xvfb >/dev/null
./run_web --build-only
(cd client/Web/relay && go test -c -o "$out/bench-relay")
export LD_LIBRARY_PATH="$(find "$baseline" -name '*.so.3' -printf '%h:' | sed 's/:$//')"
mkdir -p "$out/results"
manifest=$(mktemp "$out/attempts.XXXXXXXX")
echo "Attempt manifest $manifest"
failures=0
if (( !$# )); then set -- viewer-ws viewer websocket stream auto; fi
for mode in "$@"; do
    case "$mode" in
        viewer|viewer-ws|websocket|stream|auto) ;;
        *) echo "Invalid mode $mode" >&2; exit 2 ;;
    esac
    for link in lan 5g unstable; do
        for ((n=1; n<=${TRIALS:-3}; ++n)); do
            trial="${manifest##*.}-$n"
            stem="$out/results/$mode-$link-$trial"
            rc=0
            WEB_MODE="$mode" python3 -B client/Web/bench/browser.py "$baseline" \
                --size 1280x720 --depth 24 --codec avc420 --udp --kbps 250000 \
                --mode auto --keys 32 --seconds 6 --scenes mixed scroll video image \
                --link "$link" --samples "$stem-samples.csv" >"$stem.csv" 2>"$stem.log" || rc=$?
            echo "$mode $link $trial rc=$rc" | tee -a "$manifest"
            if (( rc )); then failures=1; fi
        done
    done
done
exit "$failures"
