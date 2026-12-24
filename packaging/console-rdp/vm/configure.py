#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Interact with setup in an isolated VM as its ordinary desktop user."""

from pathlib import Path
import os
import secrets
import pexpect

vm = Path(os.environ["VM_DIR"])
password = vm / "rdp-password"
if not password.exists():
    password.write_text(secrets.token_hex(16))
    password.chmod(0o600)
command = os.environ.get("VM_CONFIGURE", "console-rdp setup")
session = pexpect.spawn(
    str(Path(__file__).with_name("guest").resolve()),
    ["ssh", "-tt", command],
    encoding="utf-8",
    timeout=140,
)
messages = [
    "Choose [",
    "RDP port [",
    "New RDP password: ",
    "Confirm password: ",
    "[Y/n] ",
    "[y/N] ",
    pexpect.EOF,
    pexpect.TIMEOUT,
]
while True:
    idx = session.expect_exact(messages)
    text = session.before
    print(text, end="", flush=True)
    if idx == 0:
        session.expect_exact("] ")
        if "Where can clients" in text:
            vm_address = [line for line in text.splitlines() if "10.0.2.15 " in line]
            assert len(vm_address) == 1, "No private guest adapter"
            reply = vm_address[0].strip().split(".")[0]
        elif "Sharing preset" in text:
            reply = "3" if "Keep current" in text else "2"
        else:
            reply = "1"
    elif idx == 1:
        session.expect_exact("] ")
        reply = "3399"
    elif idx in (2, 3):
        reply = password.read_text().strip()
    elif idx in (4, 5):
        reply = (
            "y"
            if any(
                s in text
                for s in (
                    "Use your local",
                    "Save settings",
                    "Append this login",
                    "Try reliable UDP",
                    "Enable automatic",
                )
            )
            else "n"
        )
    elif idx == 6:
        session.close()
        raise SystemExit(session.exitstatus if session.exitstatus is not None else 1)
    else:
        session.terminate(force=True)
        raise SystemExit("Guest setup timed out")
    session.sendline(reply)
