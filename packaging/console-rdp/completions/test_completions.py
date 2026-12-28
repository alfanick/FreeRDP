#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise real Tab completion with a disposable HOME, without running the tools."""

import os
from pathlib import Path
import pty
import re
import select
import shutil
import subprocess
import tempfile


ROOT = Path(__file__).resolve().parent
# Each prefix has a unique match. Empty results must stay incomplete.
CASES = {
    "console-rdp rea": "reauthorize",
    "console-rdp doc": "doctor",
    "console-rdp --ver": "--version",
    "console-rdp doctor --js": "--json",
    "console-rdp --json d": "doctor",
    "console-rdp setup --js": "",
    "rdp-location --ch": "--check",
    "rdp-location --hel": "--help",
    "rdp-location --check --ch": "",
    "rdpctl wa": "watch",
    "rdpctl codec def": "default",
    "rdpctl --json codec he": "hevc",
    "rdpctl predictive hi": "high",
    "rdpctl quality res": "responsive",
    "rdpctl fps au": "auto",
    "rdpctl bandwidth 250000": "250000",
    "rdpctl dynamic y": "yes",
    "rdpctl telemetry --json of": "off",
    "rdpctl dynamic yes --js": "--json",
    "rdpctl --json --js": "",
    "rdpctl dynamic yes sta": "",
    "console-rdp-web --mod": "--mode",
    "console-rdp-web --mode=web": "--mode=websocket",
    "console-rdp-web --mode=viewer-ws --pu": "--public",
    "console-rdp-web --fixed --ch": "--check",
    "console-rdp-web --mode ud": "udp",
    "console-rdp-web --log-level deb": "debug",
    "console-rdp-web --log-level=tr": "--log-level=trace",
    "console-rdp-web --public --mod": "--mode",
    "console-rdp-web --public --mode vi": "viewer-ws",
    "console-rdp-web --no-tailscale localhost:7443 --mode=vi": "--mode=viewer-ws",
    "console-rdp-web --no-tailscale=localhost:7443 --tls-cert samp": "sample.pem",
    "console-rdp-web --no-tailscale 127.0.0.1:3443 --tls-key=sam": "--tls-key=sample.pem",
    "console-rdp-web --no-tailscale 127.0.0.1:3443 --pu": "",
    "console-rdp-web --monitor 0 --conn": "",
    "console-rdp-web --connector=DP-1 --mon": "",
    "console-rdp-web --mode=udp --pub": "",
    "console-rdp-web --mode udp --no-tail": "",
    "console-rdp-web --public --mode ud": "",
    "console-rdp-web --public --mode=was": "",
    "console-rdp-web --public --no-tail": "",
    "console-rdp-web --loc": "",
}

# Ctrl-O captures and clears the editor buffer before the command can execute.
BASH = r"""
for file in "$COMPLETIONS"/bash/*; do source "$file"; done
capture() { printf 'match<%s>\n' "$READLINE_LINE"; READLINE_LINE=; READLINE_POINT=0; }
bind -x '"\C-o":capture'
"""
ZSH = r"""
fpath=("$COMPLETIONS/zsh" $fpath)
autoload -Uz compinit
compinit -i -D
capture() { print -r -- "match<$BUFFER>"; BUFFER=; zle reset-prompt; }
zle -N capture
bindkey '^O' capture
"""


def exercise_editor(shell, env):
    args = ["--noprofile", "--norc", "-i"] if shell == "bash" else ["-fi"]
    pid, fd = pty.fork()
    if pid == 0:
        os.execvpe(shell, [shell, *args], env)

    def read_until(pattern):
        output = b""
        while select.select([fd], [], [], 10)[0]:
            output += os.read(fd, 8192)
            if match := re.search(pattern, output):
                return match
        raise AssertionError((shell, "completion timed out", output[-500:]))

    try:
        init = BASH if shell == "bash" else ZSH
        os.write(fd, (init + "echo 'ready-'now\n").encode())
        read_until(rb"ready-now\r?\n")
        for line, expected in CASES.items():
            os.write(fd, line.encode() + b"\t\x0f")
            result = read_until(rb"match<([^\r\n]*)>").group(1).decode().rstrip(" =")
            wanted = line.rsplit(" ", 1)[0] + " " + expected if expected else line
            assert result == wanted, (shell, line, result, wanted)
    finally:
        os.close(fd)
        os.waitpid(pid, 0)


def exercise_fish(env):
    script = """
        for file in "$COMPLETIONS"/fish/*.fish
            source $file
        end
        for line in $argv
            echo (complete -C "$line" | string split -f 1 \\t)
        end
    """
    output = subprocess.check_output(
        ["fish", "--no-config", "-c", script, *CASES], env=env, text=True
    ).splitlines()
    assert len(output) == len(CASES), output
    for (line, expected), result in zip(CASES.items(), output):
        assert result == expected, ("fish", line, result, expected)


def main():
    with tempfile.TemporaryDirectory() as tmp:
        os.chdir(tmp)
        Path("sample.pem").touch()
        env = dict(
            HOME=tmp,
            INPUTRC="/dev/null",
            TERM="xterm",
            PATH=os.environ["PATH"],
            COMPLETIONS=str(ROOT),
            LC_ALL="C",
        )
        for shell in ("bash", "zsh", "fish"):
            if not shutil.which(shell):
                print(f"Skipping {shell} (not installed)")
                continue
            if shell == "fish":
                exercise_fish(env)
            else:
                exercise_editor(shell, env)
            print(f"{shell}: {len(CASES)} completion checks passed")


if __name__ == "__main__":
    main()
