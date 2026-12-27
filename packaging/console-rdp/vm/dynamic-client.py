#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run inside vm/client's private Xvfb after authorizing a disposable VM."""
import contextlib
import hashlib
import json
import os
import shlex
import shutil
import ssl
import subprocess as sp
import time

from Xlib import X, display
from Xlib.ext import xtest
from client import vm, remote, wait, guest, here, port, request, stop


def status():
    return json.loads(remote("rdpctl dynamic status --json"))


def plasma_layout(connector):
    # The fullscreen receiver can pass every pixel check on an empty second
    # desktop. Compare the actual Plasma desktop and panel IDs as well.
    query = (
        f"var n=screenForConnector({json.dumps(connector)});"
        "var d=n>=0?desktopForScreen(n):null;"
        "var g=n>=0?screenGeometry(n):null;"
        "print(JSON.stringify([n,d?d.id:null,panels().filter(p=>p.screen===n).map(p=>p.id).sort(),"
        "g?[g.width,g.height]:null]))"
    )
    result = json.loads(remote(
        "busctl --user --json=short call org.kde.plasmashell /PlasmaShell "
        "org.kde.PlasmaShell evaluateScript s " + shlex.quote(query)))
    layout = json.loads(result["data"][0])
    return layout if layout[0] >= 0 and layout[1] is not None else None


def plasma_matches(original, pixels, width, height):
    layout = plasma_layout("Virtual-virtual-xdp-kde-io.github.alfanick.ConsoleRDP")
    if not layout or layout[:3] != original[:3]:
        return False
    # The physical and virtual logical dimensions are independently rounded.
    for before, after, source, target in zip(original[3], layout[3], pixels, (width, height)):
        if abs(after * source - before * target) > source + target:
            return False
    return True


def received_pattern(window, width, height):
    g = window.get_geometry()
    if (g.width, g.height) != (width, height):
        return False

    def matches(x, y, color):
        pixel = window.get_image(x, y, 1, 1, X.ZPixmap, 0xffffffff).data
        return all(value > 170 if channel in color else value < 85
                   for value, channel in zip(pixel[:3], "bgr"))

    markers = [(64, 64, "r"), (width - 64, 64, "g"),
               (64, height - 64, "b"), (width - 64, height - 64, "rg")]
    cx, cy = width // 2, height // 2
    # KWin embeds the initial pointer at the exact center of the frame.
    if not all(matches(*point) for point in markers) or not matches(cx - 48, cy - 48, "rgb"):
        return False
    return all(matches(cx + dx * radius, cy + dy * radius, color)
               for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1))
               for radius, color in ((96, "rgb"), (128, "")))


def main():
    assert vm.is_absolute() and vm.stat().st_mode & 0o077 == 0
    assert os.environ.get("CONSOLE_TEST_XVFB") and os.environ["DISPLAY"].startswith(":")
    assert remote("uname -n") in ("arch-console-vm", "omarchy-console-vm")
    assert status()["listening"]
    plasma = None
    if remote("systemctl --user show-environment | grep -x 'XDG_CURRENT_DESKTOP=KDE' || true"):
        info = dict(line.split("=", 1) for line in remote(
            "cat /run/user/$(id -u)/console-rdp-portal.status").splitlines() if "=" in line)
        source = info["monitor"]
        pixels = int(info["width"]), int(info["height"])
        assert source
        plasma = wait(lambda: plasma_layout(source), "original Plasma desktop", 8)
    cert = remote("cat ~/.config/console-rdp/freerdp/shadow/shadow.crt")
    fp = hashlib.sha256(ssl.PEM_cert_to_DER_cert(cert)).hexdigest()
    sp.run([guest, "copy", here / "receiver.py"], check=True)
    remote("systemctl --user stop console-vm-receiver.service 2>/dev/null || true")
    remote("rm -f ~/console-vm-events && systemd-run --user --collect --quiet "
           "--unit=console-vm-receiver python3 $HOME/receiver.py --rotation")
    with contextlib.ExitStack() as stack:
        stack.callback(remote, "systemctl --user stop console-vm-receiver.service || true")
        wait(lambda: remote("test -s ~/console-vm-events && echo ready"), "receiver startup")
        d = display.Display()
        root = d.screen().root
        log = stack.enter_context((vm / "dynamic-client.log").open("w"))
        cmd = [shutil.which("xfreerdp3") or "xfreerdp", f"/v:127.0.0.1:{port+1}",
               "/u:tester", "/d:", "/from-stdin:force", "/sec:nla",
               f"/cert:fingerprint:sha256:{fp}", "/size:2752x1976", "+dynamic-resolution",
               "/gfx:RFX", "/log-level:WARN", "-clipboard", "/sound:sys:fake"]
        p = sp.Popen(cmd, stdin=sp.PIPE, stdout=log, stderr=sp.STDOUT)
        stack.callback(stop, p)
        with p.stdin:
            p.stdin.write((vm / "rdp-password").read_bytes().strip() + b"\n")

        def exact(w, h):
            if p.poll() is not None:
                raise RuntimeError(f"Client exited ({p.returncode})")
            s = status()
            if s["reason"] != "none" and not s["pending"]:
                raise RuntimeError(f"Layout error {s}")
            if s["exact"] and not s["pending"] and (s["requested_width"], s["requested_height"]) == (w, h):
                assert (s["applied_width"], s["applied_height"]) == (w, h), s
                assert (s["graphics_width"], s["graphics_height"]) == (w, h), s
                print(f"Exact desktop {w}×{h}, applied in {s['resize_ms']} ms", flush=True)
                return True

        window = wait(lambda: next((w for w in root.query_tree().children
                                    if w.get_attributes().map_state == X.IsViewable
                                    and w.get_geometry().width > 500), None), "client window", 20)
        for i, (w, h) in enumerate([(2752, 1976)] + [(1976, 2752), (2752, 1976)] * 2):
            if i:
                window.configure(width=w, height=h)
                d.sync()
            wait(lambda: exact(w, h), "exact dimensions", 16)
            if plasma:
                wait(lambda: plasma_matches(plasma, pixels, w, h), "Plasma desktop, panels and scale", 8)
            wait(lambda: received_pattern(window, w, h), f"corners and circle at {w}x{h}", 10)
            time.sleep(.35)
            window.set_input_focus(X.RevertToParent, X.CurrentTime)
            d.sync()
            before = remote("cat ~/console-vm-events").splitlines()
            corners = [(64, 64), (w - 64, 64), (64, h - 64), (w - 64, h - 64)]
            for x, y in corners:
                for offset in (3, 1, 0):
                    xtest.fake_input(d, X.MotionNotify, x=x + offset, y=y)
                    d.sync()
                    time.sleep(.04)
                for event in (X.ButtonPress, X.ButtonRelease):
                    xtest.fake_input(d, event, 1)
                d.sync()
            request(d, w, h)

            def received():
                events = remote("cat ~/console-vm-events").splitlines()[len(before):]
                if "typed" not in events:
                    return False
                clicks = [tuple(map(int, e.split()[1:])) for e in events if e.startswith("clicked ")]
                expected = corners + [(w // 2 - 90, h // 2 - 75)]
                # Wayland absolute positions can round to a neighbouring pixel.
                assert len(clicks) == len(expected) and all(
                    abs(x - u) <= 2 and abs(y - v) <= 2
                    for (x, y), (u, v) in zip(clicks, expected)), (clicks, expected)
                return True

            wait(received, "mouse and keyboard", 8)
            print("Pixels, pointer and keyboard verified", flush=True)
        stop(p)
        wait(lambda: not status()["exact"], "desktop restoration", 18)
        assert not status()["restore_failed"]
        if plasma:
            wait(lambda: plasma_layout(source) == plasma, "restored Plasma desktop and panels", 8)
        print("Restoration complete", flush=True)


if __name__ == "__main__":
    main()
