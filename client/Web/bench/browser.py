#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Benchmark the browser under Xvfb. See README for the disposable network setup.

WEB_BENCH_ROOT selects a private directory containing build-web/{bench-relay,
web-native,dist}. WEB_ACK_TRACE optionally records Shadow's frame window at 10 Hz.
"""

import csv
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

OUT = Path(os.environ.get("WEB_BENCH_ROOT", ROOT)).resolve() / "build-web"
MODE = os.environ.get("WEB_MODE", "auto")
assert MODE in ("websocket", "stream", "auto", "viewer", "viewer-ws")

# Keep browser-specific handoffs out of the native client's test matrix.
# Start each scene at 20/5 Mbps and cut the downlink after 1.1 seconds.
# Values are (downlink Mbps, recovery time in seconds from scene start).
DROPS = {"drop": (1.2, 5.1), "severe": (1, 8.1)}
for profile in DROPS:
    base.LINKS[profile] = (90, 20, 5, 0, 0)
TRACE_FIELDS = (
    "ack_ms pending_frames queued_bytes rtt_ms frames target_kbps safe_kbps pressure "
    "limit_kbps client_queue relay_feedback relay_live relay_rtt_ms relay_delivery_kbps "
    "relay_decode_bytes relay_gap_ms relay_jitter_ms relay_present_ms relay_http_ms "
    "relay_ice_ms relay_sctp_ms relay_cwnd relay_rwnd relay_buffered relay_limited "
    "filter_rtt_ms filter_kbps queue_delay_ms confidence_pct video_target_fps video_divisor"
).split()


class Browser(base.Lab):
    server, peer = "100.64.0.1", "100.64.0.2"

    def connect(self, source, viewer):
        args = self.args
        args.udp = MODE == "auto"
        if args.size != "1280x720":
            raise RuntimeError("benchmark assumes a 1280x720 viewport")
        self.trace = None
        if path := os.environ.get("WEB_ACK_TRACE"):
            self.trace = csv.writer(self.stack.enter_context(open(path, "w", newline="", buffering=1)))
            self.trace.writerow(["scene", "time", *TRACE_FIELDS])
        self.bridge = self.start(
            OUT / "bench-relay",
            "-test.run=^TestBrowserBridge$",
            # The Go test relay starts build-web/web-native relative to its cwd.
            cwd=OUT.parent,
            env=dict(
                os.environ,
                CRDP_TEST_ASSETS=str(Path(os.environ.get("WEB_ASSETS", OUT / "dist")).resolve()),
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
                FREERDP_SHADOW_KBPS=str(args.kbps),
                FREERDP_SHADOW_CONTROL="1",
                FREERDP_SHADOW_GFX_FRAMES_IN_FLIGHT=os.environ.get("WEB_FRAMES_IN_FLIGHT", "4"),
                FREERDP_SHADOW_RELAY_FEEDBACK=os.environ.get("WEB_RELAY_FEEDBACK", "1"),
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
            # Historical CSV runs call RDP-UDP "auto". The viewer's new
            # default uses the native gateway, so request UDP explicitly.
            f"--app={origin}/?mode={'udp' if args.udp else MODE}&codec=h264#{access.read_text()}",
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
        self.ack_samples = []
        return super().begin()

    def change_link(self, elapsed):
        if self.args.link in DROPS:
            down, recovery = DROPS[self.args.link]
            if elapsed >= 1.1 and not self.collapsed:
                self.shape(90, down, 2, 0, 0)
                self.collapsed = True
            if elapsed >= recovery and not self.recovered:
                self.shape(*base.LINKS[self.args.link])
                self.recovered = True
        else:
            super().change_link(elapsed)
        if self.trace and (not self.ack_samples or elapsed - self.ack_samples[-1][0] >= 0.1):
            status = self.status()
            self.ack_samples.append((elapsed, *(status.get(field) for field in TRACE_FIELDS)))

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
        if self.trace:
            self.trace.writerows((scene, round(t, 3), *row) for t, *row in self.ack_samples)
        # A short typing scene can end before the link recovers. Restore it
        # before the next scene clears the desktop and waits for the final ACK.
        if self.args.link in DROPS and self.collapsed and not self.recovered:
            self.shape(*base.LINKS[self.args.link])
            self.recovered = True


if __name__ == "__main__":
    base.main(Browser)
