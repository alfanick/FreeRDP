#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Exercise RDPECAM from a synthetic movie through RDP to an isolated PipeWire.

Build xfreerdp, freerdp-shadow-cli and winpr-hash with CHANNEL_RDPECAM_CLIENT,
WITH_RDPECAM_MOVIE and CHANNEL_RDPECAM_SERVER enabled, plus the PipeWire and
FFmpeg development libraries. Run python3 TestShadowCamera.py /path/to/build.
Requires Linux unprivileged user/network namespaces, ip, ss, Xvfb, xauth,
ffmpeg with x264, PipeWire, WirePlumber with the policy profile, GStreamer
with pipewiresrc, stdbuf, and the corresponding command line tools.

Check that the camera stays idle until requested, stops when the first
consumer exits, and reopens after two idle seconds. With the second consumer
still attached, suspend only the test's private movie client until the camera
watchdog fires, then check that fresh video resumes within eight seconds.
"""

import argparse
import contextlib
import os
from pathlib import Path
import secrets
import signal
import subprocess
import sys
import tempfile
import time


START = b"Camera stream requested"
FRAME = b"Camera frame 320x240, output 320x240"
STOP = b"Camera stream stopping"
STALL = b"Camera stream stalled"
FRAME_SIZE = 320 * 240 * 2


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


def check_motion(frames):
    unique = {frames[i:i + FRAME_SIZE] for i in range(0, len(frames), FRAME_SIZE)}
    if len(frames) != 4 * FRAME_SIZE or len(unique) < 2 or len(set(frames)) < 32:
        raise RuntimeError("Expected four complete YUYV frames with motion")


def check_camera(build, work, stack):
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
    ip = "100.102.55.29"
    run("ip", "link", "set", "lo", "name", "tailscale0")
    run("ip", "link", "set", "tailscale0", "up")
    run("ip", "address", "add", f"{ip}/32", "dev", "tailscale0")
    password = secrets.token_hex(12)
    sam = work / "SAM"
    sam.write_bytes(run(build / "winpr/tools/hash-cli/winpr-hash",
                        "-u", "tester", "-p", password, "-f", "sam"))
    movie = work / "movie.mp4"
    run("ffmpeg", "-loglevel", "error", "-f", "lavfi", "-i", "testsrc2=size=320x240:rate=15",
        "-t", "12", "-c:v", "libx264", "-threads", "2", "-preset", "ultrafast", movie)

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

    log = work / "shadow.log"
    output = stack.enter_context(log.open("wb"))
    shadow = start("stdbuf", "-oL", build / "server/shadow/cli/freerdp-shadow-cli",
                   f"/bind-address:{ip}", "/port:39382", "/monitors:0", "/sec:nla",
                   f"/sam-file:{sam}", "+auth", "+may-view", "+may-interact",
                   "/log-level:INFO", stdout=output, stderr=subprocess.STDOUT,
                   env=dict(os.environ, DISPLAY=displays[0], FREERDP_SHADOW_CAMERA="pipewire"))
    await_ready(shadow, lambda: b":39382" in run("ss", "-lnt"))
    client = start(build / "client/X11/xfreerdp", f"/v:{ip}:39382", "/u:tester", "/d:",
                   "/from-stdin", "/cert:ignore", "/sec:nla", "/size:1280x720", "-clipboard",
                   f"/dvc:rdpecam,sys:movie,file:{movie}", stdin=subprocess.PIPE,
                   env=dict(os.environ, DISPLAY=displays[1]))
    with client.stdin:
        client.stdin.write((password + "\n").encode())

    def events():
        return [event for line in log.read_bytes().splitlines()
                for event in (START, FRAME, STOP, STALL) if event in line]

    def check_idle(expected, seconds):
        time.sleep(seconds)
        if b"freerdp.camera" not in run("pw-cli", "ls", "Node") or events() != expected:
            raise RuntimeError(f"Expected an idle camera after {expected}, got {events()}")

    source = ("gst-launch-1.0", "-q", "pipewiresrc", "target-object=freerdp.camera")
    sink = ("!", "video/x-raw,format=YUY2,width=320,height=240", "!", "fdsink", "fd=1")
    await_ready(client, lambda: b"freerdp.camera" in run("pw-cli", "ls", "Node"))
    check_idle([], 0.5)
    check_motion(run(*source, "num-buffers=4", *sink))
    await_ready(shadow, lambda: STOP in events(), "stop after the first consumer exited")
    check_idle([START, FRAME, STOP], 2)

    # A separate reader must get live frames without reconnecting RDP. Keep
    # it attached through recovery and cap its raw output even on failure.
    raw = work / "second.yuy2"
    with raw.open("wb") as sink_file:
        reader = start(*source, "num-buffers=240", *sink, stdout=sink_file)

    def read_motion(offset, expected_frames):
        await_ready(reader, lambda: raw.stat().st_size >= offset + 4 * FRAME_SIZE
                    and events().count(FRAME) >= expected_frames, "receive fresh camera frames")
        with raw.open("rb") as frames:
            frames.seek(offset)
            check_motion(frames.read(4 * FRAME_SIZE))

    read_motion(0, 2)
    if events() != [START, FRAME, STOP, START, FRAME]:
        raise RuntimeError(f"Unexpected camera reopen sequence: {events()}")
    try:
        client.send_signal(signal.SIGSTOP)
        await_ready(shadow, lambda: STALL in events(), "detect the paused movie client")
        # Ignore any pending pre-stall frame, including a partially written one.
        offset = ((raw.stat().st_size + FRAME_SIZE - 1) // FRAME_SIZE) * FRAME_SIZE
    finally:
        client.send_signal(signal.SIGCONT)
    read_motion(offset, 3)
    stop(reader)
    await_ready(shadow, lambda: events().count(STOP) >= 3, "stop after recovery")
    expected = [START, FRAME, STOP, START, FRAME, STALL, STOP, START, FRAME, STOP]
    if events() != expected:
        raise RuntimeError(f"Unexpected camera recovery sequence: {events()}")
    stop(client)
    await_ready(shadow, lambda: b"freerdp.camera" not in run("pw-cli", "ls", "Node"))
    print("PASS RDPECAM on-demand start, stop, reopen, stall recovery and removal")


if __name__ == "__main__":
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", type=Path)
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    args = parser.parse_args()
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, __file__,
                             str(args.build), "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("The camera smoke test requires its own network namespace")
    with tempfile.TemporaryDirectory() as tmp, contextlib.ExitStack() as stack:
        check_camera(args.build.resolve(), Path(tmp), stack)
