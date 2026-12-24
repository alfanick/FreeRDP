#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Use a private network namespace to smoke test the real launcher, WinPR and TLS.
Run via unshare -Urn python3 -B packaging/console-rdp/test_setup_native.py [package-lib-directory].
Requires ip, ss, xauth, Xvfb and a FreeRDP 3 client.
"""

from contextlib import ExitStack
import os
from pathlib import Path
import secrets
import shutil
import socket
import subprocess
import sys
import tempfile
import time
from unittest.mock import patch

from test_setup import installer as setup


def stop(process):
    process.terminate()
    try:
        process.wait(4)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()


def check(lib, root, stack):
    if [name for _, name in socket.if_nameindex()] != ["lo"] or os.geteuid() != 0:
        raise SystemExit("An isolated unshare -Urn network namespace is required.")
    os.umask(0o077)
    os.environ.update(
        HOME=str(root),
        XDG_RUNTIME_DIR=str(root),
        XDG_CONFIG_HOME=str(root),
        DISPLAY=f":{secrets.randbelow(3000) + 3000}",
        XDG_SESSION_TYPE="x11",
        XAUTHORITY=str(root / "authority"),
        DBUS_SESSION_BUS_ADDRESS=f"unix:path={root}/unavailable",
    )
    config = root / "console-rdp"
    tls = config / "freerdp/shadow"
    tls.mkdir(parents=True)
    stack.enter_context(
        patch.multiple(
            setup,
            SHADOW=lib / "shadow",
            LIB=lib,
            CONFIG=config,
            TLS=tls,
            SAM=config / "SAM",
            CERT=tls / "shadow.crt",
            KEY=tls / "shadow.key",
        )
    )
    subprocess.run(["ip", "link", "set", "lo", "up"], check=True)
    (root / "authority").touch()
    subprocess.run(["xauth", "add", os.environ["DISPLAY"], ".", secrets.token_hex(16)], check=True)
    xvfb = subprocess.Popen(
        [
            "Xvfb",
            os.environ["DISPLAY"],
            "-screen",
            "0",
            "1024x768x24",
            "-extension",
            "GLX",
            "-nolisten",
            "tcp",
            "-auth",
            os.environ["XAUTHORITY"],
        ]
    )
    stack.callback(stop, xvfb)
    for _ in range(50):
        if setup.x11_depth() == 24:
            break
        time.sleep(0.05)
    assert "0" in setup.monitors()
    address = setup.Address("lo", "127.0.0.1")
    password = secrets.token_hex(16)
    setup.write_private(setup.SAM, setup.sam_record("tester", password.encode()))
    assert setup.username() == "tester"
    fp = setup.certificate(address).lower().replace(":", "")
    setup.save_config(
        "network.conf", dict(INTERFACE="lo", ADDRESS=address.ip, PORT="39382", MONITOR="0")
    )
    setup.save_config(
        "sharing.conf", dict(setup.DESKTOP, ASPECT="", INPUT="", LOCATION="0"), setup.FEATURE
    )
    setup.save_config("performance.conf", dict(setup.PERFORMANCE, HWACCEL="0", UDP="0"), setup.FEATURE)
    # The supervisor is exercised in a child process just like the packaged user unit.
    pid = os.fork()
    if pid == 0:
        try:
            setup.serve()
        finally:
            os._exit(1)

    def terminate():
        children = Path(f"/proc/{pid}/task/{pid}/children")
        if children.exists():
            for child in children.read_text().split():
                try:
                    os.kill(int(child), 15)
                except ProcessLookupError:
                    pass
        os.kill(pid, 15)
        os.waitpid(pid, 0)

    stack.callback(terminate)
    with patch.object(setup, "property_value", return_value=str(pid)):
        for _ in range(80):
            if setup.listener(address, "39382"):
                break
            time.sleep(0.05)
        else:
            raise AssertionError("Packaged Shadow did not start its listener")
    client = shutil.which("xfreerdp3") or shutil.which("xfreerdp")
    result = subprocess.run(
        [
            client,
            "/v:127.0.0.1:39382",
            "/u:tester",
            "/d:",
            "/from-stdin:force",
            "/sec:nla",
            f"/cert:fingerprint:sha256:{fp}",
            "+auth-only",
        ],
        input=password + "\n",
        text=True,
        timeout=15,
    )
    if result.returncode:
        raise AssertionError("NLA failed")
    print("Console RDP native launcher, TLS and NLA passed.")


if __name__ == "__main__":
    with tempfile.TemporaryDirectory() as tmp, ExitStack() as stack:
        check(Path(sys.argv[1]).resolve() if len(sys.argv) > 1 else setup.LIB, Path(tmp), stack)
