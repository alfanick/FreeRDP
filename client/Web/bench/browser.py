#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Benchmark the browser under Xvfb. See README for the disposable network setup."""

import json
import os
from pathlib import Path
import socket
import sys
import time
import psutil

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "server/shadow/test"))
import TestShadowPredictive as base  # noqa: E402
from TestShadowCommon import await_ready, run  # noqa: E402

OUT = ROOT / "build-web"
MODE = os.environ.get("WEB_MODE", "auto")
assert MODE in ("websocket", "stream", "auto", "viewer", "viewer-ws")


class Browser(base.Lab):
    server, peer = "100.64.0.1", "100.64.0.2"

    def connect(self, source, viewer):
        args = self.args
        args.udp = MODE == "auto"
        if args.size != "1280x720":
            raise RuntimeError("benchmark assumes a 1280x720 viewport")
        self.bridge = self.start(
            OUT / "bench-relay",
            "-test.run=^TestBrowserBridge$",
            env=dict(
                os.environ,
                CRDP_TEST_ASSETS=os.environ.get("WEB_ASSETS", str(OUT / "dist")),
            ),
        )
        access = self.work / "access"
        await_ready(self.bridge, access.is_file, "start private browser relay")
        self.shadow = self.start(
            args.build.resolve() / "server/shadow/cli/freerdp-shadow-cli",
            "/port:39382",
            "/monitors:0",
            "/bind-address:127.0.0.1",
            "/sec:nla",
            f"/sam-file:{self.work / 'SAM'}",
            "+auth",
            "+may-view",
            "+may-interact",
            "/max-connections:1",
            env=dict(
                os.environ,
                DISPLAY=source,
                XDG_CONFIG_HOME=str(self.work),
                FREERDP_SHADOW_ADAPTIVE="1",
                FREERDP_SHADOW_KBPS="250000",
                FREERDP_SHADOW_CONTROL="1",
                FREERDP_SHADOW_INTERFACE="lo",
                FREERDP_SHADOW_QUALITY="auto",
                FREERDP_SHADOW_PREDICTIVE="auto",
                FREERDP_SHADOW_UDP="1",
            ),
        )
        await_ready(self.shadow, lambda: b"%lo" in run("ss", "-lnt", "sport = :39382"), "listen")
        # Chromium is unprivileged on the host and has no routes outside this
        # isolated veth. Treat just its test origin as secure for WebCodecs.
        origin = "http://100.64.0.1:17443"
        self.launch = time.monotonic()
        self.client = self.start(
            *self.ns,
            os.environ.get("WEB_CHROME", "chromium"),
            "--kiosk",
            "--no-first-run",
            "--enable-logging=stderr",
            "--no-sandbox",
            "--disable-dev-shm-usage",
            "--disable-background-networking",
            "--disable-sync",
            "--disable-gpu",
            "--ozone-platform=x11",
            "--no-default-browser-check",
            "--disable-session-crashed-bubble",
            "--disable-infobars",
            "--disable-notifications",
            f"--unsafely-treat-insecure-origin-as-secure={origin}",
            "--test-type",
            "--window-position=0,0",
            "--window-size=1280,720",
            "--force-device-scale-factor=1",
            f"--user-data-dir={self.work / 'profile'}",
            f"--app={origin}/?mode={MODE}&codec=h264#{access.read_text()}",
            env=dict(os.environ, DISPLAY=viewer),
        )
        self.control = self.stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
        self.control.settimeout(4)
        self.control.bind(str(self.work / "probe"))
        endpoint = self.work / "freerdp-shadow-control.sock"
        deadline = time.monotonic() + 45
        while not endpoint.is_socket():
            self.check()
            if time.monotonic() > deadline:
                if os.environ.get("WEB_DEBUG_STARTUP"):
                    # Only the authenticated Xvfb owned by this test is sampled.
                    base.Image.fromarray(
                        base.rgb(self.viewer.screen().root, 320, 240, 640, 240)
                    ).save(OUT / f"startup-{MODE}-{args.link}.png")
                raise RuntimeError("session establishment failed")
            time.sleep(0.1)
        self.control.connect(str(endpoint))
        self.view = self.viewer.screen().root
        while time.monotonic() < deadline:
            s = self.status()
            if s["frames"] and (not args.udp or s["udp_ready"]):
                self.startup = time.monotonic() - self.launch
                time.sleep(0.7)
                self.verify_wire()
                return
            time.sleep(0.1)
        raise RuntimeError("graphics not ready")

    def verify_wire(self):
        data = json.loads((self.work / "wire").read_text())
        if data["viewer"] != MODE.startswith("viewer"):
            raise RuntimeError(f"Unexpected RDP endpoint in {MODE}")
        if data["transport"] != ("websocket" if MODE in ("websocket", "viewer-ws") else "webrtc"):
            raise RuntimeError(f"Unexpected fallback in {MODE}")
        if (data["udpRx"] > 0) != self.args.udp:
            raise RuntimeError("Unexpected datagram state")

    def costs(self):
        running = [psutil.Process(self.client.pid), psutil.Process(self.bridge.pid)]
        for p in running.copy():
            running.extend(p.children(recursive=True))
        total = memory = 0
        for proc in running:
            try:
                t = proc.cpu_times()
                total += t.user + t.system
                memory += proc.memory_info().rss
            except psutil.NoSuchProcess:
                continue
        return total, memory

    def begin(self):
        self.client_base = self.costs()[0]
        return super().begin()

    def report(self, scene, **values):
        cpu, mem = self.costs()
        data = dict(
            scene=scene,
            client_bridge_pct=round(
                (cpu - self.client_base) * 100 / (time.monotonic() - self.before[0]), 1
            ),
            rss_sum_mib=round(mem / 2**20),
            launch_to_send_s=round(self.startup, 2),
        )
        print("browser", json.dumps(data), file=sys.stderr)
        self.verify_wire()
        super().report(scene, **values)


if __name__ == "__main__":
    base.main(Browser)
