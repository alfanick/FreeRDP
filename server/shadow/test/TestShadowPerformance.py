#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise graphics, live controls and TCP or UDP using two isolated Xvfb servers.

Requires TestShadowMotion.py dependencies, xauth, Xvfb, ip, ss, Linux user
and network namespaces, and a shared build of Shadow, winpr-hash and xfreerdp.
The blocked UDP scenario also needs nft in the disposable network namespace.
--drives ro/rw tests FUSE redirection using a private mount namespace and
a temporary sparse-file fixture. It requires /dev/fuse and fusermount3.
--telemetry checks the private publisher across idle, active and reconnected
sessions, including the selected transport. No HTTP service is started.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import secrets
import socket
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
from TestShadowDrives import prepare, verify
from TestShadowCommon import await_ready, run, stop, xvfb


def drives_released(shadow, mount):
    # An unmounted directory alone doesn't prove that the connection's
    # fusermount3 has exited. Check only this test server's children.
    if mount.is_symlink() or any(mount.parent.glob("rdp-drives-??????")):
        return False
    for children in Path(f"/proc/{shadow.pid}/task").glob("*/children"):
        try:
            pids = children.read_text().split()
        except FileNotFoundError:
            continue
        for pid in pids:
            try:
                if Path(f"/proc/{pid}/comm").read_text().strip() == "fusermount3":
                    return False
            except FileNotFoundError:
                continue
    return True


def snapshot(receiver, sessions, active, minimum_frames=0):
    """Drain any earlier heartbeats and wait for the selected state."""
    deadline = time.monotonic() + 12
    sample = None
    while time.monotonic() < deadline:
        try:
            sample = json.loads(receiver.recv(16384))
        except socket.timeout:
            continue
        if (sample["v"] != 1 or not 0 < sample["sample_ms"] <= time.monotonic_ns() // 1000000
                or sample["sessions"] - sample["disconnects"] != sample["active"]
                or "gfx_offers" in sample or "input_pointer" not in sample["devices"]):
            raise RuntimeError(f"unexpected telemetry schema {sample}")
        for name in ("ack", "encode"):
            hist = sample[name + "_hist"]
            if len(hist) != 14 or sorted(hist) != hist or sample[name + "_sum_ms"] < 0:
                raise RuntimeError(f"invalid {name} histogram {sample}")
        if sample["encode_hist"][-1] != sample["frames"]:
            raise RuntimeError(f"missing frame timings {sample}")
        if not sample["active"] and (sample["session_ms"] or "codec" in sample):
            raise RuntimeError(f"stale session info {sample}")
        if (sample["sessions"] == sessions and sample["active"] == active
                and sample["frames"] >= minimum_frames):
            return sample
    raise TimeoutError(f"missing telemetry sessions={sessions} active={active}, latest {sample}")


def check_totals(before, after):
    for key in ("frames", "tcp_sent", "tcp_received", "udp_sent", "udp_received",
                "udp_gfx", "udp_offers", "udp_ready_total", "udp_fallbacks", "retransmits",
                "ack_sum_ms", "encode_sum_ms"):
        if after[key] < before[key]:
            raise RuntimeError(f"decreasing {key} over disconnect/reconnect")
    for key in ("scheduler_cpu_us", "scheduler_graphics_us", "scheduler_peer_runnable_us",
                "scheduler_worker_jobs", "scheduler_worker_queue_us"):
        if key in before and after.get(key, -1) < before[key]:
            raise RuntimeError(f"lost scheduler counter {key} over disconnect/reconnect")
    for key in ("ack_hist", "encode_hist"):
        if any(b < a for a, b in zip(before[key], after[key])):
            raise RuntimeError(f"decreasing {key} over disconnect/reconnect")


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
    interface, ip = {
        "lan": ("rdptest0", "192.0.2.29"),
        "vpn": ("tailscale0", "100.102.55.29"),
        "ipv6": ("rdptest0", "[::1]"),
    }[args.network]
    run("ip", "link", "set", "lo", "name", interface)
    run("ip", "link", "set", interface, "up")
    if args.network != "ipv6":
        run("ip", "address", "add", f"{ip}/32", "dev", interface)
    password = secrets.token_hex(12)
    sam = work / "SAM"
    sam.write_bytes(run(build / "winpr/tools/hash-cli/winpr-hash",
                        "-u", "tester", "-p", password, "-f", "sam"))

    def start(*args, **kwargs):
        process = subprocess.Popen(args, **kwargs)
        stack.callback(stop, process)
        return process

    displays = [xvfb(start, f"3840x{height}x{depth}")[0]
                for depth, height in ((args.depth, 2160), (24, 2756))]

    if args.delay or args.rate:
        netem = ["tc", "qdisc", "add", "dev", interface, "root", "netem"]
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
    video = args.codec in ("av1", "hevc", "auto")
    mode = args.prefer or (args.codec if video else "off")
    env = dict(os.environ, DISPLAY=displays[0], FREERDP_SHADOW_ADAPTIVE="1",
               FREERDP_SHADOW_EXPERIMENTAL_CODEC=mode,
               FREERDP_SHADOW_PREDICTIVE_FILE=str(work / ".config/console-rdp/predictive.conf"),
               FREERDP_SHADOW_CONTROL="1", FREERDP_SHADOW_KBPS=str(args.kbps),
               FREERDP_SHADOW_ASPECT="2752x1976", FREERDP_SHADOW_UDP=str(int(udp)),
               FREERDP_SHADOW_HWACCEL="auto" if args.vaapi else "0",
               FREERDP_SHADOW_AVC444=str(int(args.codec == "444")))
    server = [args.server or build / "server/shadow/cli/freerdp-shadow-cli", "/port:39382", "/monitors:0",
              "/sec:nla", f"/sam-file:{sam}", "+auth", "+may-view", "+may-interact",
              "/max-connections:1"]
    if args.prefer:
        # A restricted client like Windows App may decline both extensions.
        tool = Path(__file__).resolve().parents[1] / "tools" / "rdpctl"
        run(sys.executable, tool, "codec", mode)
        env["FREERDP_SHADOW_EXPERIMENTAL_CODEC"] = "off"
    if args.network == "lan":
        for addr, dev in [(None, interface), ("0.0.0.0", interface), ("[::]", interface),
                          ("[::1", interface), ("[::1]extra", interface),
                          ("[::ffff:127.0.0.1]", interface), ("192.0.2.50", interface),
                          ("239.1.2.3", interface), (ip, "missing0"), (ip, "")]:
            bind = [f"/bind-address:{addr}"] if addr else []
            trial = subprocess.run([*server, *bind], timeout=5, capture_output=True,
                                   env=dict(env, FREERDP_SHADOW_INTERFACE=dev))
            if trial.returncode <= 0:
                raise RuntimeError(f"did not cleanly reject bind {addr!r} on {dev!r}")
    drive = []
    mount = work / "rdp-drives"
    if args.drives:
        # Exercise both possible leftovers after an interrupted package
        # restart. Recovery can leave the mkdtemp directory in place.
        previous = work / "rdp-drives-old123"
        if args.drives == "rw":
            previous.mkdir(mode=0o700)
        mount.symlink_to(previous)
        fixture = work / "fixture"
        prepare(fixture)
        env.update(FREERDP_SHADOW_DRIVES="rw" if args.drives == "rw" else "1",
                   FREERDP_SHADOW_DRIVE_LINK="1")
        drive = [f"/drive:rdptest,{fixture}"]
    shadow = start(*server, f"/bind-address:{ip}", env=dict(env, FREERDP_SHADOW_INTERFACE=interface))
    await_ready(shadow, lambda: f"%{interface}".encode() in run("ss", "-lnt", "sport = :39382"))
    if args.telemetry:
        # Attach to an already-running server, just like enabling the exporter.
        path = work / "console-rdp-telemetry.sock"
        receiver = stack.enter_context(socket.socket(socket.AF_UNIX, socket.SOCK_DGRAM))
        receiver.bind(str(path))
        path.chmod(0o600)
        receiver.settimeout(0.5)
        snapshot(receiver, 0, 0)
    gfx = {"progressive": "AVC420:off,AVC444:off,progressive:on" + (",HEVC:off,AV1:off" if args.prefer else ""),
           "420": "AVC420:on,AVC444:off,progressive:on",
           "hevc": "HEVC:i420,AV1:off,AVC420:off,AVC444:off,progressive:on",
           "av1": "AV1:i420,HEVC:off,AVC420:off,AVC444:off,progressive:on",
           "auto": "AV1:i420,HEVC:i420,AVC420:on,AVC444:off,progressive:on",
           "444": "AVC420:on,AVC444:on,progressive:on"}[args.codec]
    endpoint = work / "freerdp-shadow-control.sock"

    def connect():
        client = start(build / "client/X11/xfreerdp", f"/v:{ip}:39382", "/u:tester", "/d:",
                       "/from-stdin", "/cert:ignore", "/sec:nla", "/size:3840x2160", "-clipboard",
                       f"/gfx:{gfx}", "/multitransport:udp", *drive, stdin=subprocess.PIPE,
                       env=dict(os.environ, DISPLAY=displays[1]))
        with client.stdin:
            client.stdin.write((password + "\n").encode())
        await_ready(client, endpoint.is_socket)
        return client

    client = connect()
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
    if args.drives:
        await_ready(client, lambda: mount.is_symlink() and list(mount.resolve().glob("rdptest-*")),
                    "mount the isolated drive")
        if previous.exists() or mount.readlink() == previous:
            raise RuntimeError("drive shortcut still refers to the previous session")
        verify(mount.resolve(), args.drives == "rw")
    initial = control()
    print("Negotiated", initial["codec"], initial["transport"], "hardware", initial["hardware"], flush=True)
    if args.vaapi and not initial["hardware"]:
        raise RuntimeError("expected hardware encoder")
    if not initial["codec"].startswith({"progressive": "Progressive", "420": "AVC420",
                                       "hevc": "HEVC420", "auto": "HEVC420", "av1": "AV1", "444": "AVC444"}[args.codec]):
        raise RuntimeError(f"unexpected negotiated codec {initial['codec']}")
    if args.prefer and not video:
        if initial["requested_codec"] != mode or not initial["fallback_reason"]:
            raise RuntimeError(f"missing fallback telemetry {initial}")
        run(sys.executable, ctl, "codec", "default")
        if (work / "console-rdp-codec").exists() or control()["requested_codec"] != mode:
            raise RuntimeError("codec overrides must only apply to new connections")
    if video and (initial["wire_codec_id"] != (1 if args.codec == "av1" else 16)
                  or initial["requested_codec"] != mode or initial["fallback_reason"]):
        raise RuntimeError(f"incorrect wire codec {initial}")
    if "predictive" in initial:
        pref = work / ".config/console-rdp/predictive.conf"
        for name, budget in (("off", 0), ("low", 50000), ("medium", 200000), ("high", 500000), ("auto", 0)):
            tuned = control("predictive", name)
            if args.telemetry and not args.server:
                if tuned["scheduler_enabled"] != (name != "off"):
                    raise RuntimeError("wrong CPU scheduling state in reply for " + name)
                if name == "off" and "scheduler_worker_limit" in tuned:
                    raise RuntimeError("stale worker limit with predictive disabled")
            if (tuned["predictive"] != name or tuned["budget_us"] != budget or
                    pref.stat().st_mode & 0o077 or pref.read_text().strip() != name):
                raise RuntimeError(f"predictive command failed: {tuned}")
        if args.telemetry and not args.server:
            if (control("quality", "sharp")["scheduler_enabled"] or
                    not control("predictive", "low")["scheduler_enabled"] or
                    control("predictive", "auto")["scheduler_enabled"] or
                    not control("reset")["scheduler_enabled"]):
                raise RuntimeError("wrong CPU scheduling state after a quality change")
    for limit in (500, 100001, 250000, 4294967):
        if control("bandwidth", str(limit))["limit_kbps"] != limit:
            raise RuntimeError(f"live limit {limit} did not apply")
    if (control("quality", "responsive")["quality"] != "responsive" or
            control("fps", "25")["target_fps"] != 25 or
            control("bandwidth", "8000")["limit_kbps"] != 8000 or
            control("reset")["limit_kbps"] != args.kbps):
        raise RuntimeError("live settings did not apply")
    if args.predictive:
        assert control("predictive", args.predictive)["predictive"] == args.predictive
    for command in (["fps", "0"], ["bandwidth", "499"], ["bandwidth", "4294968"], ["predictive", "turbo"]):
        rc = subprocess.call([sys.executable, ctl, *command], stderr=subprocess.DEVNULL)
        if rc == 0:
            raise RuntimeError("invalid control command accepted")
    subprocess.run([sys.executable, Path(__file__).with_name("TestShadowMotion.py"),
                    *displays, "--top", "298", "--port", "39382", "--interface", interface,
                    "--depth", str(args.depth), "--seconds", str(args.seconds)], timeout=45+args.seconds*3, check=True)
    active = control()
    time.sleep(1)
    for _ in range(150):
        final = control()
        if not final["pending_tiles"] and not final["pending_frames"]:
            break
        time.sleep(0.1)
    else:
        raise RuntimeError("idle frame queue did not drain")
    if final["frames"] <= initial["frames"] or (not video and not final["moves"]):
        raise RuntimeError("missing motion or move commands")
    if args.transport == "udp":
        if final["transport"] != "UDP" or final["udp_gfx"] <= initial["udp_gfx"]:
            raise RuntimeError("no graphics traffic on UDP")
    elif final["transport"] != "TCP" or final["udp_gfx"]:
        raise RuntimeError("TCP fallback failed")
    if active["pending_tiles"] and final["refined"] <= active["refined"]:
        raise RuntimeError("missing idle refinements")
    if args.telemetry:
        sample = snapshot(receiver, 1, 1, final["frames"])
        if (sample["transport"] != final["transport"] or sample["desktop"] != "X11"
                or sample["codec"] != final["codec"] or not sample["ack_hist"][-1]
                or not sample["tcp_sent"] or not sample["tcp_received"]
                or (sample["capture_width"], sample["capture_height"]) != (3840, 2160)):
            raise RuntimeError(f"unexpected session telemetry {sample}")
        if not args.server and args.predictive != "off":
            if (not sample.get("scheduler_enabled") or not sample.get("scheduler_cpu_us")
                    or not sample.get("scheduler_graphics_passes")
                    or sample["scheduler_pressure"] not in range(4)):
                raise RuntimeError("missing scheduler counters or invalid CPU pressure")
        if args.transport == "udp":
            if (sample["udp_state"] != "ready" or not sample["udp_ready"] or not sample["udp_gfx"]
                    or sample["udp_ready_total"] != 1 or sample["udp_offers"] != 1
                    or not sample["udp_common_flags"] or sample["udp_fallbacks"]):
                raise RuntimeError(f"unexpected UDP telemetry {sample}")
        elif args.transport == "tcp" and (sample["udp_state"] != "disabled" or
                                          sample["udp_offers"] or sample["udp_fallbacks"]):
            raise RuntimeError(f"unexpected TCP telemetry {sample}")
        if args.drives and not sample["devices"]["drive_read_bytes"]:
            raise RuntimeError("missing drive activity")
    print("PASS", args.transport, initial["codec"], json.dumps(final), flush=True)
    stop(client)
    await_ready(shadow, lambda: not endpoint.exists(), "remove control socket")
    if args.drives:
        await_ready(shadow, lambda: drives_released(shadow, mount), "release drive mount and helper")
    if args.telemetry:
        idle = snapshot(receiver, 1, 0)
        check_totals(sample, idle)
        if "scheduler_pressure" in idle or "scheduler_worker_limit" in idle:
            raise RuntimeError("stale scheduling gauges after disconnect")
        if args.transport == "blocked" and idle["udp_fallbacks"] != 1:
            raise RuntimeError(f"missing UDP fallback {idle}")
        if "predictive" in initial:
            saved = control("predictive", "low")
            assert saved == {"predictive": "low", "applied_live": False}
        client = connect()
        if args.drives:
            await_ready(client, lambda: mount.is_symlink() and mount.resolve().is_mount(),
                        "remount the isolated drive")
        second = snapshot(receiver, 2, 1, idle["frames"] + 1)
        check_totals(idle, second)
        if "predictive" in initial and control()["predictive"] != "low":
            raise RuntimeError("lost predictive preference across reconnect")
        if second["tcp_sent"] == idle["tcp_sent"]:
            raise RuntimeError("missing traffic from second session")
        stop(client)
        check_totals(second, snapshot(receiver, 2, 0))
        if args.drives:
            await_ready(shadow, lambda: drives_released(shadow, mount), "release reconnected drive")
        print("PASS telemetry", args.transport, "including reconnect", flush=True)


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--predictive", choices=("auto", "off", "low", "medium", "high"))
    parser.add_argument("--prefer", choices=("hevc", "av1", "auto"), help="Set a next-connection codec with rdpctl")
    parser.add_argument("--server", type=Path, help="Benchmark a separate installed Shadow executable")
    parser.add_argument("--transport", choices=("tcp", "udp", "blocked"), default="tcp")
    parser.add_argument("--drives", choices=("ro", "rw"))
    parser.add_argument("--telemetry", action="store_true")
    parser.add_argument("--network", choices=("lan", "vpn", "ipv6"), default="lan")
    parser.add_argument("--depth", type=int, choices=(24, 30), default=30)
    parser.add_argument("--codec", choices=("progressive", "420", "444", "hevc", "av1", "auto"), default="progressive")
    parser.add_argument("--vaapi", action="store_true")
    parser.add_argument("--delay", type=int, default=0, help="one-way netem delay in milliseconds")
    parser.add_argument("--rate", type=int, default=0, help="isolated interface rate in Mbps")
    parser.add_argument("--kbps", type=int, default=26000)
    parser.add_argument("--seconds", type=int, default=6)
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    args = parser.parse_args()
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", ["unshare", "-Urnm" if args.drives else "-Urn", sys.executable, __file__, *sys.argv[1:],
                              "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("the performance test requires its own network namespace")
    with tempfile.TemporaryDirectory() as tmp, contextlib.ExitStack() as stack:
        check(args.build.resolve(), Path(tmp), stack, args)
