#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise a real loopback Shadow server through the viewer's private FD 3."""

import argparse
import contextlib
import hashlib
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
import zlib

from Xlib import X

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT / "server/shadow/test"))
from TestShadowCommon import await_ready, run, stop, xvfb
from TestShadowPredictive import isolated_display

PORT = 39382


def receive(sock):
    def exactly(n):
        data = sock.recv(n, socket.MSG_WAITALL)
        if len(data) != n:
            raise RuntimeError("unexpected worker EOF")
        return data

    length, = struct.unpack("<I", exactly(4))
    if not 1 <= length <= 68 * 1024 * 1024:
        raise RuntimeError("bad worker record length")
    return exactly(length)


def send(sock, data):
    sock.sendall(struct.pack("<I", len(data)) + data)


def chart(app, gc, depth):
    # Full-range grayscale, saturated primaries/secondaries and desktop colors.
    colors = [(v, v, v) for v in [0, 8, 16, 32, 64, 96, 128, 160, 192, 224, 235, 240, 248, 255]]
    colors += [(255, 0, 0), (0, 255, 0), (0, 0, 255), (255, 0, 255), (0, 255, 255),
               (255, 255, 0), (192, 48, 64), (43, 138, 211), (28, 35, 48), (224, 160, 116)]
    samples = []
    for i, rgb in enumerate(colors):
        x, y = i % 8 * 160, i // 8 * 240
        value = 0
        for channel in rgb:
            value = (value << (depth // 3)) | (channel if depth == 24 else (channel << 2 | channel >> 6))
        gc.change(foreground=value)
        app.fill_rectangle(gc, x, y, 160, 240)
        raw = app.get_image(x + 80, y + 120, 1, 1, X.ZPixmap, 0xffffffff).data
        if int.from_bytes(raw, sys.byteorder) & ((1 << depth) - 1) != value:
            raise RuntimeError("X11 chart readback mismatch")
        samples.append([x + 80, y + 120, *rgb])
    return samples


def session(build, binary, flags, wrong_pin=False, charts=None, depth=24):
    with tempfile.TemporaryDirectory() as directory, contextlib.ExitStack() as stack:
        def start(*cmd, **opts):
            process = subprocess.Popen(cmd, stdout=subprocess.DEVNULL, **opts)
            stack.callback(stop, process)
            return process

        work = Path(directory)
        os.environ.update(
            HOME=directory, XDG_CONFIG_HOME=directory, XDG_RUNTIME_DIR=directory,
            XAUTHORITY=str(work / "xauth"), DBUS_SESSION_BUS_ADDRESS="unix:path=/nonexistent",
            DBUS_SYSTEM_BUS_ADDRESS="unix:path=/nonexistent", PULSE_SERVER="unix:/nonexistent",
            PIPEWIRE_RUNTIME_DIR=directory,
        )
        display, owner = xvfb(start, f"1280x720x{depth}")
        source = isolated_display(display, owner)
        stack.callback(source.close)
        app = source.screen().root.create_window(
            0, 0, 1280, 720, 0, depth, X.InputOutput, X.CopyFromParent, background_pixel=0,
            event_mask=X.KeyPressMask | X.KeyReleaseMask | X.PointerMotionMask,
        )
        app.map()
        app.set_input_focus(X.RevertToParent, X.CurrentTime)
        source.sync()
        gc = app.create_gc(foreground=0xFF7F22)

        if charts:
            samples = chart(app, gc, depth)
            (charts / "samples.json").write_text(json.dumps(samples))
            fixture = stack.enter_context((charts / f"x{depth}-{flags}.bin").open("wb"))

        password = secrets.token_hex(16)
        (work / "SAM").write_bytes(run(
            build / "winpr/tools/hash-cli/winpr-hash", "-u", "tester", "-p", password, "-f", "sam"
        ))
        tls = work / "freerdp/shadow"
        tls.mkdir(parents=True)
        crt = tls / "shadow.crt"
        subprocess.run([
            "openssl", "req", "-x509", "-nodes", "-newkey", "rsa:2048", "-days", "1",
            "-subj", "/CN=localhost", "-addext", "subjectAltName=IP:127.0.0.1",
            "-keyout", tls / "shadow.key", "-out", crt,
        ], check=True, stderr=subprocess.DEVNULL)
        pin = hashlib.sha256(run("openssl", "x509", "-in", crt, "-outform", "DER")).hexdigest()
        if wrong_pin:
            pin = "0" * 64
        server = start(
            build / "server/shadow/cli/freerdp-shadow-cli", f"/port:{PORT}", "/monitors:0",
            "/bind-address:127.0.0.1", "/sec:nla", f"/sam-file:{work}/SAM", "+auth",
            "+may-view", "+may-interact", "/max-connections:1",
            env=dict(os.environ, DISPLAY=display, FREERDP_SHADOW_ADAPTIVE="1",
                     FREERDP_SHADOW_KBPS="250000", FREERDP_SHADOW_CONTROL="1",
                     FREERDP_SHADOW_INTERFACE="lo", FREERDP_SHADOW_CURSOR="1",
                     FREERDP_SHADOW_EXPERIMENTAL_CODEC="hevc" if flags == 3 else "off",
                     FREERDP_SHADOW_UDP="0"),
        )
        await_ready(server, lambda: b"%lo" in run("ss", "-lnt", f"sport = :{PORT}"))
        local, child = socket.socketpair()
        stack.callback(local.close)
        log = stack.enter_context(tempfile.TemporaryFile())
        with child:
            worker = start(
                sys.executable, "-c",
                "import os,sys; os.dup2(int(sys.argv[1]), 3); os.execl(sys.argv[2], sys.argv[2])",
                str(child.fileno()), binary, pass_fds=(child.fileno(),), stderr=log,
            )
        local.settimeout(5)
        fields = ["127.0.0.1", "tester", password, pin, ""]
        send(local, struct.pack("<BBHHH", 0, flags, 1280, 720, PORT) + "\0".join(fields).encode())
        if wrong_pin:
            if receive(local) != b"\x0aERRCONNECT_TLS_CONNECT_FAILED" or worker.wait(timeout=5) != 1:
                raise RuntimeError("worker should reject the wrong certificate pin")
            print("ok: rejected mismatched SHA-256 pin")
            return

        def queue_depth():
            endpoint = work / "freerdp-shadow-control.sock"
            if not endpoint.is_socket():
                return None
            probe.sendto(b"status", str(endpoint))
            return json.loads(probe.recv(8192))["client_queue"]

        probe = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
        probe.bind(str(work / "probe"))
        probe.settimeout(2)
        seen, events = set(), []
        frames = 0
        deadline = time.monotonic() + 10
        while frames < 4 and time.monotonic() < deadline:
            msg = receive(local)
            op = msg[0]
            seen.add(op)
            if op == 10:
                raise RuntimeError(msg[1:])
            if charts and op not in (7, 9):
                fixture.write(struct.pack("<I", len(msg)) + msg)
            if op == 4:
                w, h = struct.unpack_from("<HH", msg, 5)
                rgba = zlib.decompress(msg[9:])
                if len(rgba) != w * h * 4 or set(rgba[3::4]) != {255}:
                    raise RuntimeError("invalid RGBA strip")
            if op == 11:
                surface, w, h, frame = struct.unpack_from("<HHHI", msg, 1)
                if not surface or (w, h) != (1280, 720) or len(msg) <= 11:
                    raise RuntimeError("invalid Progressive record")
            if op in (2, 3):
                count, = struct.unpack_from("<H", msg, 9)
                if not msg[11 + 8 * count:].startswith((b"\0\0\1", b"\0\0\0\1")):
                    raise RuntimeError("missing Annex B prefix")
            if op == 8:
                frames += 1
                # Check the actual RDP ACK received by Shadow, including the
                # original viewer's zero field after a nonempty queue.
                blocks = 513 if frames == 1 else 0
                send(local, struct.pack("<HH", 5, blocks) + msg[1:])
                if frames <= 2:
                    await_ready(server, lambda: queue_depth() == blocks * 64, "observe viewer queue")
                if frames == 1:
                    send(local, struct.pack("<4H", 1, 0x800, 100, 160))
                    for kind, flags_in, code in [(2, 0, 0x1E), (2, 0x100, 0x4B), (3, 0, ord("b"))]:
                        for release in (0, 0x8000):
                            send(local, struct.pack("<4H", kind, flags_in | release, code, 0))
                app.draw_text(gc, 20, 80, f"RDP test {frames}")
                app.fill_rectangle(gc, 30 * frames, 100, 90, 8 if charts else 320)
                source.sync()
                while source.pending_events():
                    events.append(source.next_event().type)
        send(local, struct.pack("<4H", 6, 0, 0, 0))
        expected = {0: 4, 1: 2, 3: 3, 4: 11}[flags]
        if worker.wait(timeout=5) or frames < 4 or not {1, 9, expected} <= seen:
            raise RuntimeError(f"flags {flags}: incomplete session, saw {seen}")
        log.seek(0)
        totals = [line.strip() for line in log if line.startswith(b"web-native: key_presses=")]
        if totals != [b"web-native: key_presses=3"]:
            raise RuntimeError("invalid worker key press summary")
        if X.MotionNotify not in events or min(events.count(X.KeyPress), events.count(X.KeyRelease)) < 3:
            raise RuntimeError("missing synthetic pointer or keyboard events")
        print(f"ok: X11 depth {depth}, flags {flags}, opcodes {sorted(seen)}, ACK queue, input and disconnect")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--hevc", action="store_true")
    parser.add_argument("--worker", type=Path, default=ROOT / "build-web/web-native")
    parser.add_argument("--vaapi", action="store_true", help="allow server hardware encoding")
    parser.add_argument("--charts", type=Path, help="save synthetic viewer frames for colors.cjs")
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    args = parser.parse_args()
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", [
            "unshare", "-Urn", sys.executable, "-B", __file__, *sys.argv[1:], "--parent-net", ns
        ])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("private namespace required")
    run("ip", "link", "set", "lo", "up")
    for name in list(os.environ):
        if name.startswith("FREERDP_SHADOW_") or name in ("DISPLAY", "WAYLAND_DISPLAY"):
            del os.environ[name]
    if args.vaapi:
        os.environ["FREERDP_SHADOW_HWACCEL"] = "auto"
    build = args.build.resolve()
    os.environ["LD_LIBRARY_PATH"] = ":".join(sorted({str(p.parent) for p in build.rglob("*.so.3")}))
    session(build, args.worker, 1, wrong_pin=True)
    if args.charts:
        args.charts.mkdir(exist_ok=True, parents=True)
    for depth in ([24, 30] if args.charts else [24]):
        for flags in [0, 4, 1] + ([3] if args.hevc else []):
            session(build, args.worker, flags, charts=args.charts, depth=depth)


if __name__ == "__main__":
    main()
