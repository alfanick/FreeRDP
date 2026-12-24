#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Type into a private, disposable QEMU guest via its local monitor."""

from pathlib import Path
import socket
import sys
import time

keys = {
    " ": "spc",
    "-": "minus",
    "/": "slash",
    ".": "dot",
    "\n": "ret",
    "=": "equal",
    ":": "shift-semicolon",
}
with socket.socket(socket.AF_UNIX) as monitor:
    monitor.connect("monitor.sock")
    monitor.recv(8192)
    for arg in sys.argv[1:]:
        if arg.startswith("wait:"):
            time.sleep(float(arg[5:]))
            continue
        if arg == "password":
            arg = Path("pass").read_text().strip() + "\n"
        if arg.startswith("key:"):
            events = [arg[4:]]
        else:
            events = [keys.get(c, ("shift-" + c.lower() if c.isupper() else c)) for c in arg]
        for event in events:
            monitor.sendall(f"sendkey {event} 24\n".encode())
            time.sleep(0.05)
            monitor.recv(8192)
