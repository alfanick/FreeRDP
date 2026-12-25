#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure cursor motion through the depth-30 desktop overlay and xfreerdp.

Run TestShadowCursor.py BUILD --client-build BASELINE --link typical.
Uses TestShadowPredictive.py's isolated displays, network and synthetic
workloads. The client sends 60 moves per second over RDP. Each move has a
unique position so skipping stale updates is fine. Sample the viewer pixels
without the local hardware cursor. Measure input-to-visible delay for each
distinct position, visible positions per second of source motion and the
longest pause between updates. Require a single cursor at the final position.
Use --verify-shapes to additionally require a shape and hotspot change,
hiding and reappearance at rest on an otherwise unchanged desktop.
"""

import argparse
import contextlib
import io
import os
from pathlib import Path
import sys
import tempfile
import time

from TestShadowPredictive import CLOCK, FIELDS, LINKS, Lab, X, movie_frame, np, rgb, run, text_image, xtest


class CursorLab(Lab):
    def start(self, *cmd, **kwargs):
        env = kwargs.get("env")
        if env and "FREERDP_SHADOW_ADAPTIVE" in env:
            env["FREERDP_SHADOW_CURSOR"] = "1"
        return super().start(*cmd, **kwargs)

    def report(self, scene, **values):
        # Use the common CSV schema without dumping a full status snapshot.
        with contextlib.redirect_stderr(io.StringIO()):
            super().report(scene, **values)

    def square(self, size=16, hotspot=0, visible=True):
        shape = self.source.screen().root.create_pixmap(size, size, 1)
        gc = shape.create_gc(foreground=int(visible))
        shape.fill_rectangle(gc, 0, 0, size, size)
        cursor = shape.create_cursor(shape, (65535,) * 3, (0,) * 3, hotspot, hotspot)
        gc.free()
        shape.free()
        return cursor

    def connect(self, source, viewer):
        # A square gives each step a robust hit point even under lossy encoding.
        self.cursor = self.square()
        self.source.screen().root.change_attributes(cursor=self.cursor)
        self.source.sync()
        super().connect(source, viewer)

    def verify_shapes(self):
        self.clear()
        position = self.root.query_pointer()
        x, y = position.root_x, position.root_y
        # No motion, synthetic click, new damage or request for a redraw may
        # conceal an XFixes event left in the capture thread's Xlib queue.
        for name, cursor, start, end in (
            ("shifted", self.square(24, 20), 4, 28),
            ("hidden", self.square(visible=False), 0, 0),
            ("restored", self.cursor, 24, 40),
        ):
            expected = np.zeros((48, 48), dtype=bool)
            expected[start:end, start:end] = True
            self.app.change_attributes(cursor=cursor)
            self.source.sync()
            deadline = CLOCK() + 4
            while True:
                pixels = rgb(self.view, x - 24, y - 24, 48, 48)
                if np.array_equal(pixels[:, :, 1] > 128, expected):
                    break
                if CLOCK() > deadline:
                    raise TimeoutError(f"Viewer missed {name} cursor at rest")
                time.sleep(0.02)

    def track(self, scene):
        count = self.args.seconds * 60
        # A single X read covers the whole path, including any stale copies.
        index = np.arange(count + 1)
        row, col = np.divmod(index, (self.width - 64) // 16)
        col = np.where(row % 2, (self.width - 64) // 16 - col - 1, col)
        xs = 32 + col * 16
        ys = 32 + row * 24

        def move(i):
            xtest.fake_input(self.viewer, X.MotionNotify, x=int(xs[i]), y=int(ys[i]))
            self.viewer.sync()

        def visible():
            track = rgb(self.view, 0, 32, self.width, int(ys[-1]) - 32 + 16)
            return np.flatnonzero(track[ys - 32 + 8, xs + 8, 1] > 128)

        if scene == "video":
            frames = [self.pixmap(movie_frame(i, 1280, 720)) for i in range(30)]
        elif scene == "busy":
            frames = [self.pixmap(text_image(768, 1450))]
        else:
            frames = []

        self.clear()
        timeout = CLOCK() + 5
        while visible().tolist() != [0]:
            if CLOCK() > timeout:
                raise TimeoutError("Missing initial desktop cursor")
            move(0)
            time.sleep(0.05)

        self.settle()
        sent = [CLOCK()]
        delays, updates = [], []
        last = 0
        background = -1
        repeat = count + 2
        start = self.begin()
        while last != count:
            now = CLOCK()
            elapsed = now - start
            if elapsed > self.args.seconds + 10:
                raise TimeoutError(f"Last visible cursor position {last} of {count}")
            if len(sent) <= count and elapsed >= len(sent) / 60:
                sent.append(now)
                move(len(sent) - 1)
            elif len(sent) > count and elapsed >= repeat / 60 and repeat <= count + 6:
                # xfreerdp can coalesce a final isolated warp. Hold the same
                # target without a click or any keyboard-priority signal.
                move(count)
                repeat += 2
            frame = int(elapsed * (30 if scene == "video" else 18))
            if frames and frame != background and elapsed < self.args.seconds:
                if scene == "video":
                    self.app.copy_area(self.gc, frames[frame % 30], 0, 0, 1280, 720, 0, 256)
                else:
                    self.app.copy_area(self.gc, frames[0], 0, (frame * 341) % 910, 768, 448, *self.other)
                self.source.flush()
                background = frame

            found = visible()
            if len(found) == 1 and last < found[0] < len(sent):
                last = int(found[0])
                updates.append(CLOCK())
                delays.append(1000 * (updates[-1] - sent[last]))
                self.log_sample(scene, last, sent[last] - start, delays[-1])
            time.sleep(0.003)

        if len(updates) < 2:
            raise RuntimeError("No intermediate cursor updates")
        prioritized = self.status().get("pointer_frames")
        if prioritized is not None:
            prioritized -= self.initial["pointer_frames"]
        self.report(
            scene,
            pointer_frames=prioritized,
            p50_ms=round(np.median(delays), 2),
            p95_ms=round(np.percentile(delays, 95), 2),
            max_gap_ms=round(1000 * max(np.diff(updates)), 2),
            final_ms=round(delays[-1], 2),
            events=len(updates),
            fps=round(len(updates) / self.args.seconds, 2),
        )
        self.settle()
        if visible().tolist() != [count]:
            raise RuntimeError("Cursor moved back or left a trail after motion")
        for frame in frames:
            frame.free()


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("build", type=Path)
    parser.add_argument("--client-build", type=Path)
    parser.add_argument("--link", choices=LINKS, default="typical")
    parser.add_argument("--mode", choices=["auto", "off", "low", "medium", "high"], default="auto")
    parser.add_argument("--samples", type=Path)
    parser.add_argument("--seconds", type=int, choices=range(3, 13), default=6)
    parser.add_argument(
        "--scenes", nargs="+", choices=["idle", "busy", "video"], default=["idle", "busy", "video"]
    )
    parser.add_argument("--udp", action="store_true")
    parser.add_argument("--verify-shapes", action="store_true")
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    parser.set_defaults(depth=30, size="1920x1080", right=False)
    args = parser.parse_args()
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp(
            "unshare",
            ["unshare", "-Urn", sys.executable, "-B", __file__, *sys.argv[1:], "--parent-net", ns],
        )
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("the benchmark requires a private network namespace")
    FIELDS.extend(["max_gap_ms", "final_ms", "pointer_frames"])
    with tempfile.TemporaryDirectory() as work, contextlib.ExitStack() as stack:
        lab = CursorLab(args, stack, Path(work))
        for scene in args.scenes:
            lab.track(scene)
        if args.verify_shapes:
            lab.verify_shapes()


if __name__ == "__main__":
    main()
