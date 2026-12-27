#!/usr/bin/python3 -I
# SPDX-License-Identifier: Apache-2.0
"""Local, one-shot window manager operations for an approved Wayland desktop."""

import argparse
import fcntl
import json
import os
from pathlib import Path
import re
import secrets
import shutil
import socket
import stat
import subprocess
import sys
import tempfile
import time

HERE = Path(__file__).resolve().parent
UUID = "dynamic@console-rdp.alfanick.github.io"
BUS = "io.github.alfanick.ConsoleRDP.Layout"
OBJECT = "/io/github/alfanick/ConsoleRDP/Layout"
MIRROR = "io.github.alfanick.ConsoleRDP.Mirror"
APPROVAL = Path.home() / ".config/console-rdp/wayland/dynamic.approval"
CONNECTOR = re.compile(r"[A-Za-z0-9][A-Za-z0-9_.:-]{0,254}", re.ASCII)
LIMIT = 2 * 1024 * 1024


class Failure(Exception):
    pass


def check(condition, message):
    if not condition:
        raise Failure(message)


def private(path, directory=True):
    info = path.lstat()
    match = stat.S_ISDIR if directory else stat.S_ISREG
    check(match(info.st_mode) and info.st_uid == os.getuid() and not info.st_mode & 0o077,
          "Unsafe dynamic desktop state")
    return info


def save(path, value):
    private(path.parent)
    encoded = json.dumps(value, separators=(",", ":"), allow_nan=False).encode("ascii")
    check(len(encoded) <= LIMIT, "Too many windows to save safely")
    with tempfile.TemporaryDirectory(dir=path.parent) as directory:
        tmp = Path(directory) / "state"
        with tmp.open("xb") as out:
            os.fchmod(out.fileno(), 0o600)
            out.write(encoded)
            out.flush()
            os.fsync(out.fileno())
        tmp.replace(path)


def load(path):
    try:
        info = private(path, False)
    except FileNotFoundError:
        return None
    check(info.st_size <= LIMIT, "Oversized desktop state")
    return json.loads(path.read_bytes())


def check_output(name):
    check(name != "auto" and CONNECTOR.fullmatch(name), "Select a named physical display in setup")
    return name


def backend():
    names = set(os.getenv("XDG_CURRENT_DESKTOP", "").upper().split(":"))
    for name in ("HYPRLAND", "KDE", "GNOME"):
        if name in names:
            return name
    raise Failure("Dynamic desktop requires GNOME, Plasma or Hyprland")


def app_data():
    base = Path(os.getenv("XDG_DATA_HOME") or Path.home() / ".local/share")
    check(base.is_absolute(), "Invalid XDG_DATA_HOME")
    return base / "gnome-shell/extensions" / UUID


def install_extension():
    src, dest = HERE / "gnome", app_data()
    dest.mkdir(mode=0o700, parents=True, exist_ok=True)
    private(dest)
    check(not any(dest.iterdir()) or load(dest / ".console-rdp") == UUID,
          "An unmanaged GNOME extension already uses this identifier")
    save(dest / ".console-rdp", UUID)
    for name in ("extension.js", "metadata.json"):
        with tempfile.TemporaryDirectory(dir=dest) as tmp:
            staging = Path(tmp) / name
            staging.write_bytes((src / name).read_bytes())
            staging.replace(dest / name)


def consent(desktop, connector, temporary=False):
    text = (f"Let Console RDP fit {connector} to remote clients?\n\n"
            f"While connected, the {desktop} integration can move and resize application windows, "
            "create a virtual monitor and display a local copy. It will restore your layout "
            "on disconnect. Screen and input approval is separate.\n\n"
            + ("Access ends when the web share stops." if temporary else
               "This permission remains until you run rdpctl dynamic no."))
    if desktop == "KDE" and shutil.which("kdialog"):
        args = ["kdialog", "--title", "Console RDP", "--yesno", text]
    else:
        check(shutil.which("zenity"), "Install zenity to grant local window management access")
        args = ["zenity", "--question", "--default-cancel", "--no-markup", "--title=Console RDP",
                "--ok-label=Allow", "--cancel-label=Deny", "--text=" + text]
    reply = subprocess.run(args, stdin=subprocess.DEVNULL, timeout=120,
                           stderr=subprocess.DEVNULL if temporary else None,
                           env=dict(os.environ, GDK_BACKEND="wayland", QT_QPA_PLATFORM="wayland"))
    check(reply.returncode == 0, "Local dynamic desktop approval declined")


def scale(rect, src, dst):
    """Map frame edges independently, preserving adjoining boundaries."""
    x, y, w, h = rect
    ox, oy, ow, oh = src
    dx, dy, dw, dh = dst
    check(min(w, h, ow, oh, dw, dh) > 0, "Invalid window or work area dimensions")
    left, top = round((x - ox) * dw / ow), round((y - oy) * dh / oh)
    width = min(dw, max(1, round((x + w - ox) * dw / ow) - left))
    height = min(dh, max(1, round((y + h - oy) * dh / oh) - top))
    return [dx + max(0, min(left, dw - width)), dy + max(0, min(top, dh - height)), width, height]


def placements(saved, current, restoring):
    old = saved["original"] if restoring else saved.get("live", saved["original"])
    source = saved["source"]
    virtual = saved["virtual"]
    target = source if restoring else virtual
    current_by_id = {w["id"]: w for w in current["windows"]}
    original_ids = {w["id"] for w in old["windows"]}
    result = []
    for w in old["windows"]:
        if w["id"] not in current_by_id:
            continue
        rect = w["rect"] if restoring else scale(w["rect"], old["area"], current["area"])
        result.append(dict(w, rect=rect))
    if restoring:
        for w in current["windows"]:
            if w["id"] not in original_ids and w["output"] == virtual:
                result.append(dict(w, rect=scale(w["rect"], current["remote"], old["area"])))
    focus = old["focus"]
    if not restoring and focus not in {w["id"] for w in result}:
        focus = next((w["id"] for w in reversed(result) if not w.get("min")), "")
    return {"target": target, "windows": result, "focus": focus, "restore": restoring}


class Shell:
    """A short-lived session-bus exchange with one compositor, never a remote API."""

    def __init__(self, desktop):
        try:
            from gi.repository import Gio, GLib
        except ImportError as exc:
            raise Failure("Install Python GObject bindings and the Gio typelib for dynamic mode") from exc
        self.Gio, self.GLib = Gio, GLib
        self.bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
        self.kde = desktop == "KDE"
        self.owner = self.manager("GetNameOwner", "(s)", "org.kde.KWin" if self.kde else "org.gnome.Shell")
        pid = self.manager("GetConnectionUnixProcessID", "(s)", self.owner)
        self.identity = [self.owner, pid]

    def call(self, who, path, interface, method, signature, *args):
        value = self.GLib.Variant(signature, args) if signature else None
        try:
            # GNOME starts its extension-management proxy only when requested.
            flags = (self.Gio.DBusCallFlags.NONE if who == "org.gnome.Shell.Extensions"
                     else self.Gio.DBusCallFlags.NO_AUTO_START)
            reply = self.bus.call_sync(who, path, interface, method, value, None, flags, 3000, None)
        except self.GLib.Error as exc:
            raise Failure(f"Desktop did not accept {method}") from exc
        fields = reply.unpack()
        return fields[0] if fields else None

    def manager(self, method, signature, *args):
        return self.call("org.freedesktop.DBus", "/org/freedesktop/DBus", "org.freedesktop.DBus",
                         method, signature, *args)

    def extension(self, enable):
        if not self.kde:
            accepted = self.call("org.gnome.Shell.Extensions", "/org/gnome/Shell/Extensions",
                                 "org.gnome.Shell.Extensions", "EnableExtension" if enable else "DisableExtension",
                                 "(s)", UUID)
            check(not enable or accepted,
                  "GNOME needs to discover the extension. Log out, sign in and run rdpctl dynamic yes again.")

    def kwin(self, method, signature, *args):
        return self.call(self.owner, "/Scripting", "org.kde.kwin.Scripting", method, signature, *args)

    def exchange(self, request):
        Gio, GLib = self.Gio, self.GLib
        # The scripts fetch one request and reply once. Only the compositor's unique
        # owner may collect it, even if another process races to reach our object.
        script = "console-rdp-dynamic"
        xml = f"""<node><interface name="{BUS}">
        <method name="Begin"><arg direction="out" type="s"/></method>
        <method name="Finish"><arg direction="in" type="s"/></method></interface></node>"""
        info = Gio.DBusNodeInfo.new_for_xml(xml)
        result = []
        loop = GLib.MainLoop()
        started = False

        def handle(bus, sender, path, interface, method, params, invocation):
            nonlocal started
            if sender != self.owner:
                invocation.return_dbus_error(f"{BUS}.Denied", "Wrong caller")
            elif method == "Begin" and not started:
                started = True
                payload = json.dumps(request, separators=(",", ":"), allow_nan=False)
                invocation.return_value(GLib.Variant("(s)", (payload,)))
            elif method == "Finish" and started and not result:
                result.append(params.unpack()[0])
                invocation.return_value(None)
                loop.quit()
            else:
                invocation.return_dbus_error(f"{BUS}.Invalid", "Unexpected request")

        # New GLib bindings own the method closure for the registration lifetime.
        register = getattr(self.bus, "register_object_with_closures2", None) or self.bus.register_object
        obj = register(OBJECT, info.interfaces[0], handle, None, None)
        owned = loaded = False
        cookie = Path(os.environ["XDG_RUNTIME_DIR"]) / "console-rdp-windows/request"
        if not self.kde:
            nonce = secrets.token_hex(24)
            request["nonce"] = nonce
            save(cookie, {"nonce": nonce, "owner": self.bus.get_unique_name()})
        try:
            if self.kde and self.kwin("isScriptLoaded", "(s)", script):
                check(self.kwin("unloadScript", "(s)", script), "Cannot unload stale KWin adapter")
            owned = self.manager("RequestName", "(su)", BUS, 4) == 1
            check(owned, "Another desktop operation is in progress")
            if self.kde:
                script_id = self.kwin("loadScript", "(ss)", str(HERE / "kwin.js"), script)
                check(script_id >= 0, "Cannot load KWin adapter")
                loaded = True
                self.call(self.owner, f"/Scripting/Script{script_id}", "org.kde.kwin.Script", "run", None)
            # Keep the timeout source alive until cleanup, including on timeout.
            timer = GLib.timeout_add(1600, lambda: (loop.quit(), True)[1])
            try:
                loop.run()
            finally:
                GLib.source_remove(timer)
            if not result and not self.kde and request.get("restore"):
                # GNOME intentionally suspends user extensions at lock. Keep
                # the journal until the service can recover after local unlock.
                locked = self.call("org.gnome.ScreenSaver", "/org/gnome/ScreenSaver",
                                   "org.gnome.ScreenSaver", "GetActive", None)
                check(not locked, "GNOME is locked. Unlock locally to finish restoring the desktop.")
            check(result, "KWin script did not respond" if self.kde else
                  "GNOME extension unavailable. Log out, sign in and run rdpctl dynamic yes again.")
            check(len(result[0]) <= LIMIT, "Too many windows to manage safely")
            reply = json.loads(result[0])
            check(reply.get("ok") is True, "Window manager refused the layout")
            return reply
        finally:
            if not self.kde:
                cookie.unlink(missing_ok=True)
            self.bus.unregister_object(obj)
            if owned:
                self.manager("ReleaseName", "(s)", BUS)
            if loaded:
                self.kwin("unloadScript", "(s)", script)

    def read(self, source, virtual="", restore=False):
        return self.exchange({"op": "read", "source": source, "virtual": virtual, "restore": restore})

    def place(self, state, restore):
        current = self.read(state["source"], state["virtual"], restore)
        if self.kde:
            # Acknowledging the KWin transaction can precede Plasma moving
            # its desktop and reserving panel space. Wait for the shell
            # before scaling any application windows into the new work area.
            before = state["original"] if restore else state.get("live", state["original"])
            shell = before.get("shell", {})
            deadline = time.monotonic() + 1.2
            while ((shell.get("desktop") and not current["shell"]["desktop"])
                   or current["shell"]["panels"] < shell.get("panels", 0)):
                if time.monotonic() >= deadline:
                    # Recover apps even if the shell restarted or was reconfigured.
                    check(restore, "Plasma did not move the desktop and panels")
                    break
                time.sleep(.035)
                current = self.read(state["source"], state["virtual"], restore)
        command = placements(state, current, restore)
        self.exchange(dict(command, op="place"))
        # Wayland clients acknowledge a configure asynchronously. Require the
        # destination monitor before allowing any frames or dropping the journal.
        expected = {w["id"] for w in command["windows"]}
        for _ in range(8):
            time.sleep(.035)
            actual = self.read(state["source"], state["virtual"], restore)
            if all(w["output"] == command["target"] for w in actual["windows"] if w["id"] in expected):
                return
        raise Failure("Some windows did not reach the requested monitor")


class Hyprland:
    """Speak only to the instance imported by this graphical login."""

    def __init__(self, runtime):
        signature = os.getenv("HYPRLAND_INSTANCE_SIGNATURE", "")
        check(re.fullmatch(r"[A-Za-z0-9_][A-Za-z0-9_.-]{0,180}", signature),
              "Hyprland instance unavailable. Run setup from your graphical desktop.")
        self.path = runtime / "hypr" / signature / ".socket.sock"
        info = self.path.lstat()
        check(stat.S_ISSOCK(info.st_mode) and info.st_uid == os.getuid(), "Invalid Hyprland socket")
        self.identity = [signature, info.st_ino]

    def request(self, command, query=False):
        with socket.socket(socket.AF_UNIX) as sock:
            sock.settimeout(1.5)
            sock.connect(str(self.path))
            sock.sendall((("j/" if query else "/") + command).encode("ascii"))
            buf = bytearray()
            while chunk := sock.recv(65536):
                buf.extend(chunk)
                check(len(buf) <= 8 * LIMIT, "Hyprland reply too large")
        if query:
            return json.loads(buf)
        check(buf.strip() == b"ok", "Hyprland refused a desktop change")

    def monitors(self):
        return {m["name"]: m for m in self.request("monitors", True)}

    @staticmethod
    def area(m):
        x, y, right, bottom = m["reserved"]
        w, h = m["width"], m["height"]
        if m["transform"] % 2:
            w, h = h, w
        return [m["x"] + x, m["y"] + y, round(w / m["scale"]) - x - right, round(h / m["scale"]) - y - bottom]

    @staticmethod
    def geometry(monitors):
        return {n: [m[k] for k in ("id", "x", "y", "width", "height", "transform", "scale", "refreshRate")]
                for n, m in monitors.items()}

    def read(self, source, virtual="", restore=False):
        monitors = self.monitors()
        src, dst = monitors[source], monitors.get(virtual)
        check(not src.get("specialWorkspace", {}).get("name"), "Close the special workspace first")
        windows = []
        focus = ""
        outputs = {m["id"]: m["name"] for m in monitors.values()}
        for w in self.request("clients", True):
            if not w["mapped"] or w["class"] == MIRROR:
                continue
            output = outputs.get(w["monitor"])
            if output not in (source, virtual):
                continue
            check(not w["pinned"], "Unpin windows on the shared monitor before dynamic access")
            # Do not persist titles, class names, process IDs or IPC addresses.
            stable = w["stableId"]
            check(re.fullmatch("[0-9a-f]+", stable), "No stable window ID")
            if w["focusHistoryID"] == 0:
                focus = stable
            windows.append({"id": stable, "output": output, "desk": w["workspace"].get("id"),
                            "float": w["floating"], "full": w["fullscreen"], "rect": w["at"] + w["size"]})
        physical = {n: m for n, m in monitors.items() if n != virtual}
        return {"area": self.area(src if restore or not dst else dst),
                "remote": self.area(dst) if dst else None, "outputs": self.geometry(physical),
                "windows": windows, "focus": focus, "workspace": src["activeWorkspace"].get("id")}

    def configure(self, state, width, height):
        name = state["virtual"]
        # This is an in-memory rule, scoped to this private, generated output.
        # Use only locally generated names and validated integer arguments.
        check(re.fullmatch(r"CRDP-[a-f0-9]{16}", name), "Invalid virtual display")
        # An explicit position makes Hyprland place *all* automatically arranged
        # physical screens to its right. Append this head to their layout instead.
        self.request(f'eval hl.monitor({{output="{name}",mode="{width}x{height}@60",position="auto-right",scale=1}})')

    def create(self, state, width, height, journal):
        name = state["virtual"]
        check(name not in self.monitors(), "Virtual output name already in use")
        self.configure(state, width, height)
        state["creating"] = [width, height]
        save(journal, state)
        self.request(f"output create headless {name}")
        self.verify_output(state, width, height, journal)

    def verify_output(self, state, width, height, journal):
        for _ in range(40):
            monitors = self.monitors()
            dst = monitors.pop(state["virtual"], None)
            if dst:
                if "head" not in state:
                    state["head"] = dst["id"]
                    save(journal, state)
                check(dst["id"] == state["head"], "The virtual output changed")
                if (dst["width"], dst["height"], dst["scale"], dst["transform"]) == (width, height, 1, 0):
                    check(self.geometry(monitors) == state["original"]["outputs"], "Physical outputs changed")
                    return
            time.sleep(.025)
        raise Failure("Hyprland could not create an exact-size desktop")

    def resize(self, state, width, height, journal):
        check(self.monitors()[state["virtual"]]["id"] == state["head"], "The virtual output changed")
        self.configure(state, width, height)
        self.verify_output(state, width, height, journal)

    def place(self, state, restore):
        source, virtual = state["source"], state["virtual"]
        monitors = self.monitors()
        dst = monitors.pop(virtual, None)
        check(self.geometry(monitors) == state["original"]["outputs"], "Physical outputs changed")
        if dst:
            check(dst["id"] == state.get("head"), "The virtual output changed")
        elif not restore:
            raise Failure("Virtual output disappeared")
        active = state["original"]["workspace"]
        check(type(active) is int and active > 0, "Use a numbered Hyprland workspace")
        # The workspace swap changes output membership and client positions.
        # Capture new floating windows before that happens on disconnect.
        current = self.read(source, virtual, True) if restore else None
        # Swap entire workspaces to preserve the tiling tree. Never float
        # tiled windows or modify any other physical monitor's settings.
        if dst:
            physical_ws = monitors[source]["activeWorkspace"].get("id")
            virtual_ws = dst["activeWorkspace"].get("id")
            if (restore and virtual_ws == active) or (not restore and physical_ws == active):
                self.request(f'dispatch hl.dsp.workspace.swap_monitors({{monitor1="{source}",monitor2="{virtual}"}})')
            elif restore and physical_ws != active:
                workspaces = self.request("workspaces", True)
                current = next((w for w in workspaces if w.get("id") == active), None)
                if current and current["monitor"] == virtual:
                    self.request(f'dispatch hl.dsp.workspace.move({{workspace="{active}",monitor="{source}"}})')
            elif not restore:
                check(virtual_ws == active, "The original workspace changed")
        if not restore:
            current = self.read(source, virtual)
        command = placements(state, current, restore)
        clients = {w["stableId"]: w for w in self.request("clients", True) if w.get("stableId")}

        def dispatch(action, w, extra=""):
            address = w["address"]
            check(re.fullmatch("0x[0-9a-f]+", address), "Invalid window address")
            self.request(f'dispatch hl.dsp.{action}({{window="address:{address}"{extra}}})')

        for saved in command["windows"]:
            w = clients.get(saved["id"])
            if not w or not saved["float"] or not w["floating"] or w["fullscreen"]:
                continue
            if saved["desk"] != active:
                continue
            x, y, width, height = saved["rect"]
            dispatch("window.resize", w, f",x={int(width)},y={int(height)},relative=false")
            dispatch("window.move", w, f",x={int(x)},y={int(y)},relative=false")
        focus = clients.get(command["focus"])
        if focus and focus["workspace"].get("id") == active:
            dispatch("focus", focus)
        if not restore:
            check(self.monitors()[virtual]["activeWorkspace"].get("id") == active, "Workspace transfer failed")
        elif dst:
            check(self.monitors()[virtual]["id"] == state["head"], "The virtual output changed")
            self.request(f"output remove {virtual}")
            for _ in range(40):
                if virtual not in self.monitors():
                    return
                time.sleep(.025)
            raise Failure("Virtual output remained active")


def run(args, runtime, directory, temporary=False):
    op, source = args.operation, check_output(args.connector)
    journal = directory / "layout.json"
    state = load(journal)
    if op in ("restore", "recover") and not state:
        return
    system = backend()
    approval_path = directory / "dynamic.approval" if temporary else APPROVAL
    approval = load(approval_path)
    valid = approval and approval.get("desktop") == system and approval.get("source") == source
    restoring = op in ("restore", "recover")
    if not restoring and op not in ("approve", "disable"):
        check(valid, "Run rdpctl dynamic yes locally to approve this display")
    if op in ("disable", "approve", "snapshot"):
        check(not state, "Finish restoring the previous layout first")
    if op == "disable":
        approval_path.unlink(missing_ok=True)
        if system == "GNOME" and valid and not temporary:
            Shell(system).extension(False)
        return
    adapter = Hyprland(runtime) if system == "HYPRLAND" else Shell(system)
    if op == "approve":
        if system == "GNOME" and temporary:
            info = adapter.call("org.gnome.Shell.Extensions", "/org/gnome/Shell/Extensions",
                                "org.gnome.Shell.Extensions", "GetExtensionInfo", "(s)", UUID)
            check(info and info.get("state") == 1, "The GNOME dynamic display extension is not active")
        if not valid:
            consent(system, source, temporary)
        if system == "GNOME" and not temporary:
            install_extension()
        if not valid:
            approval_path.parent.mkdir(mode=0o700, parents=True, exist_ok=True)
            save(approval_path, {"desktop": system, "source": source, "name": "CRDP-" + secrets.token_hex(8)})
        if system == "GNOME" and not temporary:
            adapter.extension(True)
    if op in ("approve", "probe", "snapshot"):
        scene = adapter.read(source)
        if op == "snapshot":
            virtual = approval["name"] if system == "HYPRLAND" else ""
            if virtual:
                check(virtual not in scene["outputs"], "Virtual output name in use")
                check(scene["workspace"] is not None, "Use a numbered workspace for dynamic mode")
            save(journal, {"desktop": system, "source": source, "identity": adapter.identity,
                           "virtual": virtual, "original": scene})
            if virtual:
                print(virtual)
        return
    check(state and state["source"] == source and state["desktop"] == system and state["identity"] == adapter.identity,
          "No matching layout journal for this compositor session")
    if restoring:
        if system == "HYPRLAND" and state.get("creating") and "head" not in state:
            pending = adapter.monitors().get(state["virtual"])
            if pending:
                check(valid and state["virtual"] == approval["name"] and
                      [pending["width"], pending["height"]] == state["creating"],
                      "Unrecognized pending virtual display")
                state["head"] = pending["id"]
        if state["virtual"] and ("head" in state or state.get("moving")):
            adapter.place(state, True)
        journal.unlink()
        return
    dims = args.values
    if op == "apply":
        virtual = check_output(dims[0])
        check(virtual != source and state["virtual"] in ("", virtual), "Wrong virtual output")
        dims = dims[1:]
    width, height = map(int, dims)
    check(200 <= width <= 8192 and 200 <= height <= 8192 and width * height <= 16777216,
          "Unsupported desktop size")
    if op == "apply":
        state["virtual"] = virtual
        state["moving"] = True
        save(journal, state)
        adapter.place(state, False)
    elif op == "create":
        check(system == "HYPRLAND", "Only Hyprland creates its own output")
        adapter.create(state, width, height, journal)
    else:
        # Record the live work area immediately before compositor reflow.
        # Preserve edits and new windows across rotations, keeping the original
        # snapshot immutable for disconnect and crash recovery.
        check(state.get("moving") and state["virtual"], "No active layout to resize")
        live = adapter.read(source, state["virtual"])
        check(live["remote"], "The virtual output disappeared")
        state["live"] = {"area": live["remote"], "focus": live["focus"],
                         "windows": [w for w in live["windows"] if w["output"] == state["virtual"]]}
        if system == "KDE":
            state["live"]["shell"] = live["shell"]
        save(journal, state)
        if system == "HYPRLAND":
            adapter.resize(state, width, height, journal)


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("operation", choices=("approve", "disable", "probe", "snapshot", "create", "resize",
                                              "apply", "restore", "recover"))
    parser.add_argument("connector")
    parser.add_argument("values", nargs="*")
    args = parser.parse_args()
    check(len(args.values) == {"apply": 3, "create": 2, "resize": 2}.get(args.operation, 0), "Invalid arguments")
    os.umask(0o077)
    runtime = Path(os.environ["XDG_RUNTIME_DIR"])
    check(runtime.is_absolute(), "Invalid runtime directory")
    private(runtime)
    directory = runtime / "console-rdp-windows"
    directory.mkdir(mode=0o700, exist_ok=True)
    private(directory)
    # The web launcher isolates Shadow sockets, approvals and journals. The
    # compositor still expects its GNOME nonce and Hyprland IPC in the login
    # runtime directory, whose layout lock the launcher owns throughout.
    desktop = os.getenv("FREERDP_SHADOW_WEB_DESKTOP_RUNTIME")
    if desktop:
        check(runtime.parent == Path(desktop) and runtime.name.startswith("crdp-web-"),
              "Invalid temporary desktop runtime")
        runtime = Path(desktop)
        private(runtime)
        os.environ["XDG_RUNTIME_DIR"] = desktop
    with os.fdopen(
            os.open(directory / "lock", os.O_CREAT | os.O_NOFOLLOW | os.O_RDWR, 0o600), "r+b") as lock:
        fcntl.flock(lock, fcntl.LOCK_EX | fcntl.LOCK_NB)
        run(args, runtime, directory, bool(desktop))


if __name__ == "__main__":
    try:
        main()
    except Failure as exc:
        sys.exit(f"Console RDP dynamic desktop: {exc}")
    except (KeyError, ValueError, TypeError, OSError, subprocess.SubprocessError) as exc:
        sys.exit(f"Dynamic desktop operation failed ({type(exc).__name__}). Check local approval and display state.")
