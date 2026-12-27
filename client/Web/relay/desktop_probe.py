# SPDX-License-Identifier: Apache-2.0
"""Embedded in the web relay. Reuse setup's desktop probes without reading its configuration."""

import importlib.util
import json
import shutil
import signal
import sys
from contextlib import redirect_stdout
from pathlib import Path
from subprocess import SubprocessError


setup_path, operation, connector = sys.argv[1:]
spec = importlib.util.spec_from_file_location("console_rdp_setup", setup_path)
setup = importlib.util.module_from_spec(spec)
sys.modules[spec.name] = setup
spec.loader.exec_module(setup)
# An unpacked share uses the same layout as the installed product.
setup.LIB = Path(setup_path).parent


def probe():
    if not setup.wayland_session():
        if setup.x11_depth() not in (24, 30, 32):
            raise setup.SetupError("Open a terminal in a supported X11 desktop.")
        return {"platform": "X11"}

    desktop = setup.portal_display()
    if desktop == "Hyprland" and not shutil.which("zenity"):
        raise setup.SetupError("Install zenity to approve Hyprland input on the local desktop.")
    outputs = setup.portal_monitors()
    if connector and connector not in outputs:
        raise setup.SetupError("Choose a current Wayland monitor with --connector " + " or ".join(outputs))
    if operation == "check":
        return {"platform": desktop, "monitor": connector or ", ".join(outputs)}
    selected = connector
    if not selected:
        if len(outputs) == 1:
            selected = next(iter(outputs))
        else:
            try:
                with open("/dev/tty") as tty:
                    sys.stdin = tty
                    index = setup.menu("Choose the Wayland output to share", list(outputs.values()))
                    selected = list(outputs)[index]
            except (OSError, EOFError) as exc:
                raise setup.SetupError("Select the Wayland monitor with --connector.") from exc
    clipboard = False
    if desktop == "Hyprland":
        grant = setup.hyprland_grant({"CONNECTOR": selected}, {"CLIPBOARD": "1"}, temporary=True)
        clipboard = grant.splitlines()[1] == b"1"
    return {"platform": desktop, "monitor": selected, "clipboard": clipboard}


# Unwind subprocess.run on termination so a pending local dialog closes too.
signal.signal(signal.SIGTERM, lambda *_: sys.exit(1))
try:
    with redirect_stdout(sys.stderr):
        result = probe()
    print(json.dumps(result))
except KeyboardInterrupt:
    sys.exit(1)
except (OSError, setup.SetupError, SubprocessError) as error:
    sys.exit(str(error))
