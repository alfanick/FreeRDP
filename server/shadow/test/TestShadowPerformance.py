#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise graphics, live controls and TCP or UDP using two isolated Xvfb servers.

Requires TestShadowMotion.py dependencies, xauth, Xvfb, ip, ss, Linux user
and network namespaces, and a shared build of Shadow, winpr-hash and xfreerdp.
The blocked UDP scenario also needs nft in the disposable network namespace.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
from TestShadowMicrophone import await_ready, run, stop


def check(build, work, stack, args):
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
    ip = "100.102.55.29"
    run("ip", "link", "set", "lo", "name", "tailscale0")
    run("ip", "link", "set", "tailscale0", "up")
    run("ip", "address", "add", f"{ip}/32", "dev", "tailscale0")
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
        xserver = start("Xvfb", display, "-screen", "0", f"3840x{2160 if depth == 30 else 2756}x{depth}",
                        "-extension", "GLX", "-nolisten", "tcp", "-auth", os.environ["XAUTHORITY"])
        await_ready(xserver, lambda: Path(f"/tmp/.X11-unix/X{number}").is_socket())
        displays.append(display)


    if args.delay or args.rate:
        netem = ["tc", "qdisc", "add", "dev", "tailscale0", "root", "netem"]
        if args.delay:
            netem.extend(["delay", f"{args.delay}ms"])
        if args.rate:
            netem.extend(["rate", f"{args.rate}mbit"])
        run(*netem)
    udp = args.transport != "tcp"
    if args.transport == "blocked":
        run("nft", "add", "table", "inet", "test")
        run("nft", "add chain inet test input { type filter hook input priority 0; }")
        run("nft", "add rule inet test input udp dport 39382 drop")
    env = dict(os.environ, DISPLAY=displays[0], FREERDP_SHADOW_ADAPTIVE="1",
               FREERDP_SHADOW_CONTROL="1", FREERDP_SHADOW_KBPS=str(args.kbps),
               FREERDP_SHADOW_ASPECT="2752x1976", FREERDP_SHADOW_UDP=str(int(udp)),
               FREERDP_SHADOW_HWACCEL="auto" if args.vaapi else "0",
               FREERDP_SHADOW_AVC444=str(int(args.codec == "444")))
    shadow = start(build / "server/shadow/cli/freerdp-shadow-cli", f"/bind-address:{ip}",
                   "/port:39382", "/monitors:0", "/sec:nla", f"/sam-file:{sam}",
                   "+auth", "+may-view", "+may-interact", "/max-connections:1", env=env)
    await_ready(shadow, lambda: b":39382" in run("ss", "-lnt"))
    gfx = {"progressive": "AVC420:off,AVC444:off,progressive:on",
           "420": "AVC420:on,AVC444:off,progressive:on",
           "444": "AVC420:on,AVC444:on,progressive:on"}[args.codec]
    client = start(build / "client/X11/xfreerdp", f"/v:{ip}:39382", "/u:tester", "/d:",
                   "/from-stdin", "/cert:ignore", "/sec:nla", "/size:3840x2160", "-clipboard",
                   f"/gfx:{gfx}", "/multitransport:udp", stdin=subprocess.PIPE,
                   env=dict(os.environ, DISPLAY=displays[1]))
    with client.stdin:
        client.stdin.write((password + "\n").encode())
    endpoint = work / "freerdp-shadow-control.sock"
    await_ready(client, endpoint.is_socket)
    if endpoint.stat().st_mode & 0o777 != 0o600:
        raise RuntimeError("insecure control socket")
    ctl = Path(__file__).resolve().parents[1] / "tools" / "rdpctl"

    def control(*cmd):
        return json.loads(run(sys.executable, ctl, "--json", *cmd))

    await_ready(client, lambda: control()["frames"] > 0, "receive graphics")
    if args.transport == "udp":
        await_ready(client, lambda: control()["udp_ready"], "establish a UDP tunnel")
    if args.transport == "blocked":
        time.sleep(4)
    initial = control()
    print("Negotiated", initial["codec"], initial["transport"], "hardware", initial["hardware"], flush=True)
    if args.vaapi and not initial["hardware"]:
        raise RuntimeError("expected hardware encoder")
    if not initial["codec"].startswith({"progressive": "Progressive", "420": "AVC420",
                                       "444": "AVC444"}[args.codec]):
        raise RuntimeError(f"unexpected negotiated codec {initial['codec']}")
    if (control("quality", "responsive")["quality"] != "responsive" or
            control("fps", "25")["target_fps"] != 25 or
            control("bandwidth", "8000")["limit_kbps"] != 8000 or
            control("reset")["limit_kbps"] != args.kbps):
        raise RuntimeError("live settings did not apply")
    for command in (["fps", "0"], ["bandwidth", "100001"]):
        rc = subprocess.call([sys.executable, ctl, *command], stderr=subprocess.DEVNULL)
        if rc == 0:
            raise RuntimeError("invalid control command accepted")
    subprocess.run([sys.executable, Path(__file__).with_name("TestShadowMotion.py"),
                    *displays, "--top", "298", "--port", "39382", "--interface", "tailscale0",
                    "--seconds", str(args.seconds)], timeout=45+args.seconds*3, check=True)
    active = control()
    time.sleep(1)
    for _ in range(150):
        final = control()
        if not final["pending_tiles"] and not final["pending_frames"]:
            break
        time.sleep(0.1)
    else:
        raise RuntimeError("idle frame queue did not drain")
    if final["frames"] <= initial["frames"] or not final["moves"]:
        raise RuntimeError("missing motion or move commands")
    if args.transport == "udp":
        if final["transport"] != "UDP" or final["udp_gfx"] <= initial["udp_gfx"]:
            raise RuntimeError("no graphics traffic on UDP")
    elif final["transport"] != "TCP" or final["udp_gfx"]:
        raise RuntimeError("TCP fallback failed")
    if active["pending_tiles"] and final["refined"] <= active["refined"]:
        raise RuntimeError("missing idle refinements")
    print("PASS", args.transport, initial["codec"], json.dumps(final), flush=True)
    stop(client)
    await_ready(shadow, lambda: not endpoint.exists(), "remove control socket")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--transport", choices=("tcp", "udp", "blocked"), default="tcp")
    parser.add_argument("--codec", choices=("progressive", "420", "444"), default="progressive")
    parser.add_argument("--vaapi", action="store_true")
    parser.add_argument("--delay", type=int, default=0, help="one-way netem delay in milliseconds")
    parser.add_argument("--rate", type=int, default=0, help="isolated interface rate in Mbps")
    parser.add_argument("--kbps", type=int, default=26000)
    parser.add_argument("--seconds", type=int, default=6)
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    args = parser.parse_args()
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, __file__, *sys.argv[1:],
                              "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("the performance test requires its own network namespace")
    with tempfile.TemporaryDirectory() as tmp, contextlib.ExitStack() as stack:
        check(args.build.resolve(), Path(tmp), stack, args)
