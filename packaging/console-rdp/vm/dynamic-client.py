#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run inside vm/client's private Xvfb after authorizing a disposable VM."""
import contextlib
import hashlib
import json
import os
import shutil
import ssl
import subprocess as sp
import time

from Xlib import X, display
from client import vm, remote, wait, guest, here, port, request, stop


def status():
    return json.loads(remote("rdpctl dynamic status --json"))


def main():
    assert vm.is_absolute() and vm.stat().st_mode & 0o077 == 0
    assert os.environ.get("CONSOLE_TEST_XVFB") and os.environ["DISPLAY"].startswith(":")
    assert remote("uname -n") in ("arch-console-vm", "omarchy-console-vm")
    assert status()["listening"]
    cert = remote("cat ~/.config/console-rdp/freerdp/shadow/shadow.crt")
    fp = hashlib.sha256(ssl.PEM_cert_to_DER_cert(cert)).hexdigest()
    sp.run([guest, "copy", here / "receiver.py"], check=True)
    remote("systemctl --user stop console-vm-receiver.service 2>/dev/null || true")
    remote("rm -f ~/console-vm-events && systemd-run --user --collect --quiet "
           "--unit=console-vm-receiver python3 $HOME/receiver.py")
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
                print(f"Exact desktop {w}×{h}, applied in {s['resize_ms']} ms", flush=True)
                return True

        def green(w, h):
            for x, y in [(w // 2 - 90, h // 2 - 75), (w // 5, h // 5)]:
                pixel = root.get_image(x, y, 1, 1, X.ZPixmap, 0xFFFFFFFF)
                b, g, r = pixel.data[:3]
                if g <= 110 or g <= r + 40 or g <= b + 25:
                    return False
            return True

        window = wait(lambda: next((w for w in root.query_tree().children
                                    if w.get_attributes().map_state == X.IsViewable
                                    and w.get_geometry().width > 500), None), "client window", 20)
        for i, (w, h) in enumerate([(2752, 1976), (1976, 2752), (2752, 1976)]):
            if i:
                window.configure(width=w, height=h)
                d.sync()
            wait(lambda: exact(w, h), "exact dimensions", 16)
            wait(lambda: green(w, h), "guest pixels", 10)
            time.sleep(.35)
            before = remote("cat ~/console-vm-events")
            request(d, w, h)

            def received():
                text = remote("cat ~/console-vm-events")
                return all(text.count(e) > before.count(e) for e in ("clicked", "typed"))

            wait(received, "mouse and keyboard", 8)
            print("Pixels, pointer and keyboard verified", flush=True)
        stop(p)
        wait(lambda: not status()["exact"], "desktop restoration", 18)
        assert not status()["restore_failed"]
        print("Restoration complete", flush=True)


if __name__ == "__main__":
    main()
