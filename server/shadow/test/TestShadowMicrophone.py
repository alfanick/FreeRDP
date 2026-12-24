#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Test on-demand microphone forwarding using a private 440 Hz tone.

Run python3 TestShadowMicrophone.py /path/to/build with xfreerdp,
freerdp-shadow-cli and winpr-hash built with AUDIN, PulseAudio and PipeWire.
Requires unprivileged Linux user/network namespaces, ip, ss, Xvfb, xauth,
PulseAudio, pactl, PipeWire, WirePlumber with the policy profile and GStreamer
with pipewiresrc. Only a private null sink's monitor is exposed to the client.
"""

import argparse
from array import array
import contextlib
import json
import os
from pathlib import Path
import secrets
import subprocess
import sys
import tempfile
import time


def run(*args):
    return subprocess.check_output(args, timeout=15)


def stop(process):
    process.terminate()
    try:
        process.wait(timeout=3)
    except subprocess.TimeoutExpired:
        process.kill()
        process.wait()


def await_ready(process, probe, description="become ready"):
    for _ in range(80):
        if process.poll() is not None:
            raise RuntimeError(f"{process.args[0]} exited early")
        if probe():
            return
        time.sleep(0.1)
    raise TimeoutError(f"{process.args[0]} did not {description}")


def check_microphone(build, work, stack, codec):
    # All network and device services below belong to the test session.
    os.environ.update(
        HOME=str(work), XDG_RUNTIME_DIR=str(work), PIPEWIRE_RUNTIME_DIR=str(work),
        LIBGL_ALWAYS_SOFTWARE="1",
        XDG_CONFIG_HOME=str(work / "config"), XDG_CACHE_HOME=str(work / "cache"),
        XDG_STATE_HOME=str(work / "state"), XAUTHORITY=str(work / "authority"),
        DBUS_SESSION_BUS_ADDRESS=f"unix:path={work}/unavailable",
        DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={work}/unavailable",
    )
    for key in tuple(os.environ):
        if key.startswith("FREERDP_SHADOW_") or key == "PIPEWIRE_REMOTE":
            del os.environ[key]
    ip = "127.0.0.1"
    # A network-isolated container already has loopback up and needs no
    # CAP_NET_ADMIN. Fresh user namespaces start with loopback down.
    if not run("ip", "-o", "link", "show", "up", "dev", "lo").strip():
        run("ip", "link", "set", "lo", "up")
    password = secrets.token_hex(12)
    sam = work / "SAM"
    sam.write_bytes(run(build / "winpr/tools/hash-cli/winpr-hash",
                        "-u", "tester", "-p", password, "-f", "sam"))
    # Avoid the system or session audio service, even with a custom user profile.
    pulse = work / "pulse-native"
    os.environ.update(PULSE_SERVER=f"unix:{pulse}", PULSE_RUNTIME_PATH=str(work / "pulse"),
                      PULSE_STATE_PATH=str(work / "state"), PULSE_CONFIG_PATH=str(work / "config"),
                      DBUS_SYSTEM_BUS_ADDRESS=f"unix:path={work}/unavailable")
    for folder in ("pulse", "state", "config", "cache"):
        (work / folder).mkdir(mode=0o700)

    def start(*args, **kwargs):
        process = subprocess.Popen(args, **kwargs)
        stack.callback(stop, process)
        return process

    daemon = start("pipewire")
    await_ready(daemon, lambda: (work / "pipewire-0").is_socket())
    start("wireplumber", "--profile=policy")  # No hardware discovery.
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
                  "--load=module-null-sink sink_name=rdptest rate=48000 channels=2",
                  "--load=module-sine sink=rdptest frequency=440")
    await_ready(audio, pulse.is_socket)
    if b"rdptest.monitor" not in run("pactl", "list", "short", "sources"):
        raise RuntimeError("Missing private test source")
    mode = "pcm" if codec == "server-pcm" else "1"
    # Restrict xfreerdp's reply to the named WAVE_FORMAT so an unexpected PCM
    # fallback can't accidentally pass a compressed-codec test.
    fmt = {"opus": "0x704F", "aac": "0xA106", "pcm": "1"}.get(codec)
    microphone = "/microphone:sys:pulse,dev:rdptest.monitor"
    if fmt:
        microphone += f",format:{fmt}"
    shadow = start(build / "server/shadow/cli/freerdp-shadow-cli",
                   f"/bind-address:{ip}", "/port:39382", "/monitors:0", "/sec:nla",
                   f"/sam-file:{sam}", "+auth", "+may-view", "+may-interact",
                   env=dict(os.environ, DISPLAY=displays[0], FREERDP_SHADOW_MICROPHONE=mode))
    await_ready(shadow, lambda: b":39382" in run("ss", "-lnt"))
    client = start(build / "client/X11/xfreerdp", f"/v:{ip}:39382", "/u:tester", "/d:",
                   "/from-stdin", "/cert:ignore", "/sec:nla", "/size:1280x720", "-clipboard",
                   microphone, stdin=subprocess.PIPE,
                   env=dict(os.environ, DISPLAY=displays[1]))
    with client.stdin:
        client.stdin.write((password + "\n").encode())

    def nodes():
        return [node["id"] for node in json.loads(run("pw-dump"))
                if node["type"] == "PipeWire:Interface:Node"
                and node["info"]["props"].get("node.name") == "freerdp.microphone"]

    def captures():
        return len(run("pactl", "list", "short", "source-outputs").splitlines())

    def consumer(sink):
        return start("gst-launch-1.0", "-q", "pipewiresrc", "target-object=freerdp.microphone",
                     "!", "audio/x-raw,format=S16LE,channels=1,rate=16000", "!",
                     "filesink", f"location={sink}", "buffer-mode=unbuffered")

    def tone(path):
        if not path.exists() or path.stat().st_size < 4096:
            return False
        # Ignore initial network underruns. A 20 ms chunk of the generated
        # 440 Hz signal has eight or nine positive-going zero crossings.
        samples = array("h", path.read_bytes()[-4096:])
        matches = 0
        for offset in range(0, len(samples) - 319, 320):
            block = samples[offset:offset + 320]
            crossings = sum(a < 0 <= b for a, b in zip(block, block[1:]))
            matches += max(block) > 1000 and 8 <= crossings <= 9
        return matches >= 2

    await_ready(client, lambda: len(nodes()) == 1)
    source = nodes()
    time.sleep(0.5)
    if captures():
        raise RuntimeError("Client captured audio without a consumer")
    # A reader may probe the device and exit before AUDIN has opened.
    for _ in range(3):
        probe = consumer(os.devnull)
        time.sleep(0.05)
        stop(probe)
    time.sleep(0.25)
    if captures():
        raise RuntimeError("Client is still recording after a brief probe")
    for cycle in range(2):
        path = work / f"tone{cycle}.pcm"
        first = consumer(path)
        await_ready(first, lambda: captures() == 1 and tone(path), "receive the test tone")
        second = consumer(os.devnull)
        time.sleep(0.3)
        stop(first)
        time.sleep(0.2)
        if captures() != 1 or second.poll() is not None:
            raise RuntimeError("Capture stopped with an active consumer")
        stop(second)
        deadline = time.monotonic() + 1
        while captures():
            if time.monotonic() > deadline:
                raise RuntimeError("Capture continued after the last consumer left")
            time.sleep(0.02)
        if nodes() != source:
            raise RuntimeError("The microphone was removed while idle")

    # Disconnect with an active consumer and verify teardown on both ends.
    third = consumer(os.devnull)
    await_ready(third, lambda: captures() == 1)
    stop(client)
    await_ready(shadow, lambda: not nodes() and not captures(), "remove the microphone")
    print(f"PASS AUDIN {codec} idle, start, concurrent readers, stop, reopen and disconnect")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--codec", choices=("auto", "opus", "aac", "pcm", "server-pcm"),
                        default="auto", help="require a client codec or force server PCM mode")
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    args = parser.parse_args()
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, __file__,
                             str(args.build), "--codec", args.codec, "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("The microphone smoke test requires its own network namespace")
    with tempfile.TemporaryDirectory() as tmp, contextlib.ExitStack() as stack:
        check_microphone(args.build.resolve(), Path(tmp), stack, args.codec)
