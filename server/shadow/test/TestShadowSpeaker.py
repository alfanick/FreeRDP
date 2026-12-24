#!/usr/bin/env python3
"""Verify compressed RDPSND over TCP or UDP with two private null sinks.

Requires Linux user/network namespaces, ip, ss, Xvfb, xauth, PulseAudio
(including module-null-sink), pacat, parec, pactl, and the Shadow, winpr-hash
and xfreerdp binaries. Never connects to an existing display or audio daemon.
"""
import argparse
from array import array
import contextlib
import json
import math
import os
from pathlib import Path
import secrets
import select
import subprocess
import sys
import tempfile
import time

sys.dont_write_bytecode = True
from TestShadowMicrophone import await_ready, run, stop


def check(build, work, stack, args):
    for key in tuple(os.environ):
        if key.startswith(("FREERDP_SHADOW_", "PULSE_")) or key in ("DISPLAY", "WAYLAND_DISPLAY"):
            del os.environ[key]
    pulse = work / "pulse-native"
    os.environ.update(
        HOME=str(work), XDG_RUNTIME_DIR=str(work), PIPEWIRE_RUNTIME_DIR=str(work),
        XDG_CONFIG_HOME=str(work / "config"), XDG_CACHE_HOME=str(work / "cache"),
        XDG_STATE_HOME=str(work / "state"), XAUTHORITY=str(work / "authority"),
        PULSE_SERVER=f"unix:{pulse}", PULSE_RUNTIME_PATH=str(work / "pulse"),
        PULSE_STATE_PATH=str(work / "state"), PULSE_CONFIG_PATH=str(work / "config"),
        DBUS_SESSION_BUS_ADDRESS=f"unix:path={work}/unavailable",
        DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={work}/unavailable",
        LIBGL_ALWAYS_SOFTWARE="1", ALSA_CONFIG_PATH=str(work / "alsa.conf"),
    )
    # A client built with ALSA must never fall through to a hardware device.
    (work / "alsa.conf").write_text("pcm.!default { type null }\n")
    for folder in ("pulse", "state", "config", "cache"):
        (work / folder).mkdir(mode=0o700)
    ip = "127.0.0.1"
    # A network-isolated container already has loopback up and needs no
    # CAP_NET_ADMIN. Fresh user namespaces start with loopback down.
    if not run("ip", "-o", "link", "show", "up", "dev", "lo").strip():
        run("ip", "link", "set", "lo", "up")
    password = secrets.token_hex(12)
    sam = work / "SAM"
    sam.write_bytes(run(build / "winpr/tools/hash-cli/winpr-hash",
                        "-u", "tester", "-p", password, "-f", "sam"))

    def start(*cmd, **kwargs):
        process = subprocess.Popen(cmd, **kwargs)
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

    audio = start("pulseaudio", "-n", "--daemonize=no", "--disable-shm", "--use-pid-file=no",
                  "--exit-idle-time=-1", f"--load=module-native-protocol-unix socket={pulse}",
                  "--load=module-null-sink sink_name=desktop rate=48000 channels=2",
                  "--load=module-null-sink sink_name=listener rate=48000 channels=2")
    await_ready(audio, pulse.is_socket)
    run("pactl", "set-default-sink", "desktop")
    udp = args.transport == "udp"
    shadow = start(build / "server/shadow/cli/freerdp-shadow-cli",
                   f"/bind-address:{ip}", "/port:39382", "/monitors:0", "/sec:nla",
                   f"/sam-file:{sam}", "+auth", "+may-view", "+may-interact",
                   env=dict(os.environ, DISPLAY=displays[0], FREERDP_SHADOW_AUDIO="1",
                            FREERDP_SHADOW_ADAPTIVE="1", FREERDP_SHADOW_CONTROL="1",
                            FREERDP_SHADOW_UDP=str(int(udp))))
    await_ready(shadow, lambda: b":39382" in run("ss", "-lnt"))
    tag = {"opus": 0x704F, "aac": 0xA106, "pcm": 1}.get(args.codec)
    sound = "/sound" if not tag else f"/sound:sys:pulse,dev:listener,format:{hex(tag)}"
    client = start(build / "client/X11/xfreerdp", f"/v:{ip}:39382", "/u:tester", "/d:",
                   "/from-stdin", "/cert:ignore", "/sec:nla", "/size:1280x720", "-clipboard",
                   sound, "/multitransport:udp", stdin=subprocess.PIPE,
                   env=dict(os.environ, DISPLAY=displays[1], PULSE_SINK="listener"))
    with client.stdin:
        client.stdin.write((password + "\n").encode())
    await_ready(client, (work / "freerdp-shadow-control.sock").is_socket)
    ctl = Path(__file__).resolve().parents[1] / "tools" / "rdpctl"

    def stats():
        return json.loads(run(sys.executable, ctl, "--json"))

    await_ready(client, lambda: stats()["speaker_format"], "negotiate audio")
    if udp:
        await_ready(client, lambda: stats()["udp_ready"], "switch to UDP")
    initial = stats()
    if tag and initial["speaker_format"] != tag:
        raise RuntimeError(f"Client requested {args.codec}, got {initial['speaker_format']:#x}")

    # Start both monitors on silence, then time a generated 440 Hz tone.
    options = ("--raw", "--rate=48000", "--format=s16le", "--channels=1", "--latency-msec=20")
    listener = start("parec", "--device=listener.monitor", *options, stdout=subprocess.PIPE)
    tone = array("h", (int(14000 * math.sin(2 * math.pi * 440 * t / 48000)) for t in range(48000)))
    if sys.byteorder != "little":
        tone.byteswap()
    if not select.select([listener.stdout], [], [], 4)[0]:
        raise RuntimeError("Listener monitor did not start")
    source = stack.enter_context(tempfile.TemporaryFile(dir=work))
    source.write(tone.tobytes())
    source.seek(0)
    first = time.monotonic()
    player = start("pacat", "--device=desktop", *options, stdin=source)
    data = bytearray()
    latency = None
    while time.monotonic() - first < 4:
        if not select.select([listener.stdout], [], [], 0.02)[0]:
            continue
        chunk = os.read(listener.stdout.fileno(), 3840)
        if not chunk:
            break
        if latency is None:
            if max(map(abs, array("h", chunk))) < 1000:
                continue
            latency = (time.monotonic() - first) * 1000
        data += chunk
        if len(data) >= 57600:
            break
    if latency is None or len(data) < 57600:
        raise RuntimeError(f"Missing redirected tone, stats {stats()}")
    segment = array("h", data[9600:57600])
    if sys.byteorder != "little":
        segment.byteswap()
    hz = 2 * sum(a <= 0 < b for a, b in zip(segment, segment[1:]))
    if not 410 <= hz <= 470:
        raise RuntimeError(f"Expected 440 Hz, got {hz} Hz")
    stop(listener)
    if player.wait(timeout=4) != 0:
        raise RuntimeError("Unable to play the synthetic test tone")
    time.sleep(0.45)  # Let the 200 ms silence tail and counters settle.
    final = stats()
    payload = final["speaker_bytes"] - initial["speaker_bytes"]
    if payload <= 0 or (final["udp_speaker"] > initial["udp_speaker"]) != udp:
        raise RuntimeError(f"Unexpected playback route or counter: {final}")
    if final["speaker_format"] != 1 and payload > 48000:
        raise RuntimeError(f"Too much data for one second of compressed audio: {payload}")
    time.sleep(0.25)
    if stats()["speaker_bytes"] != final["speaker_bytes"]:
        raise RuntimeError("Sustained silence still sends audio")
    stop(client)
    await_ready(shadow, lambda: not run("pactl", "list", "short", "source-outputs"),
                "release the monitor on disconnect")
    print(f"PASS {args.transport} format {final['speaker_format']:#x}, {hz} Hz, "
          f"first tone {latency:.0f} ms, {payload} payload bytes, "
          f"{final['udp_speaker']} UDP channel bytes")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--codec", choices=("auto", "opus", "aac", "pcm"), default="auto")
    parser.add_argument("--transport", choices=("tcp", "udp"), default="tcp")
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    args = parser.parse_args()
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, __file__,
                             *sys.argv[1:], "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("The speaker test requires its own network namespace")
    with tempfile.TemporaryDirectory() as tmp, contextlib.ExitStack() as stack:
        check(args.build.resolve(), Path(tmp), stack, args)
