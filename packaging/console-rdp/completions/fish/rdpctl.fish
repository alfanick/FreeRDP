# SPDX-License-Identifier: Apache-2.0
# Ignore --json in either position. Never query the current session on Tab.
function __console_rdpctl_value
    set -l words (commandline -opc)
    set -e words[1]
    set -l args (string match -rv '^-' -- $words)
    test (count $args) = 1; and test "$args[1]" = "$argv[1]"
end

complete -c rdpctl -f
complete -c rdpctl -s h -l help -d 'Show help'
complete -c rdpctl -l json -n 'not __fish_seen_argument -l json' -d 'Print JSON'
complete -c rdpctl -n __fish_use_subcommand -a status -d 'Show the current session'
complete -c rdpctl -n __fish_use_subcommand -a watch -d 'Follow session statistics'
complete -c rdpctl -n __fish_use_subcommand -a reset -d 'Reset live session overrides'
complete -c rdpctl -n __fish_use_subcommand -a codec -d 'Choose the codec preference for new connections'
complete -c rdpctl -n __fish_use_subcommand -a predictive -d 'Save and apply the predictive mode'
complete -c rdpctl -n __fish_use_subcommand -a quality -d 'Adjust the current session quality'
complete -c rdpctl -n __fish_use_subcommand -a bandwidth -d 'Set the session bandwidth ceiling in kbit/s'
complete -c rdpctl -n __fish_use_subcommand -a fps -d 'Set the target frame rate'
complete -c rdpctl -n __fish_use_subcommand -a dynamic -d 'Manage the client-sized desktop listener'
complete -c rdpctl -n __fish_use_subcommand -a telemetry -d 'Manage the Prometheus endpoint'
complete -c rdpctl -n '__console_rdpctl_value codec' -a 'auto hevc av1 off default'
complete -c rdpctl -n '__console_rdpctl_value predictive' -a 'auto off low medium high'
complete -c rdpctl -n '__console_rdpctl_value quality' -a 'auto responsive sharp'
complete -c rdpctl -n '__console_rdpctl_value bandwidth' -a '500 1000 2500 5000 10000 25000 50000 100000 250000 1000000' -d 'kbit/s (500 to 4294967)'
complete -c rdpctl -n '__console_rdpctl_value fps' -a 'auto 15 24 30 45 60' -d 'Target (auto or 1 to 60)'
complete -c rdpctl -n '__console_rdpctl_value dynamic' -a 'yes no status'
complete -c rdpctl -n '__console_rdpctl_value telemetry' -a 'on off status'
