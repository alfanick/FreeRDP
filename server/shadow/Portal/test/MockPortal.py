# SPDX-License-Identifier: Apache-2.0
"""Exercise the real sd-bus code in a private bus and a disposable Wayland runtime."""

import os
import signal
import subprocess
import threading
import time
import traceback
import uuid
from pathlib import Path

from gi.repository import Gio, GLib

DESKTOP = "/org/freedesktop/portal/desktop"
PORTAL = "org.freedesktop.portal."
KDE = "org.freedesktop.ScreenSaver"
GNOME = "org.gnome.ScreenSaver"
V = GLib.Variant


def export(path, interface, methods, props=()):
    xml = f'<node><interface name="{interface}">'
    for member, (inputs, outputs) in methods.items():
        xml += f'<method name="{member}">'
        for direction, args in (("in", inputs), ("out", outputs)):
            xml += "".join(
                f'<arg type="{arg}" direction="{direction}"/>' for arg in args
            )
        xml += "</method>"
    xml += "".join(
        f'<property name="{name}" type="u" access="read"/>' for name in props
    )
    info = Gio.DBusNodeInfo.new_for_xml(xml + "</interface></node>").interfaces[0]
    register = getattr(bus, "register_object_with_closures2", bus.register_object)
    register(path, info, handle, lambda *args: V("u", 7), None)


def register_interfaces():
    for name in [KDE, GNOME, PORTAL + "Desktop"]:
        reply = bus.call_sync(
            "org.freedesktop.DBus",
            "/org/freedesktop/DBus",
            "org.freedesktop.DBus",
            "RequestName",
            V("(su)", (name, 0)),
            None,
            Gio.DBusCallFlags.NONE,
            2000,
        )
        assert reply.unpack() == (1,)
    for path, iface in [("/ScreenSaver", KDE), ("/org/gnome/ScreenSaver", GNOME)]:
        export(path, iface, {"GetActive": ([], "b")})

    session = ["o", "a{sv}"]
    export(DESKTOP, "org.example.MockPortal", {"Transition": ("so", "")})
    export(
        DESKTOP,
        "org.freedesktop.host.portal.Registry",
        {"Register": (["s", "a{sv}"], "")},
    )
    export(
        DESKTOP,
        PORTAL + "RemoteDesktop",
        {
            "CreateSession": (["a{sv}"], "o"),
            "SelectDevices": (session, "o"),
            "Start": (["o", "s", "a{sv}"], "o"),
            "ConnectToEIS": (session, "h"),
        },
        ["AvailableDeviceTypes"],
    )
    export(
        DESKTOP,
        PORTAL + "ScreenCast",
        {
            "CreateSession": (["a{sv}"], "o"),
            "Start": (["o", "s", "a{sv}"], "o"),
            "SelectSources": (session, "o"),
            "OpenPipeWireRemote": (session, "h"),
        },
        ["AvailableCursorModes"],
    )
    export(DESKTOP, PORTAL + "Clipboard", {"RequestClipboard": (session, "")})


def transition(sender, event, path):
    global locked
    if event == "revoke":
        # GNOME may close the session before the screen saver emits any signal.
        locked = case in ("gnome_suspend", "gnome_temporary", "gnome_query_error")
        if case == "gnome_revoke":
            # A stale signal must never substitute for a fresh GetActive.
            bus.emit_signal(
                None,
                "/org/gnome/ScreenSaver",
                GNOME,
                "ActiveChanged",
                V("(b)", (True,)),
            )
        bus.emit_signal(sender, path, PORTAL + "Session", "Closed", V("(a{sv})", ({},)))
    elif event == "virtual":
        display.send_signal(signal.SIGRTMIN + 1)
    elif event == "unplug":
        display.send_signal(signal.SIGUSR1)
    elif event == "hypr_lock":
        locked = True
        display.send_signal(signal.SIGUSR2)
    elif event == "hypr_lost":
        display.send_signal(signal.SIGRTMIN)
    else:
        locked = event == "lock"
        # Use the alternative signal path to the one used by GetActive.
        bus.emit_signal(
            None,
            "/org/freedesktop/ScreenSaver",
            KDE,
            "ActiveChanged",
            V("(b)", (event == "lock",)),
        )


def local_unlock():
    global locked
    locked = False
    if case == "hypr_resume":
        display.send_signal(signal.SIGUSR2)
        return GLib.SOURCE_REMOVE
    bus.emit_signal(
        None, "/org/gnome/ScreenSaver", GNOME, "ActiveChanged", V("(b)", (False,))
    )
    return GLib.SOURCE_REMOVE


def start(gnome, virtual):
    native = case.startswith("hypr")
    # Reverse the portal's output order to detect index-based selection.
    nodes = [(68, 2560)] if gnome or native else [(68, 2560), (57, 0)]
    if case == "single" or virtual:
        nodes = [(57, 0)]
    streams = []
    for node, pos in nodes:
        properties = {
            "position": V("(ii)", (2560 if case == "ambiguous" else pos, 0)),
            "size": V("(ii)", (2560, 1440)),
            "source_type": V("u", 1),
            "pipewire-serial": V("t", 12345678901 + node),
            "unknown": V("s", "ignored"),
        }
        if virtual:
            properties["source_type"] = V("u", 4)
            properties["size"] = V("(ii)", (1920, 1080))
            properties["mapping_id"] = V("s", "Virtual-3")
        if gnome and case != "gnome_legacy":
            properties["mapping_id"] = V("s", "mapped")
        if native:
            # XDPH 1.5 sends physical size and (0,0), even on DP-2.
            properties["position"] = V("(ii)", (0, 0))
            properties["size"] = V("(ii)", (3840, 2160))
            if case != "hypr_unnamed":
                properties["mapping_id"] = V("s", "DP-1" if case == "hypr_wrong" else "DP-2")
        streams.append((node, properties))
    # Cover xdg-desktop-portal 1.22 tokens as well as earlier UUIDs.
    token = "Z_" + uuid.uuid4().hex[:20] if case == "kde" else str(uuid.uuid4())
    if case not in (
        "revoke",
        "gnome_wrong",
        "ambiguous",
        "legacy_registry",
        "gnome_temporary",
        "gnome_revoke",
        "gnome_query_error",
        "hypr_wrong",
        "hypr_unnamed",
        "hypr_revoke",
        "hypr_lost",
    ):
        tokens["virtual" if virtual else "hypr" if native else gnome] = token
    result = {
        "devices": V("u", 7),
        "streams": V("a(ua{sv})", streams),
        "clipboard_enabled": V("b", True),
        "restore_token": V("s", token),
    }
    if case == "gnome_temporary":
        del result["restore_token"]
    if native:
        del result["devices"], result["clipboard_enabled"]
    return result


def handle(conn, sender, _, iface, method, args, invocation):
    try:
        values = args.unpack()
        gnome = case.startswith("gnome")
        native = case.startswith("hypr")
        if method == "Register":
            assert values[0] == "io.github.alfanick.ConsoleRDP"
            registered.add(sender)
            if case == "dynamic" and not physical:
                physical.append(sender)
            if case == "hypr_resume":
                assert locked
                GLib.timeout_add(80, local_unlock)
            if case == "legacy_registry":
                return invocation.return_dbus_error(
                    "org.freedesktop.DBus.Error.UnknownMethod", "No registry"
                )
            if case == "invalid_identity":
                return invocation.return_dbus_error(
                    "org.freedesktop.DBus.Error.AccessDenied", "Rejected identity"
                )
            return invocation.return_value(V("()", ()))
        assert sender in registered
        if native and method != "Transition":
            assert iface == PORTAL + "ScreenCast"
        if method == "GetActive":
            assert iface == (GNOME if gnome else KDE)
            if case == "gnome_query_error" and locked:
                return invocation.return_dbus_error(
                    "org.example.Error", "Unavailable lock status"
                )
            if case == "gnome_resumed" and locked and sender not in waiting:
                waiting.add(sender)
                GLib.timeout_add(80, local_unlock)
            return invocation.return_value(V("(b)", (locked,)))
        if method == "Transition":
            transition(sender, *values)
            return invocation.return_value(V("()", ()))
        assert not locked, f"{method} requested under lock"
        if method == "RequestClipboard":
            assert case != "no_clipboard"
            return invocation.return_value(V("()", ()))
        if method in ("OpenPipeWireRemote", "ConnectToEIS"):
            assert method != "ConnectToEIS" or case != "gnome_legacy"
            fds = Gio.UnixFDList.new()
            with open(os.devnull, "rb") as file:
                handle_id = fds.append(file.fileno())
            return invocation.return_value_with_unix_fd_list(
                V("(h)", (handle_id,)), fds
            )

        opts = values[-1]
        client = sender[1:].replace(".", "_")
        path = f"{DESKTOP}/request/{client}/{opts['handle_token']}"
        code, result = 0, {}
        if method == "CreateSession":
            session = f"{DESKTOP}/session/{client}/{opts['session_handle_token']}"
            result = {"session_handle": V("s", session)}
        elif method == "SelectDevices":
            if case == "dynamic" and sender != physical[0]:
                virtual_senders.add(sender)
                assert opts["types"] in (3, 7)  # Old libei disables multi-output touch
            else:
                assert opts["types"] == 7
            previous = tokens.pop("virtual" if sender in virtual_senders else gnome, None)
            if case == "legacy_registry":
                assert (
                    previous
                    and "restore_token" not in opts
                    and "persist_mode" not in opts
                )
            else:
                assert (
                    opts.get("restore_token") == previous and opts["persist_mode"] == 2
                )
        elif method == "SelectSources":
            virtual = sender in virtual_senders
            assert (
                opts["multiple"] != (gnome or native or virtual)
                and opts["cursor_mode"] == (2 if native or virtual or case == "gnome_resumed" else 4)
                and opts["types"] == (4 if virtual else 1)
            )
            if native:
                assert opts.get("restore_token") == tokens.pop("hypr", None)
                assert opts["persist_mode"] == 2
            else:
                assert "restore_token" not in opts and "persist_mode" not in opts
        elif method == "Start":
            if case in ("denied", "hypr_denied"):
                code = 1
            elif case != "cancel":
                result = start(gnome, sender in virtual_senders)
        # A restored session may race the method reply. Deliberately signal first.
        if method != "Start" or case != "cancel":
            conn.emit_signal(
                sender,
                path,
                PORTAL + "Request",
                "Response",
                V("(ua{sv})", (code, result)),
            )
        invocation.return_value(V("(o)", (path,)))
    except Exception:
        errors.append(traceback.format_exc())
        invocation.return_dbus_error("org.example.Error", "Mock error")


def run(mode, monitor="DP-2"):
    global case
    case = mode
    proc = subprocess.run(
        ["./TestPortalSession", mode, monitor],
        capture_output=True,
        text=True,
        timeout=10,
    )
    assert not errors, errors
    assert proc.returncode == 0, (mode, proc.stdout, proc.stderr)
    assert not any(token in proc.stdout + proc.stderr for token in tokens.values())
    return proc.stdout


def test():
    for _ in range(300):
        if Path("wayland-mock0").is_socket():
            break
        time.sleep(0.01)
    assert run("list") == "DP-1\t2560x1440\nDP-2\t2560x1440\n"
    run("unavailable", "auto")
    run("unavailable", "HDMI-1")
    kde = Path("kde.token")
    kde.symlink_to("missing")
    run("unavailable")
    assert kde.is_symlink()
    kde.unlink()
    for malformed in ("X" * 21 + "/", "X" * 21, "X" * 22 + "\0" * 14):
        kde.write_text(malformed)
        kde.chmod(0o600)
        run("unavailable")
        kde.unlink()
    run("kde")
    assert kde.stat().st_mode & 0o777 == 0o600
    old = kde.read_text()
    assert len(old) == 22
    run("kde")
    assert old != kde.read_text()
    run("invalid_identity")
    run("legacy_registry")
    assert not kde.exists()
    run("no_clipboard")
    run("lock")
    run("revoke")
    assert not kde.exists()
    run("ambiguous")
    run("denied")
    run("cancel")
    run("gnome")
    run("gnome_legacy")
    run("gnome_wrong", "DP-1")
    gnome = Path("gnome.token")
    assert not gnome.exists()
    run("gnome_suspend")
    assert locked
    saved = gnome.read_text()
    run("gnome_cancel")
    assert locked and gnome.read_text() == saved
    run("gnome_resumed")
    assert not locked and waiting and gnome.read_text() != saved
    run("gnome_revoke")
    assert not gnome.exists()
    run("gnome_query_error")
    assert not gnome.exists()
    local_unlock()
    run("gnome_temporary")
    assert not gnome.exists()
    local_unlock()
    hypr = Path("hyprland.token")
    run("hypr_no_input")
    run("hypr_denied")
    run("hypr_wrong")
    run("hypr_unnamed")
    assert not hypr.exists()
    run("hypr")
    assert Path("native.log").read_text().splitlines() == [
        "map", "shift 1", "mods 1", "a 1", "a 0", "shift 0", "mods 0",
        "move", "btn 1", "wheel", "btn 0", "paste",
    ]
    assert hypr.stat().st_mode & 0o777 == 0o600
    run("hypr_no_clipboard")
    run("hypr_lock")
    saved = hypr.read_text()
    run("hypr_resume")
    assert not locked and hypr.read_text() != saved
    run("hypr_revoke")
    assert not hypr.exists()
    run("hypr_lost")
    run("hypr_no_lock")
    print("PASS Hyprland ScreenCast, control consent, virtual devices, text clipboard and lock")
    run("dynamic")
    assert Path("virtual/kde.token").read_text() == tokens["virtual"]
    assert kde.read_text() == tokens[False]
    print("PASS dynamic output grant isolation, exact geometry and retirement")
    run("unplug")
    assert run("list") == "DP-1\t2560x1440\n"
    run("single", "auto")
    print("PASS Wayland portal session, monitor selection, lock and authorization")


if __name__ == "__main__":
    assert os.environ["WAYLAND_DISPLAY"] == "wayland-mock0" and Path.cwd() == Path(
        os.environ["XDG_RUNTIME_DIR"]
    )
    case, registered, tokens, errors = "", set(), {}, []
    waiting, locked = set(), False
    physical, virtual_senders = [], set()
    bus = Gio.bus_get_sync(Gio.BusType.SESSION, None)
    register_interfaces()
    loop = GLib.MainLoop()
    thread = threading.Thread(target=loop.run, daemon=True)
    thread.start()
    with subprocess.Popen(["./MockDisplay"]) as display:
        try:
            test()
        finally:
            display.terminate()
            loop.quit()
            thread.join(2)
