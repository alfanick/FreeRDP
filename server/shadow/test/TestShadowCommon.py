# SPDX-License-Identifier: Apache-2.0
"""Process and private X server helpers for the Shadow integration tests."""

import os
from pathlib import Path
import secrets
import select
import subprocess
import time


def run(*args):
    return subprocess.check_output(args, timeout=15)


def stop(process):
    process.terminate()
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()


def await_ready(process, probe, description="become ready"):
    for _ in range(80):
        if process.poll() is not None:
            raise RuntimeError(f"{process.args[0]} exited with status {process.returncode} "
                               f"before it could {description}")
        if probe():
            return
        time.sleep(0.1)
    raise TimeoutError(f"{process.args[0]} did not {description}")


def xvfb(start, screen):
    """Start one private, authenticated display owned by the caller's ExitStack."""
    authority = Path(os.environ["XAUTHORITY"])
    authority.touch(mode=0o600, exist_ok=True)
    number = 200 + secrets.randbelow(3000)
    while Path(f"/tmp/.X11-unix/X{number}").exists():
        number = 200 + secrets.randbelow(3000)
    display = f":{number}"
    run("xauth", "add", display, ".", secrets.token_hex(16))
    # The socket appears before initialization finishes. Ask Xvfb itself to
    # signal readiness. Shadow closes its last X connection after enumerating
    # monitors, so keep this display alive across the subsequent reopen.
    read_fd, write_fd = os.pipe()
    with os.fdopen(read_fd, "rb") as ready:
        with os.fdopen(write_fd, "wb") as notify:
            server = start("Xvfb", display, "-screen", "0", screen, "-extension", "GLX",
                           "-nolisten", "tcp", "-auth", str(authority), "-noreset",
                           "-displayfd", str(notify.fileno()), pass_fds=(notify.fileno(),))
        if not select.select([ready], [], [], 8)[0]:
            raise TimeoutError(f"Xvfb {display} did not signal readiness")
        if ready.readline() != f"{number}\n".encode() or server.poll() is not None:
            raise RuntimeError(f"Xvfb {display} failed to initialize {screen}")
    return display, server
