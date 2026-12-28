# SPDX-License-Identifier: Apache-2.0
complete -c rdp-location -f
complete -c rdp-location -s h -l help -d 'Show help'
complete -c rdp-location -l check -n 'not __fish_seen_argument -l check' -d 'Request a fix without showing coordinates'
