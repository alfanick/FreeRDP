#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run in a private container with Xorg dummy, Xvfb, Openbox and Python Xlib.

Example: python3 -B server/shadow/X11/test/test_dynamic.py /build/baseline
Build the CLI, winpr-hash and xfreerdp targets first. No host display is used.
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

from Xlib import X, display
from Xlib.ext import xtest

BASE = 38454
DYNAMIC = BASE + 1


def wait(check, label, *processes, timeout=12):
    start = time.monotonic()
    while time.monotonic() - start < timeout:
        for process in processes:
            if process.poll() is not None:
                raise RuntimeError(f"{process.args[0]} exited during {label}")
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


def main(build, work, stack, depth):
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
        (":185", ["Xvfb", ":185", "-screen", "0", "3840x3000x24"])]:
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
                and out[0].endswith("+0+0") and out[1].endswith(f"+{width - 1920}+{height}"))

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
    shadow = start(cli, f"/port:{BASE}", "/monitors:0", "/bind-address:127.0.0.1",
                   "/sec:nla", f"/sam-file:{sam}", "+auth", "+may-view", "+may-interact",
                   "/max-connections:1", environment=config)
    control = work / "console-rdp-dynamic.sock"
    wait(control.is_socket, "management socket", shadow)
    sock = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
    sock.settimeout(4)
    sock.bind(str(work / "check"))
    sock.connect(str(control))

    def command(cmd="status"):
        sock.send(cmd.encode())
        result = json.loads(sock.recv(4096))
        if result.get("error"):
            raise RuntimeError(result)
        return result

    def connect(port, size, dynamic=False):
        proc = start(client, f"/v:127.0.0.1:{port}", "/u:tester", "/d:", "/from-stdin",
                     "/cert:ignore", "/sec:nla", f"/size:{size}", "-clipboard",
                     "/gfx:AVC420:off,AVC444:off,progressive:on",
                     *(["/dynamic-resolution"] if dynamic else []), stdin=sp.PIPE, environment=other)
        with proc.stdin:
            proc.stdin.write((password + "\n").encode())
        window = wait(lambda: next((w for w in client_root.query_tree().children
                                    if w.get_attributes().map_state == X.IsViewable
                                    and w.get_geometry().width > 500), None),
                      "native RDP client", proc, shadow)
        return proc, window

    def restored():
        return (not (work / "console-rdp-x11.layout").exists() and layout(3840, 2160)
                and (rect(first), rect(second)) == before)

    assert not command()["listening"]
    assert command(f"yes 127.0.0.1 {DYNAMIC} lo")["listening"]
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
    for width, height in ((2240, 1440), (1920, 1080), (2752, 1976)):
        window.configure(width=width, height=height)
        client_x.sync()
        wait(lambda: layout(width, height) and command()["exact"] and not command()["pending"],
             f"live resize to {width}x{height}", proc, shadow)
        wait(visible, f"new frame at {width}x{height}", proc, shadow)
        print("Live", width, height, command(), flush=True)
        time.sleep(.4)
    window.set_input_focus(X.RevertToParent, X.CurrentTime)
    client_x.sync()
    # A single synthetic warp can be coalesced by the native client.
    for x, y in ((1, 1), (2750, 1974), (1700, 400)):
        for step in range(3, -1, -1):
            xtest.fake_input(client_x, X.MotionNotify,
                             x=x + step * (1 if x < 10 else -1), y=y)
            client_x.sync()
            time.sleep(.03)
        xtest.fake_input(client_x, X.ButtonPress, 1)
        xtest.fake_input(client_x, X.ButtonRelease, 1)
        client_x.sync()
        wait(lambda: (root.query_pointer().root_x, root.query_pointer().root_y) == (x, y),
             "absolute pointer", proc, shadow)
    print("Live resizing and pointer delivery OK", flush=True)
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
    proc, window = connect(DYNAMIC, "3000x3000")
    wait(lambda: command()["fallbacks"] and restored(), "unsupported size fallback", proc, shadow)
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
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="rdp-x11-") as directory, contextlib.ExitStack() as cleanup:
        main(args.build.resolve(), Path(directory), cleanup, args.depth)
