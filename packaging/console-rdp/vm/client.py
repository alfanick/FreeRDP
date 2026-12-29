#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Non-interactive native RDP functional test. Only uses loopback forwards to the test guest."""

import contextlib
import hashlib
import json
import os
from pathlib import Path
import secrets
import shutil
import ssl
import subprocess as sp
import time
from Xlib import X, XK, display
from Xlib.ext import xtest

here = Path(__file__).resolve().parent
guest = here / "guest"
vm = Path(os.environ["VM_DIR"])
port = int(os.environ.get("VM_PORT", "38222")) + 1


def remote(command, **kwargs):
    return sp.check_output([guest, "ssh", command], timeout=30, **kwargs).decode().strip()


def wait(check, what="guest file", timeout=90):
    until = time.monotonic() + timeout
    while time.monotonic() < until:
        try:
            value = check()
            if value:
                return value
        except (sp.CalledProcessError, sp.TimeoutExpired, FileNotFoundError, json.JSONDecodeError):
            pass
        time.sleep(0.35)
    raise RuntimeError("Timeout waiting for " + what)


def stop(p):
    if p.poll() is None:
        p.terminate()
        try:
            p.wait(timeout=4)
        except sp.TimeoutExpired:
            p.kill()
            p.wait()


def drive_released():
    # A detached drive can still leave a privileged fusermount3 behind.
    # Other desktop applications have their own FUSE helpers.
    return remote("""
        mountpoint -q "$XDG_RUNTIME_DIR/rdp-drives" && exit 1
        group=$(systemctl --user show -p ControlGroup --value console-rdp.service) || exit 1
        if test -n "$group"; then
            while read -r pid; do
                if grep -qsx fusermount3 "/proc/$pid/comm"; then exit 1; fi
            done < "/sys/fs/cgroup$group/cgroup.procs" || exit 1
        fi
        echo released
    """) == "released"


def request(d, w, h):
    xtest.fake_input(d, X.MotionNotify, x=w // 2 - 90, y=h // 2 - 75)
    d.sync()
    time.sleep(0.25)
    for event in [X.ButtonPress, X.ButtonRelease]:
        xtest.fake_input(d, event, 1)
    d.sync()
    time.sleep(0.24)
    for event in [X.KeyPress, X.KeyRelease]:
        xtest.fake_input(d, event, d.keysym_to_keycode(XK.string_to_keysym("j")))
    d.sync()


def main():
    assert vm.is_absolute() and vm.stat().st_mode & 0o077 == 0
    marker = secrets.token_hex(8)
    share = vm / "drive"
    share.mkdir(exist_ok=True)
    (share / "request").write_text(marker)
    (share / "response").unlink(missing_ok=True)
    cert = remote("cat ~/.config/console-rdp/freerdp/shadow/shadow.crt")
    fp = hashlib.sha256(ssl.PEM_cert_to_DER_cert(cert)).hexdigest()
    sp.run([guest, "copy", here / "receiver.py"], check=True)
    remote("systemctl --user stop console-vm-receiver.service 2>/dev/null || true")
    remote(
        "rm -f ~/console-vm-events && systemd-run --user --collect --quiet --unit=console-vm-receiver python3 $HOME/receiver.py"
    )
    with contextlib.ExitStack() as stack:
        stack.callback(remote, "systemctl --user stop console-vm-receiver.service || true")
        target = os.environ["DISPLAY"]
        if not target.startswith(":") or not os.environ.get("CONSOLE_TEST_XVFB"):
            raise ValueError("Run this test only inside a private Xvfb")
        d = display.Display()
        root = d.screen().root
        width, height = d.screen().width_in_pixels, d.screen().height_in_pixels
        client = shutil.which("xfreerdp3") or shutil.which("xfreerdp")
        log = stack.enter_context((vm / "client.log").open("w"))
        p = sp.Popen(
            [
                client,
                f"/v:127.0.0.1:{port}",
                "/u:tester",
                "/d:",
                "/from-stdin:force",
                "/sec:nla",
                f"/cert:fingerprint:sha256:{fp}",
                "/size:1280x800",
                "/gfx:RFX",
                "+clipboard",
                f"/drive:check,{share}",
                "/sound:sys:fake",
                "/log-level:WARN",
            ],
            stdin=sp.PIPE,
            stdout=log,
            stderr=sp.STDOUT,
        )
        stack.callback(stop, p)
        p.stdin.write((vm / "rdp-password").read_bytes().strip() + b"\n")
        p.stdin.close()

        def connection():
            if p.poll() is not None:
                raise RuntimeError(f"RDP client exited during login ({p.returncode})")
            return json.loads(remote("rdpctl status --json 2>/dev/null"))

        state = wait(connection, "TLS/NLA")
        print("Connected", state["desktop"], state["input"], flush=True)

        def received():
            # Verify the green test surface in the actual client window.
            image = root.get_image(width // 2 - 90, height // 2 - 75, 1, 1, X.ZPixmap, 0xFFFFFFFF)
            b, g, r = image.data[:3]
            return g > 110 and g > r + 40 and g > b + 25

        wait(received, "native client receiving guest window")
        time.sleep(0.8)  # Let the compositor finish the window animation.
        request(d, width, height)

        def input_received():
            result = remote("cat ~/console-vm-events")
            return "clicked" in result and "typed" in result

        wait(input_received, "pointer and keyboard delivery")
        print("Screen, pointer and keyboard OK", flush=True)
        if os.environ.get("VM_DISTRO") == "pi":
            # Pi X11 runs at depth 24. Its cursor is native to the RDP client
            # and therefore absent from screenshots of the framebuffer.
            assert state["desktop"].lower() == "x11", state["desktop"]
            d.xfixes_query_version()

            def cursor_at(x, y):
                cursor = d.xfixes_get_cursor_image(root)
                return (cursor.x, cursor.y) == (x, y) and any(p >> 24 for p in cursor.cursor_image)

            wait(lambda: cursor_at(width // 2 - 90, height // 2 - 75), "visible cursor at click")
            # Exercise a drag across the receiver. A single synthetic warp
            # can be coalesced by the client before XInput reports motion.
            dest = (width // 2 + 100, height // 2 + 80)
            xtest.fake_input(d, X.ButtonPress, 1)
            for offset in range(9, -1, -1):
                xtest.fake_input(d, X.MotionNotify, x=dest[0] - 20 * offset, y=dest[1])
                d.sync()
                time.sleep(.05)
            xtest.fake_input(d, X.ButtonRelease, 1)
            d.sync()
            wait(lambda: cursor_at(*dest), "visible cursor after motion")
            position = (
                'systemd-run --user --quiet --wait --pipe --collect python3 -c "'
                "import gi; gi.require_version('Gdk','3.0'); from gi.repository import Gdk; "
                'print(Gdk.Display.get_default().get_default_seat().get_pointer().get_position()[1:])"'
            )
            wait(lambda: remote(position) == str(dest), "guest pointer matching client cursor")
            print("Visible client cursor and guest pointer agree", flush=True)
        mount = '"$XDG_RUNTIME_DIR"/rdp-drives/check-*'
        assert wait(lambda: remote("cat " + mount + "/request 2>/dev/null")) == marker
        remote("cd " + mount + " && printf %s " + marker + " > response")
        wait(lambda: (share / "response").read_text() == marker, "write-back")
        print("Read/write drive OK", flush=True)
        wayland = state["desktop"].startswith("Wayland")
        status = remote("cat $XDG_RUNTIME_DIR/console-rdp-portal.status") if wayland else ""
        if not wayland or "clipboard=1" in status:
            tool = "wl-paste -n" if wayland else "xclip -selection clipboard -o"
            sp.run(["xclip", "-selection", "clipboard", "-i"], input=marker.encode(), check=True)
            wait(
                lambda: (
                    remote(
                        "systemd-run --user --quiet --pipe --wait --collect timeout 3 "
                        + tool
                        + " 2>/dev/null"
                    )
                    == marker
                ),
                "client clipboard",
            )
            cmd = "wl-copy --foreground" if wayland else "xclip -selection clipboard -quiet"
            remote(
                "systemd-run --user --quiet --collect bash -c 'printf %s from"
                + marker
                + " | "
                + cmd
                + "'"
            )
            wait(
                lambda: (
                    sp.check_output(["xclip", "-o", "-selection", "clipboard"], timeout=4).decode()
                    == "from" + marker
                ),
                "guest clipboard",
            )
            print("Clipboard round trip OK", flush=True)
        else:
            print("Clipboard unavailable in this portal session")
        if os.environ.get("VM_LOCK"):
            remote("systemd-run --user --quiet --collect " + os.environ["VM_LOCK"])
            wait(lambda: p.poll() is not None, "disconnect on desktop lock")
            print("Lock disconnected the RDP client")
        stop(p)
        wait(drive_released, "drive unmount and fusermount3 exit")
        print("Disconnected and unmounted")


if __name__ == "__main__":
    main()
