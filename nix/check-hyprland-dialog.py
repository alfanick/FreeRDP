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
    elif prompt == "clipboard":
        required = {
            "--title=Console RDP - Hyprland", "--ok-label=Allow", "--cancel-label=Deny",
            "--text=Also allow authenticated clients to read and replace clipboard text while connected? "
            "This permission is saved separately from screen sharing.",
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
    try:
        executable = (proc / "exe").readlink()
        args = (proc / "cmdline").read_bytes().decode().split("\0")
    except (ProcessLookupError, FileNotFoundError, PermissionError, UnicodeError):
        return 1  # Focus changed or the previous dialog just closed.
    if sys.argv[2:] == ["--arch"] and executable != Path("/usr/bin/zenity"):
        return 1
    if not matches(window, executable.name, args, sys.argv[1]):
        return 1
    print(window["pid"], window["address"])
    return 0


if __name__ == "__main__":
    sys.exit(main())
