#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
# Modified by the Console RDP project, 2026.
"""Reproduce typing, motion and image tests on a private, shaped RDP connection.

Run python3 -B server/shadow/test/TestShadowPredictive.py BUILD --link typical
where BUILD contains winpr-hash, the Shadow CLI and xfreerdp. Requirements
are the same as TestShadowMotion.py plus Xvfb, xauth, ethtool, unshare,
nsenter and iproute2 with netem support. Only disposable displays are used.
CSV goes to stdout. All times use a single local monotonic clock.

The server and client sit in different private network namespaces. Each
direction has its own rate, delay and queue. No host route or host qdisc
changes. The default server fixture is a depth-30, 1920x1080 desktop.
For a before/after comparison pin --client-build to the same tree. Use
--mode auto on each build, --mode sharp for a sharper baseline, --mode
ewma for the simple estimator, and --mode off to check legacy behavior.
Use --codec avc420 for AVC420 with Progressive updates, --kbps to set the
bandwidth ceiling, and --link 5g for 150 ms RTT with jitter and packet loss.

Typing p50/p95 measure XTEST key down to a visible line through that glyph, in ms.
Exact % measures pixel-identical glyph cells 400 ms after the final echo.
Stable/stream p50/p95 measure each line from app draw to visible text.
Those scenes use exact % of RGB pixels with another pane still moving.
Motion p50/p95 measure age of matching top/bottom markers in ms. Mismatch
covers split markers lasting over 16 ms and FPS excludes the first second.
Image rows report full RGB PSNR (dB) at arrival and after --seconds with
other activity. CPU % covers the entire server, where 100% means one core.
Predictive CPU % uses the server's own per-peer accounting. Down/up kbytes
include protocol and link overhead. Data are synthetic, results depend on
scheduler timing, hardware, network emulation and the chosen client build.
"""

import argparse
import contextlib
import csv
import json
import os
from pathlib import Path
import secrets
import socket
import struct
import subprocess
import sys
import tempfile
import time

os.environ["OPENBLAS_NUM_THREADS"] = "1"
import numpy as np
from PIL import Image, ImageDraw, ImageFont
from Xlib import X, XK, display
from Xlib.ext import xtest

from TestShadowCommon import await_ready, run, stop, xvfb
from TestShadowMotion import upload

# RTT (ms), server->client, client->server (Mbit/s), jitter (ms), loss (%).
LINKS = {
    "lan": (2, 1000, 1000, 0, 0),
    "wifi": (15, 100, 50, 0, 0),
    "good": (70, 30, 10, 0, 0),
    "typical": (150, 8, 3, 0, 0),
    "5g": (150, 8, 3, 4, 0.1),
    "weak": (300, 2, 0.5, 0, 0),
    "unstable": (80, 20, 5, 4, 0.1),
}
CLOCK = time.monotonic
SERVER = "192.0.2.1"
PORT = 39382
FIELDS = (
    "link mode transport size depth scene seconds cpu_pct down_kbytes up_kbytes "
    "p50_ms p95_ms events exact_pct fps mismatch_pct psnr_initial psnr_final "
    "frames copies refined pending rtt_ms ack_ms "
    "effective pressure safe_kbps predictive_cpu_pct budget_exhaustions "
    "interactive_frames interactive_bytes pending_text pending_image video_target_fps video_divisor"
).split()


def isolated_display(number, process):
    conn = display.Display(number)
    try:
        sock = conn.display.socket
        cred = sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("iII"))
        pid, uid, _ = struct.unpack("iII", cred)
        if sock.family != socket.AF_UNIX or pid != process.pid or uid != os.geteuid():
            raise RuntimeError("Refusing display outside this benchmark")
        return conn
    except Exception:
        conn.close()
        raise


def rgb(window, x, y, w, h):
    raw = window.get_image(x, y, w, h, X.ZPixmap, 0xFFFFFFFF).data
    return np.frombuffer(raw, np.uint8).reshape(h, w, 4)[:, :, 2::-1]


def psnr(actual, expected):
    mse = np.mean((actual.astype(np.float32) - expected) ** 2)
    return round(10 * np.log10(255**2 / mse), 2) if mse else float("inf")


def text_image(width, height):
    image = Image.new("RGB", (width, height), "#171d28")
    font = ImageFont.truetype("DejaVuSansMono.ttf", 21)
    draw = ImageDraw.Draw(image)
    for i in range(height // 28):
        line = f"{i:04d}  " + " " * (i % 7) + f"result[{i:02d}] = index * {i * 811 + 13:06d}"
        draw.text((16, i * 28), line, font=font, fill=["#f6f5ff", "#98ebbd", "#8cd2ff"][i % 3])
    return image


def still_image(w, h):
    rng = np.random.default_rng(716)
    image = np.zeros((h, w, 3), dtype=np.float32)
    for block, weight in ((120, 0.45), (36, 0.25), (12, 0.17), (3, 0.1), (1, 0.03)):
        tiles = rng.integers(0, 256, (h // block, w // block, 3), dtype=np.uint8)
        image += weight * np.asarray(Image.fromarray(tiles).resize((w, h), Image.Resampling.BICUBIC))
    return Image.fromarray(image.astype(np.uint8))


def movie_frame(index, w, h):
    # Smooth animated texture with several independently moving objects.
    # This cannot be reduced to one scroll copy.
    y, x = np.mgrid[0:48, 0:80]
    phase = index * np.pi / 15
    layers = [100 + 55 * np.sin(x / 7 + phase + k) + 42 * np.cos(y / 5 - phase + k) for k in (0, 2, 4)]
    image = Image.fromarray(np.stack(layers, axis=2).astype(np.uint8)).resize((w, h))
    draw = ImageDraw.Draw(image)
    for i in range(12):
        px = (w - 120) * (0.5 + 0.47 * np.sin(phase + i * 7))
        py = (h - 120) * (0.5 + 0.48 * np.cos(phase + i * 5))
        draw.ellipse((px, py, px + 100, py + 100), fill=(i * 21, 228, 128))
    return image


class Lab:
    server = SERVER
    peer = "192.0.2.2"

    def __init__(self, args, stack, work):
        self.args = args
        self.width, self.height = map(int, args.size.split("x"))
        self.depth = args.depth
        # The right-hand variant places the competitor first in raster order.
        self.active = (960, 384) if args.right else (128, 128)
        self.other = (128, 128) if args.right else (1024, 384)
        if self.width == 1280:
            self.active = (self.width - args.keys * 20 - 32, 544) if args.right else (128, 128)
            self.other = (64, 64) if args.right else (704, 352)
        self.avc = getattr(args, "graphics_codec", "progressive") == "avc420"
        self.work = work
        self.stack = stack
        fields = FIELDS.copy()
        if self.avc:
            fields.insert(fields.index("transport") + 1, "codec")
        self.output = csv.DictWriter(sys.stdout, fieldnames=fields, lineterminator="\n")
        self.output.writeheader()
        self.collapsed = self.recovered = False
        if args.samples:
            self.samples = csv.writer(stack.enter_context(args.samples.open("w", newline="", buffering=1)))
            self.samples.writerow(["link", "mode", "scene", "index", "time_s", "latency_ms"])
        for name in list(os.environ):
            if name.startswith("FREERDP_SHADOW_") or name in ("DISPLAY", "WAYLAND_DISPLAY"):
                del os.environ[name]
        os.environ.update(
            HOME=str(work),
            XDG_RUNTIME_DIR=str(work),
            XDG_CONFIG_HOME=str(work / "config"),
            XDG_CACHE_HOME=str(work / "cache"),
            XDG_STATE_HOME=str(work / "state"),
            XAUTHORITY=str(work / "xauth"),
            DBUS_SESSION_BUS_ADDRESS="unix:path=/nonexistent",
            DBUS_SYSTEM_BUS_ADDRESS="unix:path=/nonexistent",
            LIBGL_ALWAYS_SOFTWARE="1",
            PIPEWIRE_RUNTIME_DIR=str(work),
            PULSE_SERVER="unix:/nonexistent",
        )
        self.network()
        srcname, self.source = self.xserver(args.depth)
        viewername, self.viewer = self.xserver(24)
        self.connect(srcname, viewername)
        self.root = self.source.screen().root
        self.gc = self.root.create_gc(graphics_exposures=False)
        self.app = self.root.create_window(
            0,
            0,
            self.width,
            self.height,
            0,
            args.depth,
            X.InputOutput,
            X.CopyFromParent,
            background_pixel=0,
            event_mask=X.KeyPressMask,
        )
        self.app.map()
        self.app.set_input_focus(X.RevertToParent, X.CurrentTime)
        self.root.change_property(
            self.source.intern_atom("_NET_ACTIVE_WINDOW"),
            self.source.intern_atom("WINDOW"),
            32,
            [self.app.id],
        )
        self.source.sync()
        self.view.set_input_focus(X.RevertToParent, X.CurrentTime)
        xtest.fake_input(self.viewer, X.MotionNotify, x=self.width - 2, y=self.height - 2)
        self.viewer.sync()

    def start(self, *cmd, **kwargs):
        kwargs.setdefault("stdout", sys.stderr)
        process = subprocess.Popen(cmd, **kwargs)
        self.stack.callback(stop, process)
        return process

    def network(self):
        # Use PID namespace handles rather than global /run/netns names.
        peer = self.start("unshare", "-n", "sleep", "infinity")
        path = Path(f"/proc/{peer.pid}/ns/net")
        await_ready(peer, lambda: os.readlink(path) != os.readlink("/proc/self/ns/net"), "unshare")
        self.ns = ["nsenter", "-n", "-t", str(peer.pid)]
        run("ip", "link", "add", "down0", "type", "veth", "peer", "name", "up0")
        run("ip", "link", "set", "up0", "netns", str(peer.pid))
        for prefix, dev, ip in [([], "down0", self.server), (self.ns, "up0", self.peer)]:
            run(*prefix, "ip", "link", "set", "lo", "up")
            run(*prefix, "ip", "addr", "add", ip + "/30", "dev", dev)
            run(*prefix, "ip", "link", "set", dev, "mtu", "1280", "up")
            run(*prefix, "ethtool", "-K", dev, "tso", "off", "gso", "off", "gro", "off")
        self.shape(*LINKS[self.args.link])

    def shape(self, rtt, down, up, jitter, loss):
        for prefix, dev, rate in [([], "down0", down), (self.ns, "up0", up)]:
            # Bound backlog to a BDP plus ~200 ms of extra queue.
            limit = max(32, int(rate * (rtt / 2 + 200) / 10))
            cmd = [
                *prefix,
                "tc",
                "qdisc",
                "replace",
                "dev",
                dev,
                "root",
                "netem",
                "limit",
                str(limit),
                "delay",
                f"{rtt / 2}ms",
            ]
            if jitter:
                cmd.extend([f"{jitter}ms", "loss", f"{loss}%", "seed", "716"])
            run(*cmd, "rate", f"{rate}mbit")

    def xserver(self, depth):
        name, proc = xvfb(self.start, f"{self.args.size}x{depth}")
        conn = isolated_display(name, proc)
        self.stack.callback(conn.close)
        return name, conn

    def client_options(self):
        return ()

    def connect(self, source, viewer):
        args = self.args
        build = args.build.resolve()
        client = (args.client_build or build).resolve()
        password = secrets.token_hex(16)
        sam = self.work / "SAM"
        sam.write_bytes(
            run(client / "winpr/tools/hash-cli/winpr-hash", "-u", "tester", "-p", password, "-f", "sam")
        )
        env = dict(
            os.environ,
            DISPLAY=source,
            FREERDP_SHADOW_ADAPTIVE="1",
            FREERDP_SHADOW_KBPS=str(getattr(args, "kbps", 100000)),
            FREERDP_SHADOW_CONTROL="1",
            FREERDP_SHADOW_INTERFACE="down0",
            FREERDP_SHADOW_QUALITY="sharp" if args.mode == "sharp" else "auto",
            FREERDP_SHADOW_PREDICTIVE="auto" if args.mode in ("sharp", "ewma") else args.mode,
            FREERDP_SHADOW_UDP=str(int(args.udp)),
        )
        if args.mode == "ewma":
            env["FREERDP_SHADOW_PREDICTIVE_FILTER"] = "ewma"
        self.shadow = self.start(
            build / "server/shadow/cli/freerdp-shadow-cli",
            f"/port:{PORT}",
            "/monitors:0",
            f"/bind-address:{self.server}",
            "/sec:nla",
            f"/sam-file:{sam}",
            "+auth",
            "+may-view",
            "+may-interact",
            "/max-connections:1",
            env=env,
        )
        await_ready(self.shadow, lambda: b"%down0" in run("ss", "-lnt", f"sport = :{PORT}"))
        avc = "on" if self.avc else "off"
        self.client = self.start(
            *self.ns,
            client / "client/X11/xfreerdp",
            f"/v:{self.server}:{PORT}",
            "/u:tester",
            "/d:",
            "/from-stdin",
            "/cert:ignore",
            "/sec:nla",
            f"/size:{args.size}",
            "-clipboard",
            "/multitransport:udp",
            *self.client_options(),
            f"/gfx:AVC420:{avc},AVC444:off,progressive:on,HEVC:off,AV1:off",
            stdin=subprocess.PIPE,
            env=dict(os.environ, DISPLAY=viewer),
        )
        with self.client.stdin:
            self.client.stdin.write((password + "\n").encode())
        endpoint = self.work / "freerdp-shadow-control.sock"
        self.control = self.stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
        self.control.settimeout(4)
        self.control.bind(str(self.work / "probe"))
        until = CLOCK() + 40
        while not endpoint.is_socket():
            self.check()
            if CLOCK() >= until:
                raise TimeoutError("RDP handshake stalled")
            time.sleep(0.1)
        self.control.connect(str(endpoint))
        self.view = None
        s = {}
        while CLOCK() < until:
            self.check()
            for window in self.viewer.screen().root.query_tree().children:
                if (
                    window.get_attributes().map_state == X.IsViewable
                    and window.get_geometry().width == self.width
                ):
                    self.view = window
                    break
            s = self.status()
            if self.view and s["frames"] and (not args.udp or s["udp_ready"]):
                if not self.avc and s["codec"] != "Progressive":
                    raise RuntimeError("expected Progressive")
                if self.avc and s["negotiated_codec"] != "AVC":
                    raise RuntimeError(f"expected AVC420, got {s['negotiated_codec']}")
                if s["quality"] != env["FREERDP_SHADOW_QUALITY"]:
                    raise RuntimeError(f"unexpected quality setting {s['quality']}")
                if "predictive" in s and s["predictive"] != env["FREERDP_SHADOW_PREDICTIVE"]:
                    raise RuntimeError(f"unexpected predictive setting {s['predictive']}")
                if args.mode not in ("auto", "sharp") and "predictive" not in s:
                    raise RuntimeError("this build lacks predictive control")
                return
            time.sleep(0.1)
        raise TimeoutError(f"No first frame with requested transport, got {s}")

    def check(self):
        for process in [self.shadow, self.client]:
            if process.poll() is not None:
                raise RuntimeError(f"{process.args[0]} exited early")

    def status(self):
        self.check()
        self.control.send(b"status")
        return json.loads(self.control.recv(8192))

    def counters(self):
        proc = Path(f"/proc/{self.shadow.pid}/stat").read_text().rsplit(")", 1)[1].split()
        cpu = (int(proc[11]) + int(proc[12])) / os.sysconf("SC_CLK_TCK")
        stats = Path("/proc/net/dev").read_text().partition("down0:")[2].split()
        return CLOCK(), cpu, int(stats[8]), int(stats[0])

    def begin(self):
        # Short typing scenes can end during a simulated outage.
        if self.collapsed and not self.recovered:
            self.shape(*LINKS["unstable"])
        self.collapsed = self.recovered = False
        self.initial = self.status()
        self.before = self.counters()
        return self.before[0]

    def report(self, scene, **values):
        start, base, sent, received = self.before
        now, cpu, down, up = self.counters()
        elapsed = now - start
        s = self.status()
        print(scene, json.dumps(s, separators=(",", ":")), file=sys.stderr)
        row = dict(
            link=self.args.link,
            mode=self.args.mode,
            transport=s["transport"],
            size=self.args.size,
            depth=self.depth,
            scene=scene,
            seconds=round(elapsed, 3),
            cpu_pct=round(100 * (cpu - base) / elapsed, 2),
            down_kbytes=round((down - sent) / 1000),
            up_kbytes=round((up - received) / 1000),
            ack_ms=s["ack_ms"],
            rtt_ms=s["rtt_ms"],
            pending=s["pending_tiles"],
        )
        for field, key in [("frames", "frames"), ("copies", "moves"), ("refined", "refined")]:
            row[field] = s[key] - self.initial[key]
        if self.avc:
            # The last update may use Progressive even on an AVC connection.
            if s["negotiated_codec"] != "AVC":
                raise RuntimeError("lost AVC420 negotiation")
            row["codec"] = s["codec"]
        if self.args.udp and (s["transport"] != "UDP" or not s["udp_gfx"]):
            raise RuntimeError("lost UDP graphics transport")
        if "predictive" in s:
            for key in (
                "effective",
                "pressure",
                "safe_kbps",
                "pending_text",
                "pending_image",
                "video_target_fps",
                "video_divisor",
            ):
                row[key] = s[key]
            for key in ("budget_exhaustions", "interactive_frames", "interactive_bytes"):
                row[key] = s[key] - self.initial[key]
            spent = s["predictive_cpu_us"] - self.initial["predictive_cpu_us"]
            row["predictive_cpu_pct"] = round(spent / (elapsed * 10000), 3)
        self.output.writerow(dict(row, **values))
        sys.stdout.flush()

    def log_sample(self, scene, index, timestamp, latency):
        if self.args.samples:
            self.samples.writerow(
                [self.args.link, self.args.mode, scene, index, round(timestamp, 5), round(latency, 3)]
            )

    def clear(self):
        self.gc.change(foreground=0)
        self.app.fill_rectangle(self.gc, 0, 0, self.width, self.height)
        self.source.sync()
        self.settle()

    def settle(self):
        time.sleep(0.22)
        end = CLOCK() + 6
        previous = {}
        while CLOCK() < end:
            status = self.status()
            # Detail passes may continue while the screen is still. Wait
            # for primary content, leaving refinement enabled on both builds.
            refining = status["refined"] > previous.get("refined", status["refined"])
            if self.graphics_ready(status, refining):
                return
            previous = status
            time.sleep(0.1)
        raise TimeoutError(f"Graphics queue failed to drain {status}")

    def graphics_ready(self, status, refining):
        return not status["queued_bytes"] and (not status["pending_frames"] or refining)

    def pixmap(self, image):
        source = upload(self.root, self.gc, image, self.depth)
        self.source.sync()
        return source

    def change_link(self, elapsed):
        if self.args.link != "unstable":
            return
        if elapsed >= 1.1 and not self.collapsed:
            self.shape(400, 2, 0.5, 12, 0.4)
            self.collapsed = True
        if elapsed >= 2.7 and not self.recovered:
            self.shape(*LINKS["unstable"])
            self.recovered = True

    def typing(self, scene):
        # Distinct glyphs are only painted by handling remote KeyPress events.
        # Require a contiguous line, including multiple echoes in one frame.
        mixed = scene != "typing"
        w, h, speed = (768, 448, 18) if scene == "busy" else (512, 320, 12)
        count = self.args.keys
        text = ("abcdefghijkmnpqrstuvwxyz" * 2)[:count]
        codes = [self.viewer.keysym_to_keycode(XK.string_to_keysym(ch)) for ch in text]
        image = Image.new("RGB", (count * 20, 32))
        draw = ImageDraw.Draw(image)
        font = ImageFont.truetype("DejaVuSansMono.ttf", 23)
        for i, char in enumerate(text):
            draw.text((i * 20 + 2, 0), char, font=font, fill="white")
        expected = np.asarray(image)
        glyphs = self.pixmap(image)
        # Deliberately place a dense, updating text pane inside the same window.
        competing = self.pixmap(text_image(w, 1450)) if mixed else None
        px, py = self.other
        competitor = min(px, self.width - w), min(py, self.height - h)
        x, y = self.active
        self.clear()
        pressed, latencies = [], []
        delivered = 0
        last_frame = -1
        until = 0
        start = self.begin()
        while len(latencies) < count or CLOCK() < until:
            now = CLOCK()
            elapsed = now - start
            if elapsed > count * 0.12 + 14:
                raise TimeoutError(f"typed {len(pressed)}, app got {delivered}, viewer got {len(latencies)}")
            if len(pressed) < count and elapsed >= 0.12 * len(pressed) + (0.7 if mixed else 0.2):
                key = codes[len(pressed)]
                pressed.append(now)
                xtest.fake_input(self.viewer, X.KeyPress, key)
                xtest.fake_input(self.viewer, X.KeyRelease, key)
                self.viewer.flush()
            while self.source.pending_events():
                event = self.source.next_event()
                if event.type != X.KeyPress:
                    continue
                if delivered >= count or event.detail != codes[delivered]:
                    raise RuntimeError("unexpected or duplicate key")
                self.app.copy_area(self.gc, glyphs, delivered * 20, 0, 20, 32, x + delivered * 20, y)
                delivered += 1
                self.source.flush()
            frame = int(elapsed * speed)
            if mixed and frame != last_frame and elapsed < count * 0.12 + 0.9:
                self.app.copy_area(self.gc, competing, 0, (frame * 341) % 910, w, h, *competitor)
                self.source.flush()
                last_frame = frame
            if mixed:
                self.change_link(elapsed)
            if len(latencies) < len(pressed):
                echo = rgb(self.view, x, y, count * 20, 32)
                stamp = CLOCK()
                while len(latencies) < len(pressed):
                    i = len(latencies)
                    cell = echo[:, i * 20 : (i + 1) * 20]
                    if np.count_nonzero(cell[:, :, 1] > 96) < 8:
                        break
                    latencies.append((stamp - pressed[i]) * 1000)
                    self.log_sample(scene, i, pressed[i] - start, latencies[-1])
                    until = stamp + 0.4
            time.sleep(0.002)
        if delivered != count:
            raise RuntimeError("viewer registered a stale glyph before the corresponding key arrived")
        actual = rgb(self.view, x, y, count * 20, 32)
        exact = (actual == expected).reshape(32, count, 20, 3).all(axis=(0, 2, 3))
        self.report(
            scene,
            p50_ms=round(np.median(latencies), 2),
            p95_ms=round(np.percentile(latencies, 95), 2),
            events=delivered,
            exact_pct=round(100 * exact.mean(), 2),
        )
        glyphs.free()
        if competing:
            competing.free()

    def output_pane(self, stream):
        # Both panes live inside one focused X window. The foreground is
        # either a static editor or a simulated reply streamed after Return.
        width, lines = 512, 22
        h = lines * 28
        x, y = self.active
        if self.width == 1280:
            x, y = (704 if self.args.right else 128), 64
        scene = "stream" if stream else "stable"
        panel = text_image(width, h)
        expected = np.asarray(panel)
        reply = self.pixmap(panel)
        competing = self.pixmap(text_image(512, 1450))
        self.clear()
        key = self.viewer.keysym_to_keycode(XK.XK_Return)
        submitted = False
        sent, latencies = [], []
        first = None
        received = None
        last_frame = -1
        start = self.begin()
        while True:
            now = CLOCK()
            elapsed = now - start
            if elapsed > self.args.seconds + 14:
                raise TimeoutError("missing reply at viewer")
            frame = int(elapsed * 12)
            if frame != last_frame:
                self.app.copy_area(self.gc, competing, 0, (frame * 341) % 910, 512, 320, *self.other)
                self.source.flush()
                last_frame = frame
            if not submitted and elapsed >= 0.7:
                submitted = True
                if stream:
                    xtest.fake_input(self.viewer, X.KeyPress, key)
                    xtest.fake_input(self.viewer, X.KeyRelease, key)
                    self.viewer.flush()
                else:
                    received = now
            while self.source.pending_events():
                event = self.source.next_event()
                if event.type == X.KeyPress and event.detail == key:
                    received = now
            if received is not None and len(sent) < lines:
                if not stream or now - received >= 0.12 * len(sent):
                    offset = len(sent) * 28
                    count = 1 if stream else lines
                    self.app.copy_area(self.gc, reply, 0, offset, width, count * 28, x, y + offset)
                    self.source.flush()
                    sent.extend([now] * count)
            if len(sent) > len(latencies):
                strip = rgb(self.view, x + 16, y, 40, h)
                stamp = CLOCK()
                while len(latencies) < len(sent):
                    i = len(latencies)
                    if np.count_nonzero(strip[i * 28 : (i + 1) * 28, :, 1] > 96) < 24:
                        break
                    latencies.append((stamp - sent[i]) * 1000)
                    self.log_sample(scene, i, sent[i] - start, latencies[-1])
            if len(latencies) == lines and first is None:
                first = psnr(rgb(self.view, x, y, width, h), expected)
                until = CLOCK() + self.args.seconds
            if first is not None and CLOCK() >= until:
                break
            time.sleep(0.003 if first is None else 0.02)
        final = rgb(self.view, x, y, width, h)
        self.report(
            scene,
            events=len(sent),
            p50_ms=round(np.median(latencies), 2),
            p95_ms=round(np.percentile(latencies, 95), 2),
            psnr_initial=first,
            psnr_final=psnr(final, expected),
            exact_pct=round(100 * np.mean((final == expected).all(axis=2)), 2),
        )
        reply.free()
        competing.free()

    def mark(self, index, height):
        # Two markers with the same frame id. The frame is visible only once
        # the viewer agrees at both edges. Sample distinct frames, not repaints.
        for bit in range(10):
            self.gc.change(foreground=(1 << self.depth) - 1 if index & (1 << bit) else 0)
            for y in (0, height - 16):
                self.app.fill_rectangle(self.gc, 16 * bit, y, 16, 16)

    def marker(self, y):
        row = self.view.get_image(0, y, 160, 1, X.ZPixmap, 0xFFFFFFFF).data
        return sum((row[bit * 64 + 32] > 128) << bit for bit in range(10))

    def motion(self, scene, *, allow_stalls=False):
        video = scene != "scroll"
        panel = self.pixmap(text_image(512, 1450)) if scene == "video-panel" else None
        last_panel = -1
        if video:
            w, h = 1280, 720
            frames = [self.pixmap(movie_frame(i, w, h)) for i in range(30)]
        else:
            w, h = 1024, 704
            lines = text_image(w, h + 980)
            frames = [self.pixmap(lines)]
        self.clear()
        self.app.copy_area(self.gc, frames[0], 0, 0, w, h, 0, 0)
        self.mark(0, h)
        self.source.sync()
        self.settle()
        n = self.args.seconds * 30
        index = last = 0
        mismatch_since = None
        mismatch_seconds = 0
        times, lags = [], []
        start = self.begin()
        while CLOCK() - start < self.args.seconds:
            self.change_link(CLOCK() - start)
            due = min(n, int((CLOCK() - start) * 30) + 1)
            if due > index:
                index = due
                # Bidirectional 11-pixel steps rarely land on a tile boundary.
                y = 0 if video else abs(index * 11 % 1920 - 960)
                self.app.copy_area(self.gc, frames[index % len(frames)], 0, y, w, h, 0, 0)
                self.mark(index, h)
                self.source.flush()
            if panel is not None:
                # An independent dashboard. Overlay the right side on a small display.
                frame = int((CLOCK() - start) * 12)
                if frame > last_panel:
                    panel_x = min(1344, self.width - 512)
                    self.app.copy_area(self.gc, panel, 0, (frame * 341) % 910, 512, 320, panel_x, 192)
                    self.source.flush()
                    last_panel = frame
            top, bottom = self.marker(8), self.marker(h - 8)
            now = CLOCK()
            if top != bottom:
                if mismatch_since is None:
                    mismatch_since = now
            else:
                if mismatch_since is not None:
                    # Ignore sub-refresh read races between the two X requests.
                    mismatch_seconds += max(0, now - mismatch_since - 0.016)
                    mismatch_since = None
                if last < top <= index:
                    last = top
                    if now >= start + 1:
                        times.append(now)
                        lags.append((now - start - (top - 1) / 30) * 1000)
                        self.log_sample(scene, top, (top - 1) / 30, lags[-1])
            time.sleep(0.003)
        if mismatch_since is not None:
            mismatch_seconds += max(0, CLOCK() - mismatch_since - 0.016)
        if not times and not allow_stalls:
            raise RuntimeError(f"No coherent motion frame at viewer. Markers {top}/{bottom}, {self.status()}")
        # Frame age in these rows is measured from the scheduled source
        # frame time. FPS excludes the first second of each motion scene.
        self.report(
            scene,
            events=len(times),
            p50_ms=round(np.median(lags), 2) if lags else None,
            p95_ms=round(np.percentile(lags, 95), 2) if lags else None,
            fps=round(len(times) / (self.args.seconds - 1), 2),
            mismatch_pct=round(100 * mismatch_seconds / self.args.seconds, 2),
        )
        self.settle()
        until = CLOCK() + 8
        while self.marker(8) != index or self.marker(h - 8) != index:
            if CLOCK() > until:
                raise TimeoutError("stale final motion frame")
            time.sleep(0.05)
        if not video:
            # Compare positions as well as pixel values. Compression noise is
            # tolerated but a missing or duplicated line must be detected.
            actual = rgb(self.view, 0, 24, 512, h - 48)
            expected = np.asarray(lines)[y + 24 : y + h - 24, :512]
            errors = (actual[:, :, 1] > 128) != (expected[:, :, 1] > 128)
            if errors.mean() > 0.06 or errors.mean(axis=1).max() > 0.32:
                raise RuntimeError(f"scroll content mismatch {errors.mean():.3f}")
        for frame in frames:
            frame.free()
        if panel is not None:
            panel.free()

    def image(self, idle):
        self.clear()
        if idle:
            time.sleep(1)
            self.begin()
            time.sleep(self.args.seconds)
            self.report("idle")
            return
        w, h = 512, 384
        image = still_image(w, h)
        pixmap = self.pixmap(image)
        start = self.begin()
        self.app.copy_area(self.gc, pixmap, 0, 0, w, h, 0, 0)
        self.source.flush()
        until = CLOCK() + 10
        while True:
            self.change_link(CLOCK() - start)
            panel = rgb(self.view, 0, 0, w, h)
            if panel[:16, :16].mean() > 30 and panel[-16:, -16:].mean() > 30:
                break
            if CLOCK() >= until:
                raise TimeoutError("still image never arrived")
            time.sleep(0.012)
        initial = psnr(panel, np.asarray(image))
        # New damage every 200 ms elsewhere should not starve a still panel.
        for i in range(self.args.seconds * 5):
            self.change_link(CLOCK() - start)
            self.gc.change(foreground=(1 << self.depth) - 1 if i % 2 == 0 else 0)
            self.app.fill_rectangle(self.gc, 1024, 20, 12, 24)
            self.source.flush()
            time.sleep(0.2)
        final = psnr(rgb(self.view, 0, 0, w, h), np.asarray(image))
        self.report("image", psnr_initial=initial, psnr_final=final)
        pixmap.free()


def main(lab_type=Lab):
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("build", type=Path)
    parser.add_argument("--client-build", type=Path, help="Hold client binary constant across server builds")
    parser.add_argument(
        "--mode", choices=["auto", "off", "low", "medium", "high", "ewma", "sharp"], default="auto"
    )
    parser.add_argument("--link", choices=LINKS, default="typical")
    parser.add_argument(
        "--codec", dest="graphics_codec", choices=("progressive", "avc420"), default="progressive"
    )
    parser.add_argument("--kbps", type=int, default=100000, help="Server bandwidth ceiling in kbit/s")
    parser.add_argument(
        "--size", choices=["1280x720", "1920x1080", "2752x1976", "2752x2064", "3840x2160"], default="1920x1080"
    )
    parser.add_argument("--udp", action="store_true")
    parser.add_argument("--right", action="store_true", help="Place typing to the right of background motion")
    parser.add_argument("--samples", type=Path, help="Also save individual latency samples as CSV")
    parser.add_argument("--depth", choices=(24, 30), type=int, default=30)
    parser.add_argument("--keys", type=int, default=32)
    parser.add_argument("--seconds", type=int, default=6)
    parser.add_argument(
        "--scenes",
        nargs="+",
        choices=("typing", "mixed", "busy", "stable", "stream", "scroll", "video", "video-panel", "image", "idle"),
        default=["typing", "mixed", "busy", "scroll", "video", "image", "idle"],
    )
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    args = parser.parse_args()
    if not 500 <= args.kbps <= 0xFFFFFFFF // 1000:
        parser.error("expected a bandwidth ceiling of 500 to 4294967 kbit/s")
    if not 1 <= args.keys <= 48 or not 3 <= args.seconds <= 34:
        parser.error("expected 1-48 keystrokes and 3-34 seconds per scene")
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp(
            "unshare", ["unshare", "-Urn", sys.executable, "-B", sys.argv[0], *sys.argv[1:], "--parent-net", ns]
        )
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("the benchmark requires a private network namespace")
    with tempfile.TemporaryDirectory() as work, contextlib.ExitStack() as stack:
        lab = lab_type(args, stack, Path(work))
        for scene in args.scenes:
            if scene in ("typing", "mixed", "busy"):
                lab.typing(scene)
            elif scene in ("stable", "stream"):
                lab.output_pane(scene == "stream")
            elif scene in ("scroll", "video", "video-panel"):
                lab.motion(scene)
            else:
                lab.image(scene == "idle")


if __name__ == "__main__":
    main()
