#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Check clipboard transfers on two private Xvfb servers over an isolated RDP connection.

Requires unprivileged Linux user/network namespaces, Xvfb, xauth, xclip, ip, ss,
Python Pillow, a C compiler, xfreerdp, freerdp-shadow-cli and winpr-hash in a
shared build with WinPR PNG enabled.
"""

import argparse
import contextlib
import io
import os
from pathlib import Path
import random
import secrets
import subprocess
import sys
import tempfile
import time

from PIL import Image

sys.dont_write_bytecode = True
from TestShadowMicrophone import await_ready, run, stop


def check(build, work, stack, mode):
    text_only = mode == "text-only"
    disabled = mode in ("disabled", "view-only", "no-client-clipboard")
    for key in tuple(os.environ):
        if key.startswith("FREERDP_SHADOW_") or key in ("DISPLAY", "WAYLAND_DISPLAY"):
            del os.environ[key]
    os.environ.update(
        HOME=str(work), XDG_RUNTIME_DIR=str(work), PIPEWIRE_RUNTIME_DIR=str(work),
        PULSE_SERVER=f"unix:{work}/unavailable", LIBGL_ALWAYS_SOFTWARE="1",
        XDG_CONFIG_HOME=str(work / "config"), XDG_CACHE_HOME=str(work / "cache"),
        XDG_STATE_HOME=str(work / "state"), XAUTHORITY=str(work / "authority"),
        DBUS_SESSION_BUS_ADDRESS=f"unix:path={work}/unavailable",
        DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={work}/unavailable",
    )
    if mode == "rich":
        src = Path(__file__).resolve().parents[3]
        lib = build / "winpr/libwinpr"
        run(os.environ.get("CC", "cc"), "-std=gnu11", f"-I{build}/include",
            f"-I{build}/winpr/include", f"-I{src}/include", f"-I{src}/winpr/include",
            src / "server/shadow/test/TestShadowClipboardFormats.c",
            src / "server/shadow/X11/x11_clipboard_formats.c", f"-L{lib}", "-lwinpr3",
            f"-Wl,-rpath,{lib}", "-o", work / "formats")
        print(run(work / "formats").decode(), end="", flush=True)
    ip = "127.0.0.1"
    run("ip", "link", "set", "lo", "up")
    password = secrets.token_hex(12)
    sam = work / "SAM"
    sam.write_bytes(run(build / "winpr/tools/hash-cli/winpr-hash",
                        "-u", "tester", "-p", password, "-f", "sam"))

    def start(*args, **kwargs):
        process = subprocess.Popen(args, **kwargs)
        stack.callback(stop, process)
        return process

    (work / "authority").touch()
    displays = []
    for depth in (30, 24):
        number = 200 + secrets.randbelow(3000)
        while Path(f"/tmp/.X11-unix/X{number}").exists():
            number = 200 + secrets.randbelow(3000)
        display = f":{number}"
        run("xauth", "add", display, ".", secrets.token_hex(16))
        xserver = start("Xvfb", display, "-screen", "0", f"1280x720x{depth}",
                        "-extension", "GLX", "-nolisten", "tcp", "-auth", os.environ["XAUTHORITY"])
        await_ready(xserver, lambda: Path(f"/tmp/.X11-unix/X{number}").is_socket())
        displays.append(display)

    server_env = dict(os.environ, DISPLAY=displays[0])
    if mode != "disabled":
        server_env["FREERDP_SHADOW_CLIPBOARD"] = "1" if text_only else "rich"
    shadow = start(build / "server/shadow/cli/freerdp-shadow-cli", f"/bind-address:{ip}",
                   "/port:39382", "/monitors:0", "/sec:nla", f"/sam-file:{sam}",
                   "+auth", "+may-view", "-may-interact" if mode == "view-only" else "+may-interact",
                   env=server_env)
    await_ready(shadow, lambda: b":39382" in run("ss", "-lnt"))
    client = start(build / "client/X11/xfreerdp", f"/v:{ip}:39382", "/u:tester", "/d:",
                   "/from-stdin", "/cert:ignore", "/sec:nla", "/size:1280x720",
                   "-clipboard" if mode == "no-client-clipboard" else "+clipboard",
                   stdin=subprocess.PIPE, env=dict(os.environ, DISPLAY=displays[1]))
    with client.stdin:
        client.stdin.write((password + "\n").encode())

    def transfer(direction, target, payload, compare, blocked=False):
        owner = start("xclip", "-in", "-quiet", "-selection", "clipboard", "-target", target,
                      stdin=subprocess.PIPE, env=dict(os.environ, DISPLAY=displays[direction]),
                      stderr=subprocess.DEVNULL)
        with owner.stdin:
            owner.stdin.write(payload)
        try:
            for _ in range(15 if blocked else 50):
                time.sleep(0.1)
                if client.poll() is not None or shadow.poll() is not None:
                    raise RuntimeError("RDP connection closed during transfer")
                pasted = subprocess.run(
                    ["xclip", "-out", "-selection", "clipboard", "-target", target],
                    timeout=6, env=dict(os.environ, DISPLAY=displays[1 - direction]),
                    capture_output=True)
                if pasted.returncode or not pasted.stdout:
                    continue
                if compare(pasted.stdout):
                    if blocked:
                        raise RuntimeError(f"Unexpected transfer of {target}")
                    print(f"PASS {target} {'host -> client' if not direction else 'client -> host'}"
                          f" ({len(payload)} bytes)", flush=True)
                    return
            if not blocked:
                raise RuntimeError(f"Paste failed for {target}, direction {direction}")
            print(f"PASS filtered {target} in {mode} mode", flush=True)
        finally:
            stop(owner)

    await_ready(client, lambda: b"ESTAB" in run("ss", "-nt"))
    time.sleep(1)
    for direction in (0, 1):
        text = f"Cześć 🌍\nMünchen {direction} 你好".encode()
        transfer(direction, "UTF8_STRING", text, lambda pasted: pasted == text, blocked=disabled)
    if disabled:
        return
    transfer(0, "text/uri-list", b"file:///test-only", lambda _: True, blocked=True)
    for direction in (0, 1):
        fragment = f"<b>Bold {direction}</b> 🌍".encode()
        transfer(direction, "text/html", fragment, lambda pasted: fragment in pasted,
                 blocked=text_only)
    if text_only:
        return
    for direction in (0, 1):
        # Larger than both the bridge's direct chunk and a typical X11 request.
        geometry = (451, 339)
        raw = random.Random(direction).randbytes(geometry[0] * geometry[1] * 3)
        output = io.BytesIO()
        Image.frombytes("RGB", geometry, raw).save(output, "PNG")

        def pixels(pasted):
            with Image.open(io.BytesIO(pasted)) as result:
                return result.size == geometry and result.convert("RGB").tobytes() == raw

        transfer(direction, "image/png", output.getvalue(), pixels)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    modes = parser.add_mutually_exclusive_group()
    for mode in ("text-only", "disabled", "view-only", "no-client-clipboard"):
        modes.add_argument("--" + mode, action="store_const", dest="mode", const=mode)
    parser.set_defaults(mode="rich")
    args = parser.parse_args()
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, __file__, *sys.argv[1:],
                             "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("The clipboard test requires its own network namespace")
    with tempfile.TemporaryDirectory() as tmp, contextlib.ExitStack() as stack:
        check(args.build.resolve(), Path(tmp), stack, args.mode)
