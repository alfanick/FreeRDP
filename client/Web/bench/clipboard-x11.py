#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run after ./run_web --build-only, with the Playwright setup in atomic.cjs.
Requires Xvfb, xclip, xauth, ip and unprivileged user/network namespaces.
Example: python3 client/Web/bench/clipboard-x11.py chromium viewer-ws
"""

import os
from contextlib import ExitStack
from pathlib import Path
import select
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "server/shadow/test"))
from TestShadowCommon import run, stop, xvfb


def main():
    ns = os.readlink("/proc/self/ns/net")
    if "CLIP_PARENT_NET" not in os.environ:
        os.environ["CLIP_PARENT_NET"] = ns
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, __file__, *sys.argv[1:]])
    if ns == os.environ["CLIP_PARENT_NET"] or run("ip", "-o", "link").count(b"\n") != 1:
        raise RuntimeError("A private network namespace is required")
    run("ip", "link", "set", "lo", "up")
    os.chdir(ROOT)
    browser, mode = sys.argv[1:]
    with tempfile.TemporaryDirectory(prefix="web-clip-") as work, ExitStack() as stack:
        for key in ("DISPLAY", "WAYLAND_DISPLAY", "XDG_SESSION_ID", "XDG_CURRENT_DESKTOP"):
            os.environ.pop(key, None)
        os.environ.setdefault("PLAYWRIGHT_BROWSERS_PATH", str(Path.home() / ".cache/ms-playwright"))
        os.environ.update(HOME=work, XDG_RUNTIME_DIR=work, PIPEWIRE_RUNTIME_DIR=work,
                          XDG_CONFIG_HOME=work, XDG_CACHE_HOME=work, XDG_STATE_HOME=work,
                          XAUTHORITY=f"{work}/authority", PULSE_SERVER=f"unix:{work}/no-pulse",
                          DBUS_SESSION_BUS_ADDRESS=f"unix:path={work}/no-bus",
                          DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={work}/no-bus")

        def start(*args, **kwargs):
            proc = subprocess.Popen(args, **kwargs)
            stack.callback(stop, proc)
            return proc

        display, _ = xvfb(start, "1280x720x24")
        if browser == "chromium":
            os.environ["CLIP_BROWSER_DISPLAY"] = xvfb(start, "1280x720x24")[0]
        os.environ["DISPLAY"] = display
        relay = start(os.getenv("WEB_RELAY", "build-web/web-relay"), "--no-build", "--local",
                      "--display", display, "--mode", mode, "--port", "0",
                      stdout=subprocess.PIPE)
        if not select.select([relay.stdout], [], [], 20)[0]:
            raise TimeoutError("Local demo failed to start")
        line = relay.stdout.readline()
        if not line.startswith(b"URL http://127.0.0.1:"):
            raise RuntimeError("Expected a loopback URL")
        subprocess.run(["node", "client/Web/bench/clipboard-x11.cjs", browser], input=line[4:],
                       check=True, timeout=65)


if __name__ == "__main__":
    main()
