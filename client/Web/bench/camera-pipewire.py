#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Synthetic Chromium → RDPECAM → private PipeWire camera smoke test.

Run ./run_web --build-only first. Follow atomic.cjs for Playwright dependencies.
NODE_PATH="$deps/node_modules" python3 -B client/Web/bench/camera-pipewire.py viewer-ws websocket
Requires Linux unprivileged user/network namespaces, ip, xauth, Xvfb, PipeWire,
WirePlumber (policy), pipewire-pulse, pw-cli and GStreamer pipewiresrc. Optional
WEB_CHROMIUM specifies the headless browser executable. WEB_FORCE_MJPEG=1
tests the JPEG fallback. WEB_CAMERA_HD=1 requires promotion to a 1080p source.
No host desktop or media.
"""
import contextlib
import os
from pathlib import Path
import select
import subprocess
import sys
import tempfile

ROOT = Path(__file__).resolve().parents[3]
sys.dont_write_bytecode = True
sys.path.insert(0, str(ROOT / "server/shadow/test"))
from TestShadowCommon import await_ready, run, stop, xvfb  # noqa: E402


def smoke(mode):
    with tempfile.TemporaryDirectory() as tmp, contextlib.ExitStack() as stack:
        work = Path(tmp)
        runtime, media = work / "runtime", work / "media"
        for folder in (runtime, media):
            folder.mkdir(mode=0o700)
        os.environ.update(HOME=tmp, XDG_RUNTIME_DIR=str(runtime), WEB_TEST_RUNTIME=str(media),
                          XDG_CONFIG_HOME=tmp, XDG_CACHE_HOME=tmp, XDG_STATE_HOME=tmp,
                          PIPEWIRE_RUNTIME_DIR=str(media), PULSE_SERVER=f"unix:{media}/pulse/native",
                          XAUTHORITY=str(work / "authority"), LIBGL_ALWAYS_SOFTWARE="1",
                          DBUS_SESSION_BUS_ADDRESS=f"unix:path={work}/none",
                          DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={work}/none")

        def start(*cmd, **kwargs):
            p = subprocess.Popen(cmd, stdout=kwargs.pop("stdout", subprocess.DEVNULL),
                                 stderr=subprocess.DEVNULL, **kwargs)
            stack.callback(stop, p)
            return p

        env = dict(os.environ, XDG_RUNTIME_DIR=str(media))
        daemon = start("pipewire", env=env)
        await_ready(daemon, lambda: (media / "pipewire-0").is_socket())
        start("wireplumber", "--profile=policy", env=env)
        pulse = start("pipewire-pulse", env=env)
        await_ready(pulse, lambda: (media / "pulse/native").is_socket())
        display = xvfb(start, "1280x720x24")[0]
        os.environ["DISPLAY"] = display
        relay = start("build-web/web-relay", "--no-build", "--local", "--display", display,
                      "--mode", mode, cwd=ROOT, stdout=subprocess.PIPE)
        if not select.select([relay.stdout], [], [], 20)[0]:
            raise TimeoutError("Local relay startup timed out")
        # The ephemeral access link goes to stdin only. Never log it.
        line = relay.stdout.readline()
        if not line.startswith(b"URL http://127.0.0.1:"):
            raise RuntimeError("Local test relay did not start")
        print("Testing", mode, flush=True)
        subprocess.run(["node", Path(__file__).with_suffix(".cjs")], input=line[4:],
                       timeout=65, check=True)


if __name__ == "__main__":
    modes = sys.argv[1:] or ["viewer-ws", "websocket"]
    if "WEB_CAMERA_TEST_NS" not in os.environ:
        os.environ["WEB_CAMERA_TEST_NS"] = os.readlink("/proc/self/ns/net")
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, "-B", __file__, *modes])
    if (os.readlink("/proc/self/ns/net") == os.environ["WEB_CAMERA_TEST_NS"] or
            run("ip", "-o", "link", "show").count(b"\n") != 1):
        raise RuntimeError("Private network namespace required")
    run("ip", "link", "set", "lo", "up")
    os.environ.setdefault("PLAYWRIGHT_BROWSERS_PATH", str(Path.home() / ".cache/ms-playwright"))
    keys = ("PATH", "NODE_PATH", "WEB_CHROMIUM", "WEB_FORCE_MJPEG", "WEB_CAMERA_HD",
            "PLAYWRIGHT_BROWSERS_PATH")
    keep = {key: os.environ[key] for key in keys if key in os.environ}
    os.environ.clear()
    os.environ.update(keep)
    for mode in modes:
        smoke(mode)
