#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run the music and typing test under controlled server-side CPU contention.

Example on an 8-core machine with SMT siblings 0+8, 1+9, ...:
  python3 -B TestShadowScheduling.py BUILD --client-build BASE --out RESULTS \
      --cpus 4,5 --load 2 --link typical

Choose explicit logical CPU numbers. Only the test server, synthetic contenders
and a normal-priority wakeup probe share this affinity. Other lab tasks avoid
these CPUs and their SMT siblings. With no mask, test the normal unconstrained
server without load. The probe measures timer lateness.
For a separate local interaction diagnostic, add --local-x11. This starts a
third private Xvfb on the same CPUs as the server. local.csv measures synthetic
key down to verified pixel readback, excluding compositor and display latency.
See TestShadowSpeakerContinuity.py for dependencies and audio scoring.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import subprocess
import sys
import tempfile
import time

from TestShadowCommon import stop, xvfb
from TestShadowPredictive import X, XK, isolated_display, rgb, xtest
from TestShadowSpeakerContinuity import CLOCK, LINKS, MusicLab, analyze, run


# Separate interpreters keep the GIL and the graphics fixture out of this
# measurement. Use absolute deadlines and skip missed ticks instead of spinning.
PROBE = """
import sys, time
origin, end = map(float, sys.argv[1:])
tick = 0.010
t = origin + tick
print('time_s,late_ms')
while t < end:
    time.sleep(max(0, t - time.monotonic()))
    now = time.monotonic()
    print(f'{t-origin:.6f},{(now-t)*1000:.6f}')
    t += tick * max(1, 1 + int((now-t)/tick))
"""

CONTENDER = """
import sys, time
start, end = map(float, sys.argv[1:])
time.sleep(max(0, start - time.monotonic()))
while time.monotonic() < end:
    sum(range(10000))
"""


def local_probe(origin, end):
    """Act as an independent local X11 app under the test server's load."""
    with tempfile.TemporaryDirectory() as temp, contextlib.ExitStack() as stack:
        os.environ["XAUTHORITY"] = str(Path(temp) / "xauth")

        def start(*cmd, **kwargs):
            proc = subprocess.Popen(cmd, **kwargs)
            stack.callback(stop, proc)
            return proc

        name, server = xvfb(start, "320x200x24")
        display = isolated_display(name, server)
        stack.callback(display.close)
        win = display.screen().root.create_window(
            0, 0, 320, 200, 0, 24, X.InputOutput, X.CopyFromParent,
            background_pixel=0, event_mask=X.KeyPressMask)
        gc = win.create_gc()
        win.map()
        win.set_input_focus(X.RevertToParent, X.CurrentTime)
        display.sync()
        code = display.keysym_to_keycode(XK.string_to_keysym("a"))
        print("time_s,echo_ms")
        level = 0
        deadline = max(origin, CLOCK())
        while deadline < end:
            time.sleep(max(0, deadline - CLOCK()))
            pressed = CLOCK()
            xtest.fake_input(display, X.KeyPress, code)
            xtest.fake_input(display, X.KeyRelease, code)
            display.flush()
            event = display.next_event()
            # XTEST can deliver an initial keyboard mapping notification.
            while event.type == X.MappingNotify:
                event = display.next_event()
            if event.type != X.KeyPress or event.detail != code:
                raise RuntimeError(f"Unexpected local X11 event {event.type}")
            level = 255 - level
            gc.change(foreground=level * 0x010101)
            win.fill_rectangle(gc, 0, 0, 64, 32)
            pixel = rgb(win, 0, 0, 1, 1)
            seen = CLOCK()
            if not (pixel == level).all():
                raise RuntimeError("local repaint failed")
            print(f"{pressed - origin:.6f},{(seen - pressed) * 1000:.6f}")
            deadline = max(deadline + 0.050, seen)


def siblings(cpu):
    # Linux accepts both individual numbers and contiguous ranges here.
    path = Path(f"/sys/devices/system/cpu/cpu{cpu}/topology/thread_siblings_list")
    for section in path.read_text().strip().split(","):
        lo, _, hi = section.partition("-")
        yield from range(int(lo), int(hi or lo) + 1)


class SchedulingLab(MusicLab):
    def start(self, *cmd, **kwargs):
        # taskset execs the server, so /proc counters still refer to Shadow.
        if "FREERDP_SHADOW_ADAPTIVE" in kwargs.get("env", {}):
            cmd = (*self.args.pin, *cmd)
        return super().start(*cmd, **kwargs)

    def report(self, scene, **values):
        super().report(scene, **values)
        self.scenes[-1]["scheduler"] = {
            k: v for k, v in self.initial.items() if k.startswith("scheduler_")
        }

    def workload(self, started):
        cfg = self.args
        if os.sched_getaffinity(self.shadow.pid) != cfg.server:
            raise RuntimeError("unexpected server CPU mask")
        origin = CLOCK() + 0.15
        end = started + cfg.duration
        margin = (end - origin) / 3 if cfg.step else 0
        start_load, stop_load = origin + margin, end - margin
        with (cfg.out / "probe.csv").open("w") as output:
            helpers = [self.start(*cfg.pin, sys.executable, "-I", "-c", PROBE,
                                  str(origin), str(end), stdout=output)]
            if cfg.local_x11:
                local = self.stack.enter_context((cfg.out / "local.csv").open("w"))
                helpers.append(self.start(*cfg.pin, sys.executable, "-B", __file__,
                                          "--probe-child", str(origin), str(end), stdout=local))
            for _ in range(cfg.load):
                helpers.append(self.start(*cfg.pin, sys.executable, "-I", "-c", CONTENDER,
                                          str(start_load), str(stop_load)))
            metadata = dict(server=sorted(cfg.server), fixture=sorted(os.sched_getaffinity(0)),
                            competitors=cfg.load, load_start=start_load, load_stop=stop_load,
                            local_x11=cfg.local_x11,
                            probe_start=origin, kernel=os.uname().release)
            (cfg.out / "scheduling.json").write_text(json.dumps(metadata, indent=2) + "\n")
            super().workload(started)
            for child in helpers:
                if child.wait(timeout=max(5, end + 5 - CLOCK())):
                    raise RuntimeError("CPU helper failed")


def main():
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument("build", type=Path)
    parser.add_argument("--client-build", type=Path, required=True)
    parser.add_argument("--out", type=Path, required=True)
    parser.add_argument("--link", choices=LINKS, default="lan")
    parser.add_argument("--udp", action="store_true")
    parser.add_argument("--cpus", help="comma-separated logical CPU numbers for the server")
    parser.add_argument("--load", type=int, default=0, help="CPU-bound competitors (0-4)")
    parser.add_argument("--step", action="store_true", help="limit contention to the middle third")
    parser.add_argument("--local-x11", action="store_true", help="also probe a separate local X11 app")
    parser.add_argument("--duration", type=int, default=72)
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    parser.set_defaults(depth=30, size="1920x1080", right=False, keys=32, mode="auto",
                        codec="aac", dynamic_quality=True)
    args = parser.parse_args()
    if not 20 <= args.duration <= 120 or not 0 <= args.load <= 4:
        parser.error("use 20-120 seconds and 0-4 competitors")
    if (args.load and not args.cpus) or (args.step and not args.load):
        parser.error("--load requires --cpus, --step requires --load")
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, "-B", __file__,
                              *sys.argv[1:], "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("The scheduling test requires its own network namespace")
    args.pin = []
    args.server = available = os.sched_getaffinity(0)
    if args.cpus:
        args.server = set(map(int, args.cpus.split(",")))
        if not args.server <= available:
            parser.error("requested CPUs outside inherited affinity")
        fixture = available - {s for cpu in args.server for s in siblings(cpu)}
        if not fixture:
            parser.error("reserve at least one separate physical core for the fixture")
        os.sched_setaffinity(0, fixture)
        args.pin = ["taskset", "-c", args.cpus]
    args.out.mkdir(mode=0o700)
    args.samples = args.out / "samples.csv"
    with tempfile.TemporaryDirectory() as work, contextlib.ExitStack() as stack:
        output = stack.enter_context((args.out / "graphics.csv").open("w", buffering=1))
        with contextlib.redirect_stdout(output):
            SchedulingLab(args, stack, Path(work)).record()
    sys.exit(0 if analyze(args.out) else 1)


if __name__ == "__main__":
    if sys.argv[1:2] == ["--probe-child"]:
        local_probe(*map(float, sys.argv[2:]))
    else:
        main()
