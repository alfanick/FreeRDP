#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise large scene switches with music and a continuously updating panel.

Use the same dependencies, builds and isolation as TestShadowSpeakerContinuity.
Run these commands with fresh output directories and a fixed client build.

    python3 -B TestShadowTablet.py BUILD --client-build CLIENT --out /tmp/tablet
    python3 -B TestShadowTablet.py BUILD --client-build CLIENT --out /tmp/weak --link weak --wheel

The default link is 90 ms RTT, 3 ms jitter each way, 12/3 Mbps. The weak
link is 300 ms RTT, 2/0.5 Mbps. Use --wheel for client wheel events instead
of automatic scrolling. Both advance 120 steps in four seconds, with one
more second for the final visible position to settle.

Check tiles.csv for stale tiles and session.json for switch times, matching
frame rates and final positions. Scene coverage excludes the moving panel.
t1 through t100 are milliseconds since source paint to first observed coarse
scene coverage (1% through 100%), sampled about every 65 ms. They measure
bright photo vs dark editor, independent of final quality. A failed switch
can leave the next target on screen. already_visible counts such tiles.
Targets never reached or already met before the switch have no times.
The run fails if the image is still stale at a switch boundary, scrolling
never produces a coherent frame or fails to settle, or music breaks up.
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

sys.dont_write_bytecode = True
from TestShadowPredictive import CLOCK, LINKS, Image, X, np, run, still_image, text_image, xtest
from TestShadowSpeakerContinuity import MusicLab, analyze

LINKS["tablet"] = (90, 12, 3, 3, 0)


class TabletLab(MusicLab):
    def prepare(self):
        w, h = self.width, self.height
        self.panel = self.pixmap(text_image(512, 1450))
        self.photo = self.pixmap(still_image(w, h).point(lambda x: 92 + 0.62 * x))
        editor = Image.new("RGB", (w, h + 1024))
        col = text_image(688, h + 1024)
        for x in range(0, w, 688):
            editor.paste(col, (x, 0))
        self.editor = self.pixmap(editor)
        self.panel_frame = -1
        if self.args.wheel:
            self.app.change_attributes(event_mask=X.KeyPressMask | X.ButtonPressMask)
            self.source.sync()
            xtest.fake_input(self.viewer, X.MotionNotify, x=240, y=300)
            self.viewer.sync()
        probes = self.stack.enter_context((self.args.out / "tiles.csv").open("w", newline="", buffering=1))
        self.probes = csv.writer(probes)
        self.probes.writerow(["scene", "seconds", "stale", "total", "top", "bottom"])

    def animate(self, now):
        n = int((now - self.epoch) * 12)
        if n != self.panel_frame:
            self.app.copy_area(self.gc, self.panel, 0, n * 341 % 910, 512, 320, 2176, 1664)
            self.source.flush()
            self.panel_frame = n

    def stale(self, bright):
        # Eight horizontal samples in every tile, at three heights. The
        # photo is light everywhere and the editor mostly dark. Skip the
        # 512x320 dashboard. Sample the partial last tile row as well.
        count = 0
        total = 0
        for y in range(0, self.height, 64):
            height = min(self.height - y, 64)
            rows = []
            for pos in (1, 3, 5):
                row = self.view.get_image(0, y + pos * height // 6, self.width, 1, X.ZPixmap, 0xffffffff).data
                rows.append(np.frombuffer(row, np.uint8)[17::32].reshape(-1, 8))
            # The sixth-darkest pixel resists isolated bright editor glyphs.
            colors = np.partition(np.stack(rows, axis=1).reshape(-1, 24), 5, axis=1)[:, 5]
            if 1664 <= y < 1984:
                colors = np.delete(colors, np.s_[34:42])
            count += int(np.count_nonzero((colors > 75) != bright))
            total += len(colors)
        return count, total

    def switch(self, name, seconds):
        bright = name.startswith("photo")
        initial_stale, total = self.stale(bright)
        self.app.copy_area(self.gc, self.photo if bright else self.editor, 0, 0,
                           self.width, self.height, 0, 0)
        if name == "editor1":
            # Start both scroll markers at zero. Otherwise the first
            # measured split includes arbitrary text from the idle editor.
            self.mark(0, self.height)
        self.panel_frame = -1
        start = CLOCK()
        self.animate(start)
        targets = {}
        next_sample = 0
        while True:
            now = CLOCK()
            self.animate(now)
            final = now - start >= seconds
            if final or now >= next_sample:
                stale, total = self.stale(bright)
                elapsed = CLOCK() - start
                self.probes.writerow((name, round(elapsed, 4), stale, total, "", ""))
                for threshold in (1, 50, 90, 99, 100):
                    limit = total * (100 - threshold)
                    if name != "editor-warm" and stale * 100 <= limit < initial_stale * 100:
                        targets.setdefault(f"t{threshold}", round(elapsed * 1000))
                if final:
                    break
                next_sample = now + 0.065
            time.sleep(0.003)
        self.note(name, start, already_visible=total - initial_stale, stale=stale, total=total, **targets)

    def scroll(self):
        h = self.height
        start = CLOCK()
        index = last = sent = delivered = 0
        splits = []
        bad_since = None
        ages = []
        next_sample = 0
        while CLOCK() - start < 5:
            now = CLOCK()
            due = min(120, 1 + int((now - start) * 30))
            if self.args.wheel:
                while sent < due:
                    xtest.fake_input(self.viewer, X.ButtonPress, detail=5)
                    xtest.fake_input(self.viewer, X.ButtonRelease, detail=5)
                    sent += 1
                self.viewer.flush()
                while self.source.pending_events():
                    event = self.source.next_event()
                    if event.type == X.ButtonPress and event.detail == 5:
                        delivered += 1
                due = delivered
            if due != index:
                index = due
                self.app.copy_area(self.gc, self.editor, 0, 990 - abs(index * 17 % 1980 - 990),
                                   self.width, h, 0, 0)
                self.mark(index, h)
                self.panel_frame = -1
            self.animate(now)
            top, bottom = self.marker(8), self.marker(h - 8)
            when = CLOCK()
            if top != bottom:
                if bad_since is None:
                    bad_since = when
            else:
                if bad_since is not None:
                    splits.append(max(0, when - bad_since - 0.016))
                    bad_since = None
                if last < top <= index and when - start <= 4:
                    last = top
                    ages.append((when - start - (top - 1) / 30) * 1000)
            if when >= next_sample:
                self.probes.writerow(("scroll", round(when - start, 4), "", "", top, bottom))
                next_sample = when + 0.025
            time.sleep(0.003)
        if bad_since is not None:
            splits.append(max(0, when - bad_since - 0.016))
        self.note("scroll", start, wheel_sent=sent, wheel_received=delivered,
                  fps=len(ages) / 4, split_ms=round(sum(splits) * 1000),
                  max_split_ms=round(max(splits, default=0) * 1000),
                  p95_ms=round(np.percentile(ages, 95)) if ages else None,
                  final=[top, bottom], incomplete=(top != 120 or bottom != 120 or sent != delivered))

    def note(self, scene, start, **fields):
        s = self.status()
        entry = dict(scene=scene, start=start, end=CLOCK(), **fields)
        for key in ("frames", "pending_tiles", "pending_text", "pending_image", "speaker_bps",
                    "safe_kbps", "queued_bytes", "speaker_late", "speaker_gap_ms"):
            if key in s:
                entry[key] = s[key]
        self.scenes.append(entry)
        print(json.dumps(entry), file=sys.stderr)

    def workload(self, started):
        self.epoch = CLOCK()
        self.switch("editor-warm", 2)
        self.switch("photo1", 5)
        self.switch("editor1", 4)
        self.scroll()
        self.switch("photo2", 1.5)
        self.switch("editor2", 1.5)
        self.switch("photo3", 1.5)
        self.switch("editor3", 5)
        while CLOCK() - started < self.args.duration:
            self.animate(CLOCK())
            time.sleep(0.005)


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build", type=Path)
    parser.add_argument("--client-build", type=Path)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--link", choices=LINKS, default="tablet")
    parser.add_argument("--udp", action="store_true")
    parser.add_argument("--wheel", action="store_true", help="Drive scrolling through client wheel events")
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    parser.set_defaults(depth=30, size="2752x2064", mode="auto", right=False,
                        samples=None, codec="aac", dynamic_quality=True, duration=30)
    args = parser.parse_args()
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, "-B", __file__,
                             *sys.argv[1:], "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("The tablet test requires its own network namespace")
    args.client_build = args.client_build or args.build
    args.out.mkdir(mode=0o700)
    with tempfile.TemporaryDirectory() as work, contextlib.ExitStack() as stack:
        with contextlib.redirect_stdout(sys.stderr):
            lab = TabletLab(args, stack, Path(work))
            lab.prepare()
            lab.record()
    sys.exit(0 if analyze(args.out) else 1)


if __name__ == "__main__":
    main()
