#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure visible updates and network traffic while drawing at 60 Hz.

Example for an already connected Linux Xvfb pair in a test network namespace:

    python3 TestShadowMotion.py :92 :93 --port 39389 --seconds 6

Run freerdp-shadow-cli on a dedicated 3840x2160x30 (or x24) Xvfb root, then connect
one xfreerdp on a separate 3840x2160x24 Xvfb at the top left, without a
window manager. Supply both display cookies through XAUTHORITY. Pass --half
(or set FREERDP_SHADOW_HALF=1) when testing the half-size server output.
When padding vertically, enlarge the viewer Xvfb height by twice the top
margin and supply --top with the number of pixels in that margin.
Requires Linux /proc, iproute2 ss, Python 3.10+, python-xlib, Pillow 9.1+,
NumPy 1.17+ and DejaVu Sans Mono.

Replaces the test root with generated scrolling text and a horizontally
panning texture. Reads only the frame-marker strip from the viewer. Counts
visible binary marker changes per second, an estimate of displayed FPS.
Mbps uses server-side TCP bytes_sent, including retransmissions but excluding
IP and VPN overhead. With --interface, count all transmitted packets on the
private interface including UDP and IP headers. A loopback test includes both
directions. Results characterize these scenes and the chosen codec.
"""

import argparse
from concurrent.futures import ThreadPoolExecutor
from contextlib import closing
import os
from pathlib import Path
import re
import socket
import struct
import subprocess
import threading
import time

import numpy as np
from PIL import Image, ImageDraw, ImageFont
from Xlib import X, display, error

WIDTH, HEIGHT = 3840, 2160
RATE = 60
TRAVEL = 1300
BITS, CELL = 8, 20


def open_xvfb(name, depth, height=HEIGHT):
    """Verify the peer of the connected socket before drawing or sampling."""
    if not re.fullmatch(r":[1-9][0-9]*", name):
        raise ValueError("use a local disposable Xvfb display such as :92")
    connection = display.Display(name)
    try:
        sock = connection.display.socket
        if sock.family != socket.AF_UNIX:
            raise ValueError("Xvfb must use a local Unix socket")
        creds = sock.getsockopt(socket.SOL_SOCKET, socket.SO_PEERCRED, struct.calcsize("iII"))
        pid, uid, _ = struct.unpack("iII", creds)
        if uid != os.geteuid() or Path(os.readlink(f"/proc/{pid}/exe")).name != "Xvfb":
            raise ValueError(f"{name} is not an Xvfb server owned by this user")
        screen = connection.screen()
        if (screen.width_in_pixels, screen.height_in_pixels, screen.root_depth) != (
            WIDTH,
            height,
            depth,
        ):
            raise ValueError(f"{name} must use Xvfb -screen 0 {WIDTH}x{height}x{depth}")
        return connection
    except Exception:
        connection.close()
        raise


def text_scene():
    image = Image.new("RGB", (WIDTH, HEIGHT + TRAVEL), "#181f29")
    draw = ImageDraw.Draw(image)
    font = ImageFont.truetype("DejaVuSansMono.ttf", 23)
    colors = ("#dedede", "#a0cbff", "#cc8159", "#92dfbc")
    for row in range(117):
        for col in range(3):
            items = " ".join(
                f"item_{((row + 37) * k + col) % 10429}" for k in range(2, 5 + (row + col) % 5)
            )
            line = f"{row:04d}   " + " " * ((row + col) % 7) + items
            draw.text(
                (col * 1280 + 20, row * 30), line, font=font, fill=colors[(row + col) % len(colors)]
            )
    return image


def pan_scene():
    # Seeded multiscale texture gives the encoder detail at several frequencies.
    rng = np.random.default_rng(42)
    width = WIDTH + TRAVEL
    texture = np.zeros((HEIGHT, width), dtype=np.float32)
    for block, weight in ((240, 0.45), (48, 0.25), (12, 0.17), (3, 0.1), (1, 0.03)):
        tiles = rng.integers(0, 256, (HEIGHT // block, width // block), dtype=np.uint8)
        layer = Image.fromarray(tiles).resize((width, HEIGHT), Image.Resampling.BICUBIC)
        texture += weight * np.asarray(layer, dtype=np.float32)
    gray = texture.astype(np.uint8)
    return Image.fromarray(np.stack((gray, np.roll(gray, 5, 0), np.roll(gray, 9, 1)), axis=2))


def upload(root, gc, image, depth):
    # Pack XRGB2101010 or XRGB8888 in strips below the X11 request size limit.
    width, height = image.size
    pixmap = root.create_pixmap(width, height, depth)
    for y in range(0, height, 12):
        rgb = np.asarray(image.crop((0, y, width, min(y + 12, height))), dtype=np.uint32)
        if depth == 30:
            pixels = (rgb[:, :, 0] << 22) | (rgb[:, :, 1] << 12) | (rgb[:, :, 2] << 2)
        else:
            pixels = (rgb[:, :, 0] << 16) | (rgb[:, :, 1] << 8) | rgb[:, :, 2]
        pixmap.put_image(gc, 0, y, width, len(rgb), X.ZPixmap, depth, 0, pixels.tobytes())
    return pixmap


def bytes_sent(port, interface):
    if interface:
        # Only meaningful with an isolated network namespace. Counts both
        # directions on a loopback device, including transport headers.
        with open("/proc/net/dev", encoding="ascii") as devices:
            for line in devices:
                if line.partition(":")[0].strip() == interface:
                    return int(line.partition(":")[2].split()[8])
        raise RuntimeError(f"missing test network interface {interface}")
    output = subprocess.check_output(
        ["ss", "-tinH", "state", "established", f"sport = :{port}"], text=True, timeout=3
    )
    counts = re.findall(r"\bbytes_sent:(\d+)", output)
    if len(counts) != 1:
        raise RuntimeError(f"expected one established RDP connection on server port {port}")
    return int(counts[0])


def observe(viewer, scale, top, stop):
    root = viewer.screen().root
    samples = []
    previous = None
    while not stop.is_set():
        row = root.get_image(0, top + 5, BITS * CELL // scale, 1, X.ZPixmap, 0xFFFFFFFF).data
        value = sum(
            (row[4 * ((bit * CELL + CELL // 2) // scale)] > 128) << bit for bit in range(BITS)
        )
        if value != previous:
            samples.append(time.monotonic())
            previous = value
        stop.wait(0.003)
    return samples


def run(source, viewer, gc, args, scene, horizontal):
    root = source.screen().root
    pixmap = upload(root, gc, scene(), args.depth)
    root.copy_area(gc, pixmap, 0, 0, WIDTH, HEIGHT, 0, 0)
    source.sync()
    time.sleep(0.8)
    stop = threading.Event()
    rates = []
    with ThreadPoolExecutor(max_workers=1) as worker:
        observed = worker.submit(observe, viewer, 2 if args.half else 1, args.top, stop)
        try:
            time.sleep(0.1)
            last_bytes = bytes_sent(args.port, args.interface)
            start = last_time = time.monotonic()
            for index in range(args.seconds * RATE):
                offset = index * 6 % TRAVEL
                x, y = (offset, 0) if horizontal else (0, offset)
                root.copy_area(gc, pixmap, x, y, WIDTH, HEIGHT, 0, 0)
                for bit in range(BITS):
                    gc.change(foreground=0x3FFFFFFF if index & (1 << bit) else 0)
                    root.fill_rectangle(gc, bit * CELL, 0, CELL, CELL)
                source.sync()
                time.sleep(max(0, start + (index + 1) / RATE - time.monotonic()))
                if (index + 1) % RATE == 0:
                    current_bytes = bytes_sent(args.port, args.interface)
                    now = time.monotonic()
                    rates.append(round((current_bytes - last_bytes) * 8e-6 / (now - last_time), 3))
                    last_bytes, last_time = current_bytes, now
        finally:
            stop.set()
            pixmap.free()
        samples = observed.result()
    fps = [sum(start + i <= t < start + i + 1 for t in samples) for i in range(args.seconds)]
    label = "pan" if horizontal else "scroll"
    print(label, "Mbps", rates, "fps", fps, "duration", round(last_time - start, 3), flush=True)
    if not any(fps):
        raise RuntimeError("no marker changes detected. Check the viewer position and scale.")


def main():
    parser = argparse.ArgumentParser(
        description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter
    )
    parser.add_argument("source", help="Xvfb hosting the RDP server")
    parser.add_argument("--depth", type=int, choices=(24, 30), default=30)
    parser.add_argument("viewer", help="24-bit Xvfb running the RDP client")
    parser.add_argument("--port", type=int, default=39389)
    parser.add_argument("--seconds", type=int, default=6, help="duration per scene")
    parser.add_argument(
        "--half", action="store_true", default=os.getenv("FREERDP_SHADOW_HALF") == "1"
    )
    parser.add_argument("--interface", help="count all traffic on an isolated test interface, including UDP")
    parser.add_argument("--top", type=int, default=0, help="height of the top black bar")
    args = parser.parse_args()
    if not 0 <= args.top < HEIGHT:
        parser.error("invalid top margin")
    if not 1 <= args.port <= 65535 or args.seconds < 1 or args.source == args.viewer:
        parser.error("use a valid TCP port, a positive duration and distinct test displays")
    try:
        with (
            closing(open_xvfb(args.source, args.depth)) as source,
            closing(open_xvfb(args.viewer, 24, HEIGHT + 2 * args.top)) as viewer,
        ):
            bytes_sent(args.port, args.interface)
            gc = source.screen().root.create_gc()
            run(source, viewer, gc, args, text_scene, False)
            run(source, viewer, gc, args, pan_scene, True)
    except (
        OSError,
        RuntimeError,
        ValueError,
        subprocess.SubprocessError,
        error.DisplayError,
        error.ConnectionClosedError,
        error.XError,
    ) as exc:
        parser.error(str(exc))


if __name__ == "__main__":
    main()
