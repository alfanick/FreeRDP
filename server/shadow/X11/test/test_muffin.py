#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Run the real X11 layout engine under Muffin in an isolated Linux namespace.

Run with python3 test_muffin.py on Mint with bubblewrap, Xorg, xauth, xrandr,
python3-xlib, muffin, dbus-run-session, a C compiler and X11/XRandR headers.
Install xserver-xorg-video-dummy or supply --dummy /path/to/dummy_drv.so.
No build directory, host display, real input devices or desktop bus are used.
"""

import argparse
import ctypes as c
import os
from pathlib import Path
import secrets
import subprocess as sp
import time

from Xlib import X, XK, Xatom, Xutil, display
from Xlib.ext import xtest

ORIGINAL = (3840, 2160)
LANDSCAPE = (2752, 1976)
PORTRAIT = (1976, 2752)
PANEL = 48
JOURNAL = Path("/run/test/console-rdp-x11.layout")
DUMMY = Path("/usr/lib/xorg/modules/drivers/dummy_drv.so")
DIRECTIONS = {"L": "Left", "R": "Right", "U": "Up", "D": "Down"}


def sandbox(dummy):
    # XTEST is used only inside a private IPC, network and mount namespace.
    # Mount the source read-only and run everything else on fresh tmpfs.
    args = ["bwrap", "--unshare-all", "--uid", "0", "--gid", "0", "--new-session",
            "--die-with-parent", "--ro-bind", "/usr", "/usr", "--ro-bind", "/etc", "/etc",
            "--symlink", "usr/bin", "/bin", "--symlink", "usr/lib", "/lib",
            "--symlink", "usr/lib64", "/lib64", "--proc", "/proc", "--dev", "/dev",
            "--tmpfs", "/tmp", "--tmpfs", "/run", "--perms", "0700", "--dir", "/run/test",
            "--tmpfs", "/var", "--dir", "/var/log",
            "--ro-bind", Path(__file__).resolve().parents[1], "/src", "--chdir", "/src/test"]
    if dummy != DUMMY:
        args.extend(["--tmpfs", DUMMY.parent, "--ro-bind", dummy.resolve(strict=True), DUMMY])
    args.extend(["dbus-run-session", "--", "python3", "-Bu", "-c", "import test_muffin as m; m.run()"])
    os.execvpe("bwrap", args, dict(PATH="/usr/bin:/bin", LANG="C.UTF-8", HOME="/tmp/home",
                                   XDG_RUNTIME_DIR="/run/test", GSETTINGS_BACKEND="memory",
                                   GIO_USE_VFS="local", NO_AT_BRIDGE="1", LIBGL_ALWAYS_SOFTWARE="1",
                                   DISPLAY=":171", XAUTHORITY="/tmp/auth"))


def wait(check, label):
    end = time.monotonic() + 6
    while time.monotonic() < end:
        value = check()
        if value:
            return value
        time.sleep(.025)
    raise RuntimeError(f"Timed out waiting for {label}")


class Box(c.Structure):
    _fields_ = [(field, c.c_int) for field in "xywh"]


class Driver:
    def __init__(self):
        self.lib = c.CDLL("/tmp/layout.so")
        args = [c.c_void_p, c.POINTER(c.c_void_p)]
        self.lib.x11_layout_resize.argtypes = [*args, Box, c.c_int, c.c_int, c.POINTER(Box)]
        self.lib.x11_layout_restore.argtypes = [*args, c.POINTER(Box)]
        self.lib.x11_layout_recover.argtypes = []
        self.lib.x11_layout_error.restype = c.c_char_p
        for func in (self.lib.x11_layout_resize, self.lib.x11_layout_restore, self.lib.x11_layout_recover):
            func.restype = c.c_bool
        x11 = c.CDLL("libX11.so.6")
        x11.XOpenDisplay.restype = c.c_void_p
        self.dpy = c.c_void_p(x11.XOpenDisplay(None))
        assert self.dpy
        self.lease = c.c_void_p()

    def change(self, size):
        result = Box()
        args = self.dpy, c.byref(self.lease)
        if size == ORIGINAL:
            ok = self.lib.x11_layout_restore(*args, c.byref(result))
        else:
            ok = self.lib.x11_layout_resize(*args, Box(0, 0, *ORIGINAL), *size, c.byref(result))
        assert ok, (size, self.lib.x11_layout_error())
        assert (result.x, result.y, result.w, result.h) == (0, 0, *size)
        assert JOURNAL.exists() == (size != ORIGINAL)


def frame_for(mode, size, split=.5):
    width, height = size
    x = round(width * split)
    y = (height - PANEL) // 2
    return (x if "R" in mode else 0, PANEL + (y if "D" in mode else 0),
            x if "L" in mode else width - x if "R" in mode else width,
            y if "D" in mode or "U" in mode else height - PANEL)


class Desktop:
    def __init__(self):
        self.d = display.Display()
        self.root = self.d.screen().root
        self.root.change_attributes(event_mask=X.SubstructureNotifyMask)
        self.atom = self.d.intern_atom
        window = wait(lambda: self.prop(self.root, "_NET_SUPPORTING_WM_CHECK"), "Muffin")[0]
        wm = self.d.create_resource_object("window", window)
        assert self.prop(wm, "_NET_SUPPORTING_WM_CHECK")[0] == window
        version = wait(lambda: self.prop(wm, "_MUFFIN_VERSION"), "Muffin version")
        print("Muffin", version.decode())
        self.driver = Driver()
        panel = self.root.create_window(0, 0, 3840, PANEL, 0, X.CopyFromParent)
        panel.change_property(self.atom("_NET_WM_WINDOW_TYPE"), Xatom.ATOM, 32,
                              [self.atom("_NET_WM_WINDOW_TYPE_DOCK")])
        panel.change_property(self.atom("_NET_WM_STRUT_PARTIAL"), Xatom.CARDINAL, 32,
                              [0, 0, PANEL, 0, 0, 0, 0, 0, 0, 3839, 0, 0])
        panel.map()
        self.d.sync()
        self.windows = []

    def prop(self, win, name):
        prop = win.get_full_property(self.atom(name), X.AnyPropertyType)
        return prop.value if prop else ()

    def check_screen(self, size):
        width, height = size
        expected = (0, PANEL, width, height + 480 - PANEL)
        wait(lambda: tuple(self.prop(self.root, "_NET_WORKAREA")[:4]) == expected,
             f"work area {expected}")
        output = sp.check_output(["xrandr", "--listmonitors"], text=True).splitlines()
        assert len(output) == 3 and output[1].split()[2].endswith("+0+0"), output
        assert output[2].split()[2].endswith(f"+{width - 1920}+{height}"), output

    def create(self, mode="", minimum=1, shadows=False, states=(), terminal=False):
        win = self.root.create_window(160, 160, 620, 380, 0, X.CopyFromParent)
        self.windows.append(win)
        win.set_wm_class("test", "test")
        flags = Xutil.PPosition | Xutil.PMinSize
        if terminal:
            flags |= Xutil.PResizeInc | Xutil.PBaseSize
        win.set_wm_normal_hints(flags=flags, x=160, y=160, min_width=minimum, min_height=60,
                                base_width=0, base_height=0, width_inc=8, height_inc=18)
        if states:
            win.change_property(self.atom("_NET_WM_STATE"), Xatom.ATOM, 32,
                                [self.atom("_NET_WM_STATE_" + name) for name in states])
        if shadows:
            motif = self.atom("_MOTIF_WM_HINTS")
            win.change_property(motif, motif, 32, [2, 0, 0, 0, 0])
            win.change_property(self.atom("_GTK_FRAME_EXTENTS"), Xatom.CARDINAL, 32, [8, 8, 8, 8])
        win.map()
        self.d.sync()
        wait(lambda: list(self.prop(self.root, "_NET_ACTIVE_WINDOW")) == [win.id], "window focus")
        for direction in mode:
            self.push(direction)
        return win

    def clear(self):
        for win in self.windows:
            win.destroy()
        self.d.sync()
        ids = {win.id for win in self.windows}
        wait(lambda: ids.isdisjoint(self.prop(self.root, "_NET_CLIENT_LIST")), "window removal")
        self.windows.clear()

    def push(self, direction):
        names = ("Super_L", DIRECTIONS[direction]) if direction else ("Alt_L", "F5")
        codes = [self.d.keysym_to_keycode(XK.string_to_keysym(name)) for name in names]
        for code in codes:
            xtest.fake_input(self.d, X.KeyPress, code)
        for code in reversed(codes):
            xtest.fake_input(self.d, X.KeyRelease, code)
        self.d.sync()
        time.sleep(.06)

    def divider(self, left, x, delta):
        time.sleep(.35)  # Let the compositor finish animating the newly tiled frame.
        # Drag by the title-bar edge, where the resize handle is accessible.
        xtest.fake_input(self.d, X.MotionNotify, x=x - 1, y=PANEL + 22)
        self.d.sync()
        time.sleep(.08)
        xtest.fake_input(self.d, X.ButtonPress, 1)
        for i in range(1, 9):
            xtest.fake_input(self.d, X.MotionNotify, x=x - 1 + delta * i // 8, y=PANEL + 22)
            self.d.sync()
            time.sleep(.025)
        wait(lambda: self.inspect(left)[0][2] == x + delta, "divider drag")
        xtest.fake_input(self.d, X.ButtonRelease, 1)
        self.d.sync()

    def inspect(self, win):
        # Read named WM properties independently of the implementation's bitmask.
        points = self.root.translate_coords(win, 0, 0)
        g = win.get_geometry()
        left, right, top, bottom = self.prop(win, "_NET_FRAME_EXTENTS") or (0, 0, 0, 0)
        if not any((left, right, top, bottom)):
            shadows = self.prop(win, "_GTK_FRAME_EXTENTS") or (0, 0, 0, 0)
            left, right, top, bottom = (-n for n in shadows)
        frame = points.x - left, points.y - top, g.width + left + right, g.height + top + bottom
        value = self.prop(win, "_GTK_EDGE_CONSTRAINTS")
        edges = {k for k, bit in zip("URDL", (1, 4, 16, 64)) if value and (value[0] & (bit * 3)) == bit}
        states = self.prop(win, "_NET_WM_STATE")
        vertical = self.atom("_NET_WM_STATE_MAXIMIZED_VERT") in states
        return frame, edges, vertical

    def check(self, win, mode, size=ORIGINAL, split=.5, floating=False):
        expected = frame_for(mode, size, split)
        fixed = set("URDL") - {dict(U="D", D="U", L="R", R="L")[k] for k in mode}
        target = expected, (set() if floating else fixed), not floating
        try:
            wait(lambda: self.inspect(win) == target, str(target))
        except RuntimeError:
            raise AssertionError((mode, "expected", target, "got", self.inspect(win))) from None

    def change(self, size):
        # Check the request stream as well as the result: Muffin can undo a
        # spurious generic move before a final frame measurement catches it.
        self.d.sync()
        while self.d.pending_events():
            self.d.next_event()
        self.driver.change(size)
        self.check_screen(size)
        while self.d.pending_events():
            event = self.d.next_event()
            if event.type == X.ClientMessage and event.client_type == self.atom("_NET_MOVERESIZE_WINDOW"):
                assert not self.inspect(event.window)[1], "Explicit move on a native tile"

    def layouts(self):
        for modes in ("L R", "U D", "LU LD RU RD", "LU LD R", "RU RD L", "LU RU D", "LD RD U"):
            windows = {mode: self.create(mode) for mode in modes.split()}
            for size in (ORIGINAL, LANDSCAPE, PORTRAIT, LANDSCAPE, ORIGINAL):
                if size != ORIGINAL or self.driver.lease:
                    self.change(size)
                for mode, win in windows.items():
                    self.check(win, mode, size)
            self.clear()
            print("PASS native tiles", modes)

    def custom(self):
        left, right = self.create("L"), self.create("R")
        self.check(right, "R")
        self.divider(left, 1920, 768)
        self.check(left, "L", split=.7)
        for size in (LANDSCAPE, PORTRAIT, ORIGINAL):
            self.change(size)
            self.check(left, "L", size, .7)
            self.check(right, "R", size, .7)
        # An intentional adjustment while connected should remain a native split.
        self.change(LANDSCAPE)
        self.divider(left, round(2752 * .7), round(2752 * .6) - round(2752 * .7))
        self.check(left, "L", LANDSCAPE, .6)
        self.change(ORIGINAL)
        self.check(left, "L", split=.6)
        self.check(right, "R", split=.6)
        self.clear()
        print("PASS 70/30, remote adjustment to 60/40 and restoration")

    def mixed(self):
        tile = self.create("LU", terminal=True)
        floating = self.create(terminal=True)
        before = self.inspect(floating)[0]
        maximized = self.create(states=("MAXIMIZED_HORZ", "MAXIMIZED_VERT"))
        fullscreen = self.create(states=("FULLSCREEN",))
        for size in (ORIGINAL, LANDSCAPE, PORTRAIT, ORIGINAL):
            width, height = size
            if size != ORIGINAL or self.driver.lease:
                self.change(size)
            self.check(tile, "LU", size)
            usable = (0, PANEL, width, height - PANEL)
            wait(lambda: self.inspect(maximized)[0] == usable, f"maximized frame {usable}")
            wait(lambda: self.inspect(fullscreen)[0] == (0, 0, *size), f"fullscreen frame {size}")
            for win, state in ((maximized, "MAXIMIZED_HORZ"), (maximized, "MAXIMIZED_VERT"),
                               (fullscreen, "FULLSCREEN")):
                assert self.atom("_NET_WM_STATE_" + state) in self.prop(win, "_NET_WM_STATE")
            if size == ORIGINAL:
                wait(lambda: self.inspect(floating)[0] == before, "original terminal frame")
            else:
                target = round(before[2] * width / ORIGINAL[0])
                wait(lambda: 0 <= target - self.inspect(floating)[0][2] < 8, "terminal projection")
            client = floating.get_geometry()
            assert client.width % 8 == 0 and client.height % 18 == 0
            assert self.inspect(floating)[1:] == (set(), False)
        self.clear()
        print("PASS mixed floating, tiled, maximized, fullscreen and terminal resize increments")

    def changes(self):
        win = self.create("LU")
        self.check(win, "LU")
        self.change(LANDSCAPE)
        self.push(None)
        wait(lambda: not self.inspect(win)[2], "tile detached")
        self.change(ORIGINAL)
        self.check(win, "LU", floating=True)
        self.clear()
        win = self.create("R")
        self.check(win, "R")
        self.change(LANDSCAPE)
        self.push("D")
        self.check(win, "RD", LANDSCAPE)
        new = self.create("L")
        self.change(ORIGINAL)
        self.check(win, "RD")
        self.check(new, "L")
        self.clear()
        print("PASS detach, changed and new tiles")

    def minimum(self):
        win = self.create("L", minimum=1500)
        self.check(win, "L")
        self.change(LANDSCAPE)
        assert self.inspect(win)[0][2] >= 1500
        self.change(ORIGINAL)
        self.check(win, "L")
        self.clear()
        print("PASS oversized client does not veto requested mode")

    def crash(self):
        win = self.create("LD", shadows=True)
        self.check(win, "LD")
        sp.run(["python3", "-Bc", "import test_muffin as m; m.Driver().change(m.LANDSCAPE)"],
               check=True, timeout=10)
        self.check_screen(LANDSCAPE)
        self.check(win, "LD", LANDSCAPE)
        self.push(None)
        wait(lambda: not self.inspect(win)[2], "detached client with shadows")
        for _ in range(2):
            assert self.driver.lib.x11_layout_recover(), self.driver.lib.x11_layout_error()
        assert not JOURNAL.exists()
        self.check_screen(ORIGINAL)
        self.check(win, "LD", floating=True)
        self.clear()
        print("PASS recovery after driver exit, client-side shadows and duplicate recovery")


def run():
    if Path("/dev/input").exists() or Path("/dev/dri").exists() or Path.cwd() != Path("/src/test"):
        raise RuntimeError("Private namespace required")
    os.umask(0o077)
    Path("/tmp/home").mkdir()
    auth = Path("/tmp/auth")
    auth.touch()
    sp.run(["xauth", "add", ":171", ".", secrets.token_hex(16)], check=True)
    sp.run(["cc", "-fPIC", "-shared", "../x11_layout.c", "../x11_windows.c", "-lX11",
            "-lXrandr", "-o", "/tmp/layout.so"], check=True)
    config = Path("/tmp/dummy.conf")
    config.write_text("""Section "ServerFlags"
 Option "AutoAddDevices" "false"
 Option "AutoAddGPU" "false"
 Option "DontVTSwitch" "true"
EndSection
Section "Device"
 Identifier "dummydev"
 Driver "dummy"
 VideoRam 196608
EndSection
Section "Screen"
 Identifier "screen"
 Device "dummydev"
 DefaultDepth 24
EndSection
""")
    sp.Popen(["/usr/lib/xorg/Xorg", ":171", "-config", config, "-logfile", "/tmp/xorg.log",
              "-novtswitch", "-sharevts", "-auth", auth, "-noreset", "-nolisten", "tcp"],
             stderr=sp.DEVNULL)
    wait(lambda: sp.run(["xrandr", "--current"], stdout=sp.DEVNULL, stderr=sp.DEVNULL).returncode == 0,
         "dummy X server")
    # Advertise all timings before Muffin starts so adding a mode cannot simulate a hotplug.
    for output, timing in [
        ("DUMMY0", "3840x2160 533.00 3840 3888 3920 4000 2160 2163 2168 2222"),
        ("DUMMY0", "2752x1976 453.25 2752 2968 3264 3776 1976 1979 1989 2045"),
        ("DUMMY0", "1976x2752 452.50 1976 2152 2368 2760 2752 2755 2765 2847"),
        ("DUMMY1", "1920x480 61.50 1920 1968 2000 2080 480 483 493 499"),
    ]:
        sp.run(["xrandr", "--newmode", *timing.split(), "+hsync", "-vsync"], check=True)
        sp.run(["xrandr", "--addmode", output, timing.split()[0]], check=True)
    setup = ["xrandr", "--output", "DUMMY0", "--mode", "3840x2160", "--primary",
             "--output", "DUMMY1", "--mode", "1920x480", "--pos", "1920x2160"]
    sp.run(setup, check=True)
    sp.Popen(["muffin", "--x11", "--sm-disable"], stderr=sp.DEVNULL)
    desk = Desktop()
    sp.run(setup, check=True)
    desk.check_screen(ORIGINAL)
    desk.layouts()
    desk.custom()
    desk.mixed()
    desk.changes()
    desk.minimum()
    desk.crash()


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--dummy", type=Path, default=DUMMY)
    sandbox(parser.parse_args().dummy)
