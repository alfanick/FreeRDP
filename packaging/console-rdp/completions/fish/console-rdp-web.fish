# SPDX-License-Identifier: Apache-2.0
# Fish 3.7's __fish_seen_argument misses long options written as --key=value.
function __console_rdp_web_seen
    for word in (commandline -opc)
        if contains -- (string replace -r '=.*$' '' -- "$word") $argv
            return 0
        end
    end
    return 1
end

# Public and direct shares support only the native WebSocket viewer.
function __console_rdp_web_private_mode
    set -l previous
    for word in (commandline -opc)
        if test "$previous" = --mode; or string match -q -- '--mode=*' "$word"
            set -l mode (string replace -r '^--mode=' '' -- "$word")
            not contains -- "$mode" auto viewer-ws
            return
        end
        set previous "$word"
    end
    return 1
end

complete -c console-rdp-web -f
complete -c console-rdp-web -s h -l help -d 'Show help'
complete -c console-rdp-web -l version -d 'Show the package version'
complete -c console-rdp-web -l check -n 'not __console_rdp_web_seen --check' -d 'Check prerequisites without sharing'
complete -c console-rdp-web -l fixed -n 'not __console_rdp_web_seen --fixed' -d 'Keep the existing desktop size'
complete -c console-rdp-web -l monitor -n 'not __console_rdp_web_seen --monitor --connector' -x -d 'X11 monitor index, starting at 0'
complete -c console-rdp-web -l connector -n 'not __console_rdp_web_seen --monitor --connector' -x -d 'Wayland connector name'
complete -c console-rdp-web -l log-level -n 'not __console_rdp_web_seen --log-level; or __fish_prev_arg_in --log-level' -x -a 'error warn info debug trace' -d 'Enable diagnostics'
set -l mode 'not __console_rdp_web_seen --mode; or __fish_prev_arg_in --mode'
complete -c console-rdp-web -l mode -n "$mode" -x -a 'auto viewer-ws' -d 'Select browser transport and client'
complete -c console-rdp-web -l mode -n "begin; $mode; end; and not __console_rdp_web_seen --public --no-tailscale --tls-key --tls-cert" -x -a 'viewer wasm udp websocket'

set -l network 'not __console_rdp_web_seen --public --no-tailscale; and not __console_rdp_web_private_mode'
complete -c console-rdp-web -l public -n "$network; and not __console_rdp_web_seen --tls-cert --tls-key" -d 'Share publicly for up to 30 minutes via Tailscale Funnel'
complete -c console-rdp-web -l no-tailscale -n "$network" -x -d 'Bind directly over HTTPS using IP:PORT or DOMAIN:PORT'
set -l tls '__console_rdp_web_seen --no-tailscale --tls-cert --tls-key; and not __console_rdp_web_seen --public'
complete -c console-rdp-web -l tls-cert -n "$tls; and not __console_rdp_web_seen --tls-cert; or __fish_prev_arg_in --tls-cert" -rF -d 'PEM certificate chain for direct HTTPS'
complete -c console-rdp-web -l tls-key -n "$tls; and not __console_rdp_web_seen --tls-key; or __fish_prev_arg_in --tls-key" -rF -d 'PEM private key for direct HTTPS'
