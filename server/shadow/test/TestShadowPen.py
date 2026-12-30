#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Draw pressure-varying strokes over RDPEI, then check the received pixels.

Requires the TestShadowPredictive.py dependencies, a Linux shared developer
build with EXPORT_ALL_SYMBOLS and RDPEI, and a C compiler. For an older build
pass --source pointing to its matching source tree. No real uinput device or
display is opened. The two shims convert viewer XTest events into RDPEI pen
reports and forward the server's SYN_REPORTs to an isolated drawing window.
"""

import argparse
import contextlib
import io
import json
import os
from pathlib import Path
import re
import socket
import struct
import sys
import tempfile
import time

from TestShadowPredictive import (
    CLOCK,
    FIELDS,
    LINKS,
    Lab,
    X,
    movie_frame,
    np,
    rgb,
    run,
    text_image,
    xtest,
)

ROOT = Path(__file__).resolve().parents[3]


def bridge(work, build, source, client):
    target = work / ("client.so" if client else "server.so")
    run(
        os.environ.get("CC", "cc"),
        "-fPIC",
        "-shared",
        "-O2",
        "-Wno-deprecated-declarations",
        f"-I{build}/include",
        f"-I{build}/winpr/include",
        f"-I{source}/include",
        f"-I{ROOT}/winpr/include",
        f"-I{source}/server/shadow/X11",
        *(["-DPEN_CLIENT"] if client else []),
        Path(__file__).with_name("TestShadowPenBridge.c"),
        "-o",
        target,
    )
    if re.search(rb" (open|open64|ioctl|access|write)(@|$)", run("nm", "-u", target), re.M):
        raise RuntimeError("unexpected device access symbol in test shim")
    return str(target)


class PenLab(Lab):
    def __init__(self, args, stack, work):
        self.padded = args.size == "3840x2756"
        self.telemetry = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
        path = work / "console-rdp-telemetry.sock"
        self.telemetry.bind(str(path))
        path.chmod(0o600)
        self.telemetry.setblocking(False)
        self.snapshots = stack.enter_context(args.snapshots.open("wb")) if args.snapshots else None
        self.sink, self.writer = map(stack.enter_context, socket.socketpair(type=socket.SOCK_DGRAM))
        self.sink.setblocking(False)
        self.shim = bridge(work, args.build, args.source, False)
        self.stylus = bridge(work, args.client_build or args.build, ROOT, True)
        super().__init__(args, stack, work)

    def start(self, *cmd, **kwargs):
        env = kwargs.get("env", {})
        # The tablet keeps its original coordinate grid after DesktopResize.
        # Only the viewer needs the letterboxed surface, never the source X server.
        if self.padded and cmd[0] == "Xvfb":
            cmd = tuple("3840x2160x30" if c == "3840x2756x30" else c for c in cmd)
        if "FREERDP_SHADOW_ADAPTIVE" in env:
            if self.padded:
                env.update(FREERDP_SHADOW_INPUT="2752x1976", FREERDP_SHADOW_ASPECT="2752x1976")
            if self.args.no_planar:
                cmd = (*cmd, "-gfx-planar")
            fd = self.writer.fileno()
            kwargs["pass_fds"] = (fd,)
            # A saved baseline may have an absolute RUNPATH to the current build.
            libs = ["server/shadow", "server/common", "libfreerdp", "winpr/libwinpr", "winpr/tools"]
            env.update(
                PEN_TEST_FD=str(fd),
                LD_PRELOAD=self.shim,
                FREERDP_SHADOW_CURSOR=str(int(self.args.overlay)),
                LD_LIBRARY_PATH=":".join(str(self.args.build.resolve() / path) for path in libs),
            )
        elif any(str(c).endswith("/xfreerdp") for c in cmd):
            if self.padded:
                cmd = tuple("/size:2752x1976" if c == "/size:3840x2756" else c for c in cmd)
            env["LD_PRELOAD"] = self.stylus
        return super().start(*cmd, **kwargs)

    def client_options(self):
        return ("+multitouch",)

    def verify_telemetry(self, status):
        latest = {}
        while True:
            try:
                raw = self.telemetry.recv(16384)
            except BlockingIOError:
                break
            snapshot = json.loads(raw)
            if snapshot["active"]:
                latest = snapshot["devices"]
                if self.snapshots:
                    self.snapshots.write(raw + b"\n")
        if "pen_frames" in status:
            for name in ("pen_capture", "pen_frame", "pen_ack"):
                n = sum(latest[f"{name}_{i}"] for i in range(14))
                if not 0 < n <= latest["pen_frames"] <= status["pen_frames"]:
                    raise RuntimeError(f"invalid {name} count in telemetry")
            if not latest["pen_changes"] or latest["pen_strokes"] > status["pen_strokes"]:
                raise RuntimeError("missing or inconsistent pen pressure telemetry")

    def draw(self, scene):
        self.clear()
        movie = scene == "video"
        background = (
            [self.pixmap(movie_frame(i, 1280, 720)) for i in range(24)]
            if movie
            else [self.pixmap(text_image(768, 1450))]
            if scene == "busy"
            else []
        )
        self.gc.change(foreground=0x3FFFFFFF)
        steps = self.args.hz * self.args.seconds
        source_h = self.source.screen().height_in_pixels
        top = (self.height - source_h) // 2
        input_w, input_h = (2752, 1976) if self.padded else (self.width, self.height)
        input_x = np.linspace(96, input_w - 96, steps, dtype=int)
        input_y = round((source_h + top - 96) * (input_h - 1) / (self.height - 1))
        xs = (input_x * (self.width - 1) + (input_w - 1) // 2) // (input_w - 1)
        left = int(xs[0])
        y = (input_y * (self.height - 1) + (input_h - 1) // 2) // (input_h - 1) - top
        sent, visible, delays = [], [], []
        last_x, last_frame, painted, seen = left, -1, 0, 0
        flushed = lifted = cancelled = released = marker = False
        xtest.fake_input(self.viewer, X.MotionNotify, x=int(input_x[0]), y=input_y)
        self.viewer.sync()
        start = self.begin()
        while CLOCK() - start < self.args.seconds + 5:
            elapsed = CLOCK() - start
            if len(sent) < steps and elapsed >= len(sent) / self.args.hz:
                sent.append(CLOCK())
                if len(sent) == 1:
                    xtest.fake_input(self.viewer, X.ButtonPress, detail=1)
                else:
                    xtest.fake_input(
                        self.viewer, X.MotionNotify, x=int(input_x[len(sent) - 1]), y=input_y
                    )
                self.viewer.sync()
            elif len(sent) == steps and not flushed and CLOCK() - sent[-1] > 0.01:
                # Flush the XInput motion pending in xfreerdp before button up.
                xtest.fake_input(self.viewer, X.MotionNotify, x=int(input_x[-1]) + 1, y=input_y)
                self.viewer.sync()
                flushed = True
            elif len(sent) == steps and not lifted and CLOCK() - sent[-1] > 0.05:
                xtest.fake_input(self.viewer, X.ButtonRelease, detail=1)
                self.viewer.sync()
                lifted = True
            elif lifted and not cancelled and CLOCK() - sent[-1] > 0.1:
                xtest.fake_input(self.viewer, X.MotionNotify, x=input_w - 64, y=input_y)
                self.viewer.sync()
                cancelled = True
            while True:
                try:
                    x, row, pressure = struct.unpack("=iii", self.sink.recv(12))
                except BlockingIOError:
                    break
                if not pressure:
                    released = True
                    continue
                x = (x * (self.width - 1) + 32767) // 65535
                row = (row * (source_h - 1) + 32767) // 65535
                if x < last_x or row != y:
                    raise RuntimeError(
                        f"unexpected pen position ({x}, {row}), expected x >= {last_x}, y = {y}"
                    )
                radius = 3 + pressure // 80
                self.app.fill_rectangle(self.gc, last_x, y - radius, x - last_x + 1, 2 * radius + 1)
                last_x = x
                painted += 1
            frame = int(elapsed * (24 if movie else 18))
            if background and last_frame != frame and elapsed < self.args.seconds:
                if movie:
                    self.app.copy_area(
                        self.gc, background[frame % len(background)], 0, 0, 1280, 720, 0, 0
                    )
                else:
                    self.app.copy_area(self.gc, background[0], 0, (frame * 341) % 910, 768, 448, 0, 0)
                last_frame = frame
            if background and not marker and elapsed >= self.args.seconds - 0.15:
                # A single distant change during a stroke must survive split frames.
                self.app.fill_rectangle(self.gc, self.width - 128, 64, 64, 64)
                marker = True
            self.source.flush()
            ink = rgb(self.view, left, y + top, int(xs[-1]) - left + 1, 1)[0, :, 1] > 128
            now = CLOCK()
            current = np.flatnonzero(ink[xs[: len(sent)] - left])
            if len(current) and current[-1] + 1 > seen:
                seen = current[-1] + 1
                visible.append(now)
                delay = 1000 * (now - sent[seen - 1])
                delays.append(delay)
                self.log_sample(scene, seen, now - start, delay)
            if seen == steps and released and cancelled and ink.all():
                break
            time.sleep(0.001)
        else:
            raise RuntimeError(
                f"incomplete stroke: {painted} reports, release={released}, {seen}/{steps} visible, x={last_x}, expected={xs[-1]}, gaps={np.count_nonzero(~ink)}"
            )
        self.settle()
        if marker and rgb(self.view, self.width - 96, 96 + top, 1, 1)[0, 0, 1] < 200:
            raise RuntimeError("deferred background damage was lost")
        s = self.status()
        self.verify_telemetry(s)
        extra = {}
        if "pen_frames" in s:
            for field in (
                "pen_strokes",
                "pen_contacts",
                "pen_frames",
                "pen_tiles",
                "pen_bytes",
                "pen_frame_samples",
                "pen_ack_samples",
            ):
                extra[field] = s[field] - self.initial[field]
            if (
                not s["pen_pressure_varies"]
                or extra["pen_contacts"] != painted
                or extra["pen_strokes"] != 1
                or not extra["pen_tiles"]
                or not extra["pen_frame_samples"]
                or not extra["pen_ack_samples"]
                or s["interactive_frames"] != self.initial["interactive_frames"]
            ):
                raise RuntimeError(f"unexpected pen or keyboard counters: {extra}")
            for field in ("pen_capture_p95_ms", "pen_frame_p95_ms", "pen_ack_p95_ms"):
                extra[field] = s[field]
        with contextlib.redirect_stderr(io.StringIO()):
            self.report(
                scene,
                p50_ms=round(np.median(delays), 1),
                p95_ms=round(np.percentile(delays, 95), 1),
                max_gap_ms=round(1000 * max(np.diff([start, *visible])), 1),
                events=painted,
                fps=round(len(visible) / self.args.seconds, 1),
                **extra,
            )
        for pixmap in background:
            pixmap.free()
        if self.avc and "pen_frames" in s:
            # Let the temporary Progressive lease expire. The next update
            # must start a clean video reference without losing the stroke.
            time.sleep(0.55)
            self.app.fill_rectangle(self.gc, 96, 832, 64, 64)
            self.source.sync()
            self.settle()
            if self.status()["codec"] != "AVC420" or rgb(self.view, 128, 864 + top, 1, 1)[0, 0, 1] < 200:
                raise RuntimeError("AVC420 did not resume with the new pixels")
            if not (rgb(self.view, left, y + top, int(xs[-1]) - left + 1, 1)[0, :, 1] > 128).all():
                raise RuntimeError("return to video damaged the stroke")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--source", type=Path, default=ROOT)
    parser.add_argument("--client-build", type=Path)
    parser.add_argument("--link", choices=LINKS, default="lan")
    parser.add_argument("--mode", choices=["auto", "off", "low", "medium", "high"], default="auto")
    parser.add_argument("--graphics-codec", choices=["progressive", "avc420"], default="progressive")
    parser.add_argument(
        "--scenes", nargs="+", choices=["idle", "busy", "video"], default=["idle", "busy"]
    )
    parser.add_argument(
        "--size",
        choices=["1920x1080", "2752x1976", "3840x2756"],
        default="1920x1080",
        help="3840x2756 tests a 3840x2160 monitor with 2752x1976 input correction",
    )
    parser.add_argument("--seconds", type=int, choices=range(2, 11), default=3)
    parser.add_argument("--hz", type=int, choices=[30, 60, 120], default=120)
    parser.add_argument("--samples", type=Path)
    parser.add_argument("--snapshots", type=Path, help="Synthetic server telemetry for exporter tests")
    parser.add_argument("--no-planar", action="store_true")
    parser.add_argument("--overlay", action="store_true", help="Enable the embedded X11 cursor")
    parser.add_argument("--udp", action="store_true")
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    parser.set_defaults(depth=30, right=False)
    args = parser.parse_args()
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp(
            "unshare",
            ["unshare", "-Urn", sys.executable, "-B", __file__, *sys.argv[1:], "--parent-net", ns],
        )
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("the benchmark requires a private network namespace")
    FIELDS.extend(
        [
            "max_gap_ms",
            "pen_strokes",
            "pen_contacts",
            "pen_frames",
            "pen_tiles",
            "pen_bytes",
            "pen_frame_samples",
            "pen_capture_p95_ms",
            "pen_frame_p95_ms",
            "pen_ack_samples",
            "pen_ack_p95_ms",
        ]
    )
    with tempfile.TemporaryDirectory() as work, contextlib.ExitStack() as stack:
        lab = PenLab(args, stack, Path(work))
        for scene in args.scenes:
            lab.draw(scene)


if __name__ == "__main__":
    main()
