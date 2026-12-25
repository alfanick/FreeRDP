#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run in a private container with Xorg dummy, Xvfb, Openbox and Python Xlib.

Example: python3 -B server/shadow/X11/test/test_dynamic.py /build/baseline
Build the CLI, winpr-hash and xfreerdp targets first. No host display is used.
Add --settlement to run just the WM rollback and foreign layout tests. This
requires shared Xlib, its development headers and a C compiler.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess as sp
import tempfile
import time

from Xlib import X, XK, display
from Xlib.ext import xtest

BASE = 38454
DYNAMIC = BASE + 1
LANDSCAPE = (2752, 1976)
PORTRAIT = LANDSCAPE[::-1]
PHONE = (2400, 1080)
IPHONE = (1004, 1873)
NATIVE = (3840, 2160)
# Beyond every advertised mode on either axis, even after rotation.
FALLBACK = (1920, 3904)


def markers(width, height):
    return [(64, 64, "r"), (width - 64, 64, "g"),
            (64, height - 64, "b"), (width - 64, height - 64, "rg")]


def static_pattern(root, depth, sizes=(LANDSCAPE, PORTRAIT, NATIVE, PHONE, PHONE[::-1])):
    # Paint once, before rotating. No application redraw or input event can
    # rescue a lost first frame on a static desktop. The pixmap covers both
    # orientations, including the parts outside the initial screen.
    size = (NATIVE[0], PORTRAIT[1])
    pixmap = root.create_pixmap(*size, depth)
    gc = pixmap.create_gc(foreground=0)
    pixmap.fill_rectangle(gc, 0, 0, *size)
    bits = depth // 3
    white = (1 << depth) - 1
    for w, h in sizes:
        # A narrow portrait screen must leave space for the wider lower panel.
        offset = max(0, 1920 - w)
        for x, y, color in markers(w, h):
            gc.change(foreground=sum(((1 << bits) - 1) << (bits * "bgr".index(c)) for c in color))
            pixmap.fill_rectangle(gc, offset + x - 32, y - 32, 64, 64)
        gc.change(foreground=white)
        pixmap.fill_arc(gc, offset + w // 2 - 88, h // 2 - 88, 176, 176, 0, 360 * 64)
    overlay = root.create_window(0, 0, *size, 0, depth, X.InputOutput, X.CopyFromParent,
                                 background_pixmap=pixmap, override_redirect=True,
                                 event_mask=X.ButtonPressMask)
    overlay.map()
    gc.free()
    pixmap.free()
    return overlay


def received_pattern(window, width, height, content=None):
    g = window.get_geometry()
    if (g.width, g.height) != (width, height):
        return False

    def matches(x, y, color):
        pixel = window.get_image(x, y, 1, 1, X.ZPixmap, 0xffffffff).data
        return all(value > 170 if channel in color else value < 85
                   for value, channel in zip(pixel[:3], "bgr"))

    # A 3840x2160 source fits in the fallback canvas at exactly half size.
    factor = 2 if (width, height) == FALLBACK else 1
    sw, sh = NATIVE if factor == 2 else (content or (width, height))
    left = (width - sw // factor) // 2
    top = (height - sh // factor) // 2
    if factor == 2 and not (matches(64, top - 32, "") and matches(64, height - top + 32, "")):
        return False
    if not all(matches(left + x // factor, top + y // factor, color) for x, y, color in markers(sw, sh)):
        return False
    cx, cy = width // 2, height // 2
    if not matches(cx, cy, "rgb"):
        return False
    # Sample just inside/outside the circle on both axes to catch stretching.
    return all(matches(cx + dx * radius // factor, cy + dy * radius // factor, color)
               for dx, dy in ((1, 0), (-1, 0), (0, 1), (0, -1))
               for radius, color in ((74, "rgb"), (104, "")))


def wait(check, label, *processes, timeout=12):
    start = time.monotonic()
    while time.monotonic() - start < timeout:
        for process in processes:
            if process.poll() is not None:
                raise RuntimeError(f"{process.args[0]} exited with {process.returncode} during {label}")
        result = check()
        if result:
            return result
        time.sleep(.05)
    raise RuntimeError(f"Timed out during {label}")


def stop(process):
    if process.poll() is None:
        process.terminate()
        try:
            process.wait(4)
        except sp.TimeoutExpired:
            process.kill()
            process.wait()


def main(build, work, stack, depth, classic, settlement):
    # Only run on a fresh dummy server in a container without host GPU/input access.
    if not (Path("/run/.containerenv").exists() or Path("/.dockerenv").exists()):
        raise RuntimeError("Run in a disposable container")
    if Path("/dev/dri").exists() or Path("/dev/input").exists():
        raise RuntimeError("The container must have no host desktop devices")
    auth = work / "auth"
    auth.touch(mode=0o600)
    env = dict(PATH=os.environ["PATH"], HOME=str(work), XDG_RUNTIME_DIR=str(work),
               XDG_CONFIG_HOME=str(work), XAUTHORITY=str(auth), DISPLAY=":184", LANG="C")
    other = dict(env, DISPLAY=":185")
    os.umask(0o077)

    def start(*args, environment=env, **kwargs):
        process = sp.Popen(args, env=environment, cwd=work, **kwargs)
        stack.callback(stop, process)
        return process

    def run(*args):
        return sp.check_output(args, env=env, cwd=work, text=True, timeout=10)

    config = work / "dummy.conf"
    config.write_text(f"""Section "ServerFlags"
  Option "AutoAddDevices" "false"
  Option "AutoAddGPU" "false"
  Option "DontVTSwitch" "true"
  Option "AllowMouseOpenFail" "true"
EndSection
Section "Device"
  Identifier "dummydev"
  Driver "dummy"
  VideoRam 196608
EndSection
Section "Screen"
  Identifier "screen"
  Device "dummydev"
  DefaultDepth {depth}
EndSection
""")
    for server, args in [
        (":184", ["/usr/lib/xorg/Xorg", ":184", "-config", config, "-logfile", work / "xorg.log",
                  "-novtswitch", "-sharevts"]),
        (":185", ["Xvfb", ":185", "-screen", "0", "3840x4000x24"])]:
        path = Path("/tmp/.X11-unix/X" + server[1:])
        if path.exists():
            raise RuntimeError("Test display already in use")
        run("xauth", "add", server, ".", secrets.token_hex(16))
        x = start(*args, "-auth", auth, "-noreset", "-nolisten", "tcp", "-extension", "GLX",
                  stderr=sp.DEVNULL)
        wait(path.is_socket, "X server startup", x)
    assert "DUMMY0 connected" in run("xrandr", "--current")
    for output, modeline in [
        ("DUMMY0", "3840x2160 533.00 3840 3888 3920 4000 2160 2163 2168 2222 +hsync -vsync"),
        # The dummy driver may not support rotating the CRTC.
        ("DUMMY0", "1976x2752 452.50 1976 2152 2368 2760 2752 2755 2765 2847 +hsync -vsync"),
        ("DUMMY0", "1080x2400 225.00 1080 1152 1264 1448 2400 2403 2413 2484 +hsync -vsync"),
        ("DUMMY1", "1920x480R 61.50 1920 1968 2000 2080 480 483 493 499 +hsync -vsync")]:
        run("xrandr", "--newmode", *modeline.split())
        run("xrandr", "--addmode", output, modeline.split()[0])
    run("xrandr", "--output", "DUMMY0", "--mode", "3840x2160", "--primary",
        "--output", "DUMMY1", "--mode", "1920x480R", "--pos", "1920x2160")
    os.environ["XAUTHORITY"] = str(auth)
    server_x = display.Display(env["DISPLAY"])
    client_x = display.Display(other["DISPLAY"])
    stack.callback(server_x.close)
    stack.callback(client_x.close)
    root = server_x.screen().root
    client_root = client_x.screen().root
    wm = start("openbox", "--sm-disable")
    atom = server_x.intern_atom
    wait(lambda: root.get_full_property(atom("_NET_SUPPORTING_WM_CHECK"), X.AnyPropertyType),
         "Openbox", wm)

    def create(x, y, width, height):
        window = root.create_window(x, y, width, height, 0, server_x.screen().root_depth,
                                    X.InputOutput, X.CopyFromParent, background_pixel=0xffc00 if depth == 30 else 0xff00)
        window.set_wm_normal_hints(flags=5, x=x, y=y, width=width, height=height)
        window.map()
        server_x.sync()
        wait(lambda: window.get_full_property(atom("_NET_FRAME_EXTENTS"), X.AnyPropertyType),
             "window decorations", wm)
        return window

    def rect(window):
        p = root.translate_coords(window, 0, 0)
        g = window.get_geometry()
        return p.x, p.y, g.width, g.height

    def screens():
        lines = run("xrandr", "--listmonitors").splitlines()
        return [row.split()[2] for row in lines[1:]]

    def layout(width, height):
        out = screens()
        return (len(out) == 2 and out[0].startswith(f"{width}/") and f"x{height}/" in out[0]
                and out[0].endswith(f"+{max(0, 1920 - width)}+0")
                and out[1].endswith(f"+{max(0, width - 1920)}+{height}"))

    assert layout(3840, 2160)
    first = create(2500, 500, 900, 650)
    second = create(2600, 2240, 480, 300)
    removed = create(200, 430, 540, 380)
    before = rect(first), rect(second)
    print("Initial:", before, screens(), flush=True)
    password = secrets.token_hex(16)
    sam = work / "SAM"
    sam.write_text(run(build / "winpr/tools/hash-cli/winpr-hash", "-u", "tester", "-p", password,
                       "-f", "sam"))
    cli = build / "server/shadow/cli/freerdp-shadow-cli"
    client = build / "client/X11/xfreerdp"
    config = dict(env, FREERDP_SHADOW_ADAPTIVE="1", FREERDP_SHADOW_CONTROL="1",
                  FREERDP_SHADOW_DYNAMIC_CONTROL="1", FREERDP_SHADOW_INTERFACE="lo",
                  FREERDP_SHADOW_ASPECT="2752x1976", FREERDP_SHADOW_INPUT="2752x1976",
                  FREERDP_SHADOW_SCALE="2/3")
    pass_fds = ()
    if settlement:
        shim = work / "settle-barrier.so"
        source = Path(__file__).resolve().with_name("settle_barrier.c")
        run("cc", "-shared", "-fPIC", "-o", shim, source, "-ldl", "-lX11")
        barrier, child = socket.socketpair()
        stack.callback(barrier.close)
        stack.callback(child.close)
        barrier.settimeout(10)
        config.update(LD_PRELOAD=str(shim), TEST_SETTLE_FD=str(child.fileno()))
        pass_fds = (child.fileno(),)
    shadow = start(cli, *(["-gfx"] if classic else []), f"/port:{BASE}", "/monitors:0", "/bind-address:127.0.0.1",
                   "/sec:nla", f"/sam-file:{sam}", "+auth", "+may-view", "+may-interact",
                   "/max-connections:1", environment=config, pass_fds=pass_fds)
    control = work / "console-rdp-dynamic.sock"
    wait(control.is_socket, "management socket", shadow)
    sock = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
    sock.settimeout(4)
    sock.bind(str(work / "check"))
    sock.connect(str(control))

    def command(cmd="status"):
        sock.send(cmd.encode())
        try:
            result = json.loads(sock.recv(4096))
        except TimeoutError:
            if shadow.poll() is not None:
                raise RuntimeError(f"Shadow exited with {shadow.returncode} during {cmd}")
            raise
        if result.get("error"):
            raise RuntimeError(result)
        return result

    def launch(port, size, dynamic=False):
        proc = start(client, f"/v:127.0.0.1:{port}", "/u:tester", "/d:", "/from-stdin",
                     "/cert:ignore", "/sec:nla", f"/size:{size}", "-clipboard",
                     "-gfx" if classic else "/gfx:AVC420:off,AVC444:off,progressive:on",
                     *(["/dynamic-resolution"] if dynamic else []), stdin=sp.PIPE, environment=other)
        with proc.stdin:
            proc.stdin.write((password + "\n").encode())
        return proc

    def viewer(proc):
        return wait(lambda: next((w for w in client_root.query_tree().children
                                  if w.get_attributes().map_state == X.IsViewable
                                  and w.get_geometry().width > 500), None),
                    "native RDP client", proc, shadow)

    def connect(port, size, dynamic=False):
        proc = launch(port, size, dynamic)
        return proc, viewer(proc)

    def restored():
        return (not (work / "console-rdp-x11.layout").exists() and layout(3840, 2160)
                and (rect(first), rect(second)) == before)

    assert not command()["listening"]
    assert command(f"yes 127.0.0.1 {DYNAMIC} lo")["listening"]
    if settlement:
        child.close()

        def intervene(panel_x, times=1):
            # The server pauses after XUngrabServer on each armed modeset.
            # Change the actual dummy CRTCs before it validates the result.
            barrier.sendall(b"!")
            peer = launch(DYNAMIC, "2752x1976")
            for attempt in range(times):
                assert barrier.recv(1) == b"?"
                try:
                    assert layout(*LANDSCAPE), screens()
                    run("xrandr", "--output", "DUMMY0", "--mode", "3840x2160", "--primary",
                        "--pos", "0x0", "--output", "DUMMY1", "--mode", "1920x480R",
                        "--pos", f"{panel_x}x2160")
                    changed = screens()
                    assert changed[1].endswith(f"+{panel_x}+2160"), changed
                finally:
                    barrier.sendall(b"+!" if attempt + 1 < times else b"+")
            return peer, changed

        def completed():
            state = command()
            if not state["pending"] and (state["exact"] or state["fallbacks"] > initial["fallbacks"]):
                return state

        initial = command()
        proc, _ = intervene(1920)
        window = viewer(proc)
        state = wait(completed, "exact mode after WM rollback", proc, shadow)
        assert state["exact"] and state["fallbacks"] == initial["fallbacks"], state
        assert state["reason"] == "none" and layout(*LANDSCAPE), (state, screens())
        for stage in ("requested", "applied", "graphics"):
            assert (state[stage + "_width"], state[stage + "_height"]) == LANDSCAPE, state
        overlay = static_pattern(root, depth)
        server_x.sync()
        wait(lambda: received_pattern(window, *LANDSCAPE), "unscaled image after rollback", proc, shadow)
        overlay.destroy()
        server_x.sync()
        stop(proc)
        wait(restored, "exact restoration after retry", shadow)
        assert "console-rdp-" not in run("xrandr", "--current")
        print("WM rollback retried with exact graphics and no fallback OK", flush=True)

        # A desktop that insists on its original configuration gets the
        # initial attempt and two retries, then a safe fitted session.
        proc, _ = intervene(1920, times=3)
        viewer(proc)
        state = wait(completed, "bounded retries", proc, shadow)
        assert state["reason"] == "provider_rejected" and not state["exact"], state
        assert state["fallbacks"] == initial["fallbacks"] + 1 and restored(), state
        stop(proc)
        wait(lambda: not (work / "freerdp-shadow-control.sock").exists(), "fitted disconnect", shadow)
        print("Persistent WM rollback reached the bounded fallback OK", flush=True)

        # An independently moved lower monitor must keep its new position
        # even after disconnect and crash recovery.
        proc, changed = intervene(0)
        wait(lambda: proc.poll() is not None, "foreign layout disconnect", shadow)
        state = command()
        assert state["restore_failed"] and not state["exact"] and screens() == changed, state
        stop(shadow)
        assert screens() == changed
        recovery = sp.run([cli, "/dynamic-recover"], env=env, cwd=work, timeout=10)
        assert recovery.returncode > 0 and screens() == changed, screens()
        print("Independent monitor rearrangement protected OK", flush=True)
        return
    with socket.create_connection(("127.0.0.1", DYNAMIC), timeout=2):
        assert restored() and not command()["pending"]
    time.sleep(.2)
    proc, window = connect(DYNAMIC, "2752x1976", True)
    wait(lambda: command()["exact"] and layout(2752, 1976), "exact iPad size", proc, shadow)
    print("Adapted:", rect(first), rect(second), screens(), command(), flush=True)
    assert abs(rect(first)[2] - before[0][2] * 2752 / 3840) < 8
    assert abs(rect(first)[3] - before[0][3] * 1976 / 2160) < 8
    x, y, w, h = before[1]
    assert rect(second) == (x - 1088, y - 184, w, h)

    def visible():
        x, y, _, _ = rect(first)
        color = window.get_image(x + 35, y + 35, 1, 1, X.ZPixmap, 0xffffffff).data
        return color[1] > 180 and color[0] < 90 and color[2] < 90

    wait(visible, "initial image", proc, shadow)
    time.sleep(.4)

    def resize(width, height):
        window.configure(width=width, height=height)
        client_x.sync()

        def committed():
            state = command()
            if (state["exact"] and not state["pending"]
                    and (state["requested_width"], state["requested_height"]) == (width, height)
                    and layout(width, height)):
                return state

        state = wait(committed, f"live resize to {width}x{height}", proc, shadow)
        for stage in ("requested", "applied", "graphics"):
            assert (state[stage + "_width"], state[stage + "_height"]) == (width, height), state
        print("Live", width, height, state, flush=True)

    for width, height in ((2240, 1440), (1920, 1080), LANDSCAPE):
        resize(width, height)
        wait(visible, f"new frame at {width}x{height}", proc, shadow)
        time.sleep(.4)

    overlay = static_pattern(root, depth)
    server_x.sync()
    wait(lambda: received_pattern(window, *LANDSCAPE), "initial static pattern", proc, shadow)

    # X11 unmaps send Suppress Output. A new provider surface is not yet
    # a new graphics surface. Remapping must deliver even a static desktop.
    window.configure(width=PORTRAIT[0], height=PORTRAIT[1])
    window.unmap()
    client_x.sync()
    wait(lambda: layout(*PORTRAIT) and command()["applied_width"] == PORTRAIT[0],
         "resize while hidden", proc, shadow)
    state = command()
    assert state["pending"] and (state["graphics_width"], state["graphics_height"]) == LANDSCAPE, state
    window.map()
    client_x.sync()
    wait(lambda: not command()["pending"] and received_pattern(window, *PORTRAIT),
         "complete portrait repaint after resume", proc, shadow)
    resize(*LANDSCAPE)
    wait(lambda: received_pattern(window, *LANDSCAPE), "landscape after resume", proc, shadow)
    print("Suspended output, resume and static repaint OK", flush=True)

    def send_click(x, y):
        # A single synthetic warp can be coalesced by the native client.
        for step in range(3, -1, -1):
            xtest.fake_input(client_x, X.MotionNotify,
                             x=x + step * (1 if x < 10 else -1), y=y)
            client_x.sync()
            time.sleep(.03)
        xtest.fake_input(client_x, X.ButtonPress, 1)
        xtest.fake_input(client_x, X.ButtonRelease, 1)
        client_x.sync()

    def check_click(x, y, expected=None):
        send_click(x, y)
        expected = expected or (x, y)

        def received_click():
            while server_x.pending_events():
                event = server_x.next_event()
                if event.type == X.ButtonPress and event.window == overlay:
                    actual = (event.root_x, event.root_y)
                    assert actual == expected, (actual, expected)
                    return True
            return False

        wait(received_click, f"click at {x},{y}", proc, shadow)

    for width, height in (PORTRAIT, LANDSCAPE) * 2 + (PHONE, PHONE[::-1], PHONE):
        resize(width, height)
        wait(lambda: received_pattern(window, width, height),
             f"static corners and circle at {width}x{height}", proc, shadow)
        window.set_input_focus(X.RevertToParent, X.CurrentTime)
        client_x.sync()
        for x, y in ((1, 1), (width - 2, 1), (1, height - 2),
                     (width - 2, height - 2), (width // 2, height // 2)):
            check_click(x, y, (max(0, 1920 - width) + x, y))
        symbol = XK.string_to_keysym("j")
        key = server_x.keysym_to_keycode(symbol)
        for event in (X.KeyPress, X.KeyRelease):
            xtest.fake_input(client_x, event, client_x.keysym_to_keycode(symbol))
            client_x.sync()
            down = event == X.KeyPress
            wait(lambda: bool(server_x.query_keymap()[key // 8] & (1 << (key % 8))) == down,
                 "keyboard after rotation", proc, shadow)
    print("Live rotation, aspect ratio, clicks and keyboard delivery OK", flush=True)
    window.configure(width=FALLBACK[0], height=FALLBACK[1])
    client_x.sync()

    def fitted(size):
        state = command()
        if (not state["pending"] and state["reason"] == "provider_rejected"
                and (state["requested_width"], state["requested_height"]) == size and restored()):
            assert not state["exact"], state
            assert (state["graphics_width"], state["graphics_height"]) == size, state
            return state

    state = wait(lambda: fitted(FALLBACK), "portrait fallback", proc, shadow)
    # The ordinary listener is padded, with 2/3 scaling only at depth 30.
    assert (state["applied_width"], state["applied_height"]) == (
        (2560, 1840) if depth == 30 else (3840, 2756)), state
    wait(lambda: received_pattern(window, *FALLBACK), "centered portrait fit", proc, shadow)
    top = (FALLBACK[1] - NATIVE[1] // 2) // 2
    # A stray click in a bar would be seen before the next expected event.
    send_click(300, top - 32)
    check_click(0, top, (0, 0))
    send_click(500, FALLBACK[1] - top + 32)
    check_click(1919, FALLBACK[1] - top - 1, (3839, 2159))
    resize(*LANDSCAPE)
    wait(lambda: received_pattern(window, *LANDSCAPE), "exact after fallback", proc, shadow)
    check_click(1700, 400)
    overlay.destroy()
    server_x.sync()
    print("Fitted portrait, bars and return to exact dimensions OK", flush=True)
    first.configure(x=600, y=700, width=500, height=320)
    removed.destroy()
    server_x.sync()
    new = create(140, 250, 300, 200)
    new_width = rect(new)[2]
    assert not command("no")["listening"]
    wait(restored, "layout after disabling dynamic mode", shadow)
    assert abs(rect(new)[2] - new_width * 3840 / 2752) < 8
    stop(proc)
    assert "console-rdp-" not in run("xrandr", "--current")
    print("Window restoration and mode cleanup OK", flush=True)
    proc, window = connect(BASE, "2752x1976")
    wait(lambda: (work / "freerdp-shadow-control.sock").is_socket(), "ordinary session", proc, shadow)
    assert restored()
    assert command(f"yes 127.0.0.1 {DYNAMIC} lo")["listening"]
    assert proc.poll() is None and restored()
    stop(proc)
    wait(lambda: not (work / "freerdp-shadow-control.sock").exists(), "ordinary disconnect", shadow)
    # Reproduce the initial size sent by Windows App on iPhone. The dummy
    # CRTC usually lacks rotation, so the timing then aligns on X.
    initial = command()
    proc, window = connect(DYNAMIC, "%dx%d" % IPHONE, True)

    def aligned(size):
        state = command()
        if not state["pending"] and (state["requested_width"], state["requested_height"]) == size:
            assert not state["exact"] and state["reason"] == "aligned", state
            assert state["fallbacks"] == initial["fallbacks"], state
            assert state["resizes"] > initial["resizes"], state
            assert (state["graphics_width"], state["graphics_height"]) == size, state
            return state["applied_width"], state["applied_height"]

    # Both landscape canvases use one timing but require distinct padding.
    for size in (IPHONE, (1874, 1004), (1878, 1004)):
        width, height = size
        if size != IPHONE:
            window.configure(width=width, height=height)
            client_x.sync()
        sw, sh = wait(lambda: aligned(size), f"aligned layout for {size}", proc, shadow)
        if size == IPHONE:
            assert (sw, sh) in ((1004, 1872), (1000, 1873)), (sw, sh)
        else:
            assert (sw, sh) == (1872, 1004), (sw, sh)
        assert layout(sw, sh), screens()
        overlay = static_pattern(root, depth, [(sw, sh)])
        server_x.sync()
        wait(lambda: received_pattern(window, width, height, (sw, sh)),
             f"unscaled corners and circle at {size}", proc, shadow)
        window.set_input_focus(X.RevertToParent, X.CurrentTime)
        client_x.sync()
        left, top = (width - sw) // 2, (height - sh) // 2
        offset = max(0, 1920 - sw)
        # Ignore the last pixel in the padding, accept both picture edges.
        send_click(width - 1, height - 1)
        check_click(left, top, (offset, 0))
        check_click(left + sw - 1, top + sh - 1, (offset + sw - 1, sh - 1))
        overlay.destroy()
        server_x.sync()
    stop(proc)
    wait(restored, "aligned display disconnect", shadow)
    assert "console-rdp-" not in run("xrandr", "--current")
    print("iPhone initial size, aligned live resize, edge clicks and restoration OK", flush=True)
    fallbacks = command()["fallbacks"]
    proc, window = connect(DYNAMIC, "3000x3000")
    state = wait(lambda: fitted((3000, 3000)), "unsupported size fallback", proc, shadow)
    assert state["fallbacks"] > fallbacks, state
    stop(proc)
    wait(lambda: not (work / "freerdp-shadow-control.sock").exists(), "fallback disconnect", shadow)
    print("Fixed listener, hot rebind and unsupported-size fallback OK", flush=True)
    proc, window = connect(DYNAMIC, "2752x1976")
    wait(lambda: command()["exact"] and layout(2752, 1976), "before transport loss", proc, shadow)
    wait(visible, "image before transport loss", proc, shadow)
    count = command()["resizes"]
    proc.kill()
    proc.wait(3)
    wait(lambda: command()["grace"], "grace interval", shadow, timeout=4)
    assert layout(2752, 1976)
    proc, window = connect(DYNAMIC, "2752x1976")
    wait(lambda: command()["exact"] and not command()["grace"], "resume after loss", proc, shadow)
    wait(visible, "image after resume", proc, shadow)
    assert command()["resizes"] == count and layout(2752, 1976)
    print("Transport loss and authenticated resume OK", flush=True)
    stop(proc)
    wait(restored, "clean disconnect", shadow, timeout=4)
    proc, window = connect(DYNAMIC, "2752x1976")
    wait(lambda: command()["exact"] and layout(2752, 1976), "before crash", proc, shadow)
    shadow.kill()
    shadow.wait(3)
    stop(proc)
    run(cli, "/dynamic-recover")
    wait(restored, "post-crash recovery")
    run(cli, "/dynamic-recover")
    print("Crash restoration and idempotent recovery OK", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--depth", type=int, choices=(24, 30), default=24)
    parser.add_argument("--classic", action="store_true", help="exercise legacy desktop reactivation")
    parser.add_argument("--settlement", action="store_true", help="exercise external RandR changes")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="rdp-x11-") as directory, contextlib.ExitStack() as cleanup:
        main(args.build.resolve(), Path(directory), cleanup, args.depth, args.classic, args.settlement)
