#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Verify editor refinement while a cellular-shaped session returns to Wi-Fi.

Run python3 -B TestShadowHandoff.py BUILD --client-build CLIENT --out RESULTS
with the dependencies of TestShadowSpeakerContinuity.py. Use a fresh output
directory and the same client build for each comparison. Two private displays
and two network namespaces carry real 30-bit X11 to Progressive RDP traffic.
The fixture also records audio from the synthetic source and listener.

A single application paints a static editor 300 ms before the link change.
The default ceiling is 100 Mbps. Use --ceiling 8000 for a constrained
recovery. Another pane scrolls at 10 Hz for 30 s after the switch (44 s at
8 Mbps), then stops to catch regressions during the normal idle cleanup.
handoff.csv samples every second pixel at approximately 250 ms
intervals. handoff.json scores every pixel before motion stops and after
settling. RGB errors are absolute channel differences on the 0–255 scale.
first_sharp_s is the first exact sample relative to the link change.
Key delays measure XTEST injection to visible echoes on a separate line.
"""
import argparse
import contextlib
import csv
import json
import os
from pathlib import Path
import sys
import tempfile
import time

from TestShadowPredictive import CLOCK, LINKS, Image, X, XK, np, rgb, run, text_image, xtest
from TestShadowSpeakerContinuity import MusicLab, analyze

KEYS = 12
FIELDS = ("effective", "scheduler_pressure", "rtt_ms", "ack_ms", "pending_text", "pending_image",
          "pending_tiles", "refined", "upgrades", "planar", "frames", "queued_bytes", "safe_kbps")
SCORES = ("exact_pct", "mae", "text_exact_pct", "text_mae")


class Editor:
    def __init__(self, lab):
        columns, height = 6, 1792
        self.lab = lab
        self.y = 64
        self.width = columns * 512
        self.height = height
        image = Image.new("RGB", (self.width, height))
        tile = text_image(512, height + 512)
        for i in range(columns):
            image.paste(tile, (i * 512, -i * 28))
        self.expected = np.asarray(image).astype("int16")
        self.pixmap = lab.pixmap(image)
        self.drawn = self.sharp = None
        self.lossless = False

    def paint(self, now):
        lab = self.lab
        lab.app.copy_area(lab.gc, self.pixmap, 0, 0, self.width, self.height, 64, self.y)
        lab.source.flush()
        self.drawn = now

    def measure(self, step):
        if self.drawn is None:
            return [None] * len(SCORES)
        actual = rgb(self.lab.view, 64, self.y, self.width, self.height)[::step, ::step]
        expected = self.expected[::step, ::step]
        self.lossless = np.array_equal(actual, expected)
        if self.lossless:
            return [100., 0., 100., 0.]
        diff = np.abs(actual - expected)
        exact = (diff == 0).all(axis=2)
        # Exclude flat editor background when scoring the lettering itself.
        text = expected[:, :, 1] > 80
        return [round(float(v), 4) for v in
                (100 * exact.mean(), diff.mean(), 100 * exact[text].mean(), diff[text].mean())]


class HandoffLab(MusicLab):
    def start(self, *cmd, **kwargs):
        env = kwargs.get("env")
        if env and "FREERDP_SHADOW_ADAPTIVE" in env:
            env["FREERDP_SHADOW_KBPS"] = str(self.args.ceiling)
        return super().start(*cmd, **kwargs)

    def workload(self, started):
        editor = Editor(self)
        side = self.pixmap(text_image(512, 1450))
        self.clear()
        key = self.viewer.keysym_to_keycode(XK.string_to_keysym("a"))
        trace = self.stack.enter_context((self.args.out / "handoff.csv").open("w", buffering=1))
        log = csv.writer(trace, lineterminator="\n")
        log.writerow(["time_s", "scroll_updates", *FIELDS, *SCORES, "keys_seen"])
        sent, latency = [], []
        received = updates = 0
        previous = inactive = switched = None
        frame = -1
        epoch = sample = CLOCK()
        at_off = moving = at_stop = sharp_off = None
        moving_exact = False
        while CLOCK() - epoch < self.args.motion + 9:
            now = CLOCK()
            t = now - epoch - 3.5
            if t < self.args.motion:
                index = int((now - epoch) * 10)
                if index != frame:
                    self.app.copy_area(self.gc, side, 0, (index * 341) % 910, 512, 320, 3264, 384)
                    self.source.flush()
                    frame = index
            elif moving is None:
                status = self.status()
                at_stop = dict(pending_tiles=status["pending_tiles"], refined=status["refined"],
                               effective=status["effective"])
                moving = editor.measure(1)
                moving_exact = editor.lossless
            if t >= -.30 and editor.drawn is None:
                editor.paint(t)
            if t >= 0 and switched is None:
                switched = self.status()["effective"]
                self.shape(*LINKS["wifi"])
            if inactive is not None:
                if len(sent) < KEYS and t < self.args.motion and t >= inactive + 2 + .18 * len(sent):
                    sent.append(CLOCK())
                    xtest.fake_input(self.viewer, X.KeyPress, key)
                    xtest.fake_input(self.viewer, X.KeyRelease, key)
                    self.viewer.flush()
            while self.source.pending_events():
                event = self.source.next_event()
                if event.type == X.KeyPress and event.detail == key:
                    if received >= len(sent):
                        raise RuntimeError("duplicate key")
                    self.gc.change(foreground=(1 << self.depth) - 1)
                    self.app.fill_rectangle(self.gc, 3264 + received * 20, 1024, 12, 24)
                    self.source.flush()
                    received += 1
            if len(sent) > len(latency):
                strip = rgb(self.view, 3264, 1024, KEYS * 20, 24)
                stamp = CLOCK()
                while len(sent) > len(latency):
                    x = len(latency) * 20
                    if strip[:, x:x + 12, 1].mean() < 128:
                        break
                    latency.append(round((stamp - sent[len(latency)]) * 1000, 2))
            if now >= sample and len(sent) == len(latency):
                status = self.status()
                scores = editor.measure(2)
                if t >= 0 and status["effective"] == "off" and inactive is None:
                    inactive = t
                    at_off = dict(exact_pct=scores[0], mae=scores[1], lossless=editor.lossless,
                                  pending_tiles=status["pending_tiles"], refined=status["refined"])
                if editor.sharp is None and editor.lossless:
                    editor.sharp = round(t, 3)
                # CPU pressure can reactivate the predictor briefly, even after the
                # network handoff finished. Check recovery throughout the motion.
                if (inactive is not None and sharp_off is None and t < self.args.motion and
                        editor.lossless and status["effective"] == "off"):
                    sharp_off = round(t, 3)
                panel = rgb(self.view, 3264, 384, 384, 60)
                if (inactive is not None and t < self.args.motion and not np.array_equal(panel, previous)):
                    updates += 1
                previous = panel
                log.writerow([round(t, 3), updates, *(status[k] for k in FIELDS),
                              *scores, len(latency)])
                sample = now + .25
            time.sleep(.003 if len(sent) > len(latency) else .007)

        quiet = editor.measure(1)
        passed = (switched != "off" and inactive is not None and updates >= 10 and
                  received == len(latency) == KEYS and max(latency) < 1000 and
                  not at_off["lossless"] and sharp_off is not None and
                  moving_exact and editor.lossless)
        report = dict(passed=passed, before_switch=switched, auto_off_s=inactive,
                      painted_s=editor.drawn, sharp_while_off_s=sharp_off,
                      ceiling_kbps=self.args.ceiling, moving_exact=moving_exact, quiet_exact=editor.lossless,
                      fields=SCORES, moving=moving, quiet=quiet, scroll_updates=updates,
                      at_off=at_off, at_stop=at_stop, first_sharp_s=editor.sharp, keys_ms=latency,
                      key_p95_ms=round(float(np.percentile(latency, 95)), 2) if latency else None)
        (self.args.out / "handoff.json").write_text(json.dumps(report, indent=2) + "\n")
        self.scenes.append(dict(scene="handoff", start=epoch, end=CLOCK(), incomplete=not passed))
        print(json.dumps(report), file=sys.stderr)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--client-build", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--ceiling", type=int, default=100000, choices=(8000, 100000, 250000))
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    parser.set_defaults(depth=30, size="3840x2160", mode="auto", right=False,
                        samples=None, codec="aac", dynamic_quality=True,
                        udp=False, link="typical")
    args = parser.parse_args()
    args.motion = 44 if args.ceiling == 8000 else 30
    args.duration = args.motion + 16
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, "-B", __file__,
                              *sys.argv[1:], "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("The handoff test requires its own network namespace")
    args.client_build = args.client_build or args.build
    args.out.mkdir(mode=0o700)
    with tempfile.TemporaryDirectory() as work, contextlib.ExitStack() as stack:
        output = stack.enter_context((args.out / "graphics.csv").open("w", buffering=1))
        with contextlib.redirect_stdout(output):
            HandoffLab(args, stack, Path(work)).record()
    sys.exit(0 if analyze(args.out) else 1)


if __name__ == "__main__":
    main()
