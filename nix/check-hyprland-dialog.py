# SPDX-License-Identifier: Apache-2.0
"""Identify a focused Zenity prompt inside the disposable Hyprland test VM."""
import json
from pathlib import Path
import subprocess
import sys


def matches(window, executable, args, prompt):
    if not window.get("mapped") or window.get("hidden") or "zenity" not in executable:
        return False
    if not {"--question", "--default-cancel"}.issubset(args):
        return False
    if prompt == "consent":
        required = {
            "--title=Console RDP - Hyprland", "--ok-label=Allow", "--cancel-label=Deny",
            "--text=Allow Console RDP clients to control this desktop while sharing Virtual-1?\n\n"
            "Virtual keyboard and mouse access affects the whole desktop. "
            "This choice is saved until you revoke it with console-rdp reauthorize.",
        }
    elif prompt == "approval":
        required = {"--title=Share screen", "--ok-label=Share", "--text=Share Virtual-1?"}
    else:
        return False
    return required.issubset(args)


def main():
    # The VM runs a single compositor. Query it as the desktop user.
    window = json.loads(subprocess.check_output(["hyprctl", "-i", "0", "-j", "activewindow"]))
    if not window.get("pid"):
        return 1
    proc = Path("/proc") / str(window["pid"])
    args = (proc / "cmdline").read_bytes().decode().split("\0")
    if not matches(window, (proc / "exe").readlink().name, args, sys.argv[1]):
        return 1
    print(window["pid"], window["address"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
