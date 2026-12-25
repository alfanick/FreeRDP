#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Measure rendered audio while typing and playing video on an isolated RDP link.

Uses the dependencies of TestShadowSpeaker and TestShadowPredictive.
Run --self-test with ffmpeg to check the detector on clean AAC at three
rates and on damaged decodes. --analyze DIR rechecks an existing capture.
Example: python3 -B TestShadowSpeakerContinuity.py BUILD --client-build CLIENT
         --link typical --out /tmp/typical-1
--out must name a new directory. Raw files are stereo 48 kHz s16le.
clock.csv estimates timing on the same host, with up to a monitor block
of uncertainty. continuity.json reports lag changes, measured from samples.
Multiple detectors can flag the same event. Any event fails the run.
No coherent video or a typing burst with p95 above one second also fails.
This checks disruptions in the fixture, not all perceived defects.
Use the same client build for each comparison and verify the actual codec
and bitrate. --dynamic-quality allows negotiated bitrate changes.
The --codec option cannot force an individual bitrate tier.
"""
import argparse
import contextlib
import json
import os
from pathlib import Path
import sys
import tempfile
import threading
import time

sys.dont_write_bytecode = True
from TestShadowCommon import await_ready, stop
from TestShadowPredictive import CLOCK, LINKS, Lab, np, run
from TestShadowSpeaker import private_audio

RATE = 48000
TAGS = {"auto": 0, "aac": 0xA106, "opus": 0x704F, "pcm": 1}
DEVICES = ("desktop", "listener")


def music(seconds):
    """A continuous low-band FM timecode, stereo harmonies and pulsed bass."""
    t = np.arange(seconds * RATE) / RATE
    rng = np.random.default_rng(107)
    # Smooth, non-periodic frequency changes let the detector disambiguate
    # a missing millisecond from one full cycle of an otherwise steady tone.
    hz = rng.uniform(650, 1650, seconds * 200 + 1)
    pilot = np.sin(np.cumsum(np.interp(t * 200, np.arange(len(hz)), hz)) * (2 * np.pi / RATE))
    bass = np.exp(-6 * (t % 0.5)) * np.sin(2 * np.pi * 108 * t)
    stereo = np.empty((len(t), 2), dtype="<i2")
    for channel, notes in enumerate(((330, 392, 494, 440, 392, 330), (494, 587, 739, 659, 587, 494))):
        melody = np.asarray(notes)[(t * 4).astype(int) % len(notes)]
        phase = np.cumsum(melody) * (2 * np.pi / RATE)
        wave = 0.36 * pilot + 0.13 * bass + 0.16 * np.sin(phase) + 0.05 * np.sin(2 * phase)
        stereo[:, channel] = np.rint(wave * 32767)
    return stereo


def pin_libraries(build):
    # CMake's absolute RUNPATH may point to a different build when the
    # baseline tree is mounted alongside a candidate in the test container.
    folders = ("client/common", "server/common", "server/shadow", "libfreerdp",
               "winpr/libwinpr", "winpr/tools")
    return os.pathsep.join(str(build.resolve() / folder) for folder in folders)


class MusicLab(Lab):
    def connect(self, source, viewer):
        private_audio(self.start, self.work)
        super().connect(source, viewer)
        await_ready(self.client, lambda: self.status()["speaker_format"], "negotiate playback")
        tag = TAGS[self.args.codec]
        if tag and self.status()["speaker_format"] != tag:
            raise RuntimeError(f"Failed to negotiate {self.args.codec}")

    def client_options(self):
        tag = TAGS[self.args.codec]
        options = "/sound:sys:pulse,dev:listener"
        if tag:
            options += f",format:{tag:#x}"
        if self.args.dynamic_quality:
            options += ",quality:dynamic"
        return (options,)

    def start(self, *cmd, **kwargs):
        env = kwargs.get("env")
        if env and "FREERDP_SHADOW_ADAPTIVE" in env:
            env.update(FREERDP_SHADOW_AUDIO="1", LD_LIBRARY_PATH=pin_libraries(self.args.build))
        elif env and "DISPLAY" in env:
            env.update(PULSE_SINK="listener", LD_LIBRARY_PATH=pin_libraries(self.args.client_build))
        return super().start(*cmd, **kwargs)

    def graphics_ready(self, status, refining):
        # The channel carries music continuously even between graphics frames.
        return not status["pending_frames"] or refining

    def monitor_clock(self, done, files):
        # File positions are for approximate scene timestamps only. The
        # detector uses captured samples, never packet or pipe arrival times.
        with (self.args.out / "clock.csv").open("w") as f:
            print("monotonic,desktop_samples,listener_samples", file=f)
            while not done.wait(0.02):
                print("%.6f,%d,%d" % (CLOCK(), *(os.fstat(i.fileno()).st_size // 4 for i in files)), file=f)

    def report(self, scene, **values):
        super().report(scene, **values)
        speaker = {k: v for k, v in self.status().items() if k.startswith("speaker_")}
        self.scenes.append(dict(scene=scene, start=self.before[0], end=CLOCK(), speaker=speaker, **values))

    def workload(self, started):
        cfg = self.args
        for scene in ["mixed", "busy", "typing", "video", "busy", "mixed",
                      "video-panel", "typing", "busy", "mixed", "busy"]:
            remaining = started + cfg.duration - CLOCK()
            if remaining < 6:
                break
            if scene.startswith("video"):
                self.args.seconds = min(10, int(remaining - 2))
                self.motion(scene, allow_stalls=True)
            else:
                self.typing(scene)
            if scene in ("busy", "video"):
                time.sleep(1.0)

    def record(self):
        cfg = self.args
        self.scenes = []
        options = ("--raw", "--rate=48000", "--format=s16le", "--channels=2")
        song = self.stack.enter_context(tempfile.TemporaryFile(dir=self.work))
        # PulseAudio can trim part of the input while a stream starts.
        # Prepend silence, then score every sample of the music itself.
        song.write(bytes(RATE * 2))
        music(cfg.duration).tofile(song)
        song.seek(0)
        files = [self.stack.enter_context((cfg.out / f"{d}.raw").open("wb")) for d in DEVICES]
        monitors = [self.start("parec", f"--device={d}.monitor", *options, "--latency-msec=20", stdout=f)
                    for d, f in zip(DEVICES, files)]
        for monitor, f in zip(monitors, files):
            await_ready(monitor, lambda: os.fstat(f.fileno()).st_size > 0, "capture audio")
        done = threading.Event()
        recorder = threading.Thread(target=self.monitor_clock, args=(done, files))
        recorder.start()
        self.stack.callback(recorder.join)
        self.stack.callback(done.set)
        initial = self.status()
        started = CLOCK()
        player = self.start("pacat", "--device=desktop", *options, "--latency-msec=100", stdin=song)
        time.sleep(2.0)
        self.workload(started)
        if player.wait(timeout=max(6, cfg.duration + 6 - (CLOCK() - started))):
            raise RuntimeError("Playback failed")
        time.sleep(2)
        final = self.status()
        done.set()
        recorder.join()
        for monitor in monitors:
            if monitor.poll() is not None:
                raise RuntimeError("Monitor exited early")
            stop(monitor)
        payload = final["speaker_bytes"] - initial["speaker_bytes"]
        udp = final["udp_speaker"] - initial["udp_speaker"]
        metadata = dict(started=started, duration=cfg.duration, scenes=self.scenes, link=cfg.link,
                        codec=final["speaker_format"], transport=final["transport"],
                        dynamic_quality=cfg.dynamic_quality,
                        kbps=round(payload * 8 / cfg.duration / 1000, 2), udp_speaker=udp,
                        initial=initial, final=final)
        (cfg.out / "session.json").write_text(json.dumps(metadata, indent=2) + "\n")
        if not payload or bool(udp) != cfg.udp:
            raise RuntimeError(f"Unexpected playback route, payload={payload}, udp={udp}")


def clusters(indices, step=1):
    if len(indices):
        for run in np.split(indices, np.flatnonzero(np.diff(indices) > step) + 1):
            yield int(run[0]), int(run[-1])


def locate(reference, signal, offset, lag, span):
    """Find a pilot window near the previous lag, then refine to one sample."""
    n = len(reference)
    lo = max(0, offset + lag - span)
    hi = min(len(signal) - n, offset + lag + span)
    if hi < lo:
        return lag, 0
    stride = 4
    scores = np.correlate(signal[lo:hi+n:stride], reference[::stride])
    p = lo + stride * int(np.argmax(scores))
    left = max(0, p - stride)
    right = min(len(signal) - n, p + stride)
    scores = np.correlate(signal[left:right+n], reference)
    p = left + int(np.argmax(scores))
    part = signal[p:p+n]
    norm = float(np.linalg.norm(part)) * float(np.linalg.norm(reference))
    quality = float(scores.max()) / norm if norm else 0
    return p - offset, quality


def match(source, target, offset, lag, width):
    delta, quality = locate(source[offset:offset+width], target, offset, lag, 96)
    if quality >= 0.50:
        return delta, quality
    # Very low-rate AAC can obscure a short pilot segment. Try 120 ms
    # locally before considering a new offset. A weak match in a broad
    # search may jump to an unrelated note and lose the timecode entirely.
    left = max(0, offset - width)
    context = source[left:offset+2*width]
    delta, quality = locate(context, target, left, lag, 96)
    if quality >= 0.30:
        return delta, quality
    delta, quality = locate(context, target, left, lag, 2 * RATE)
    if quality >= 0.50:
        return delta, quality
    return None, 0


def inspect(reference, rendered):
    """Check continuity from first to last sample, not packet arrival times."""
    if not len(reference) or len(rendered) < RATE // 2:
        raise ValueError("Missing recording")
    # Timestamp-independent playout path. A constant codec delay is fine.
    # Never time-warp or silently discard an alignment failure or a lag jump.
    origin = np.flatnonzero(np.max(abs(rendered), axis=1) > 0.10)
    if not len(origin):
        raise ValueError("No music in recording")
    events = []
    begin, end = int(origin[0]), int(origin[-1] + 1)
    # Joint pilot is intentionally strong in both channels even when a
    # low-rate stereo codec collapses them to mono.
    source = reference.mean(axis=1)
    target = rendered.mean(axis=1)
    lag = begin
    width = RATE // 25
    last = len(source) - width
    lags = []
    missing = []
    for i in [*range(0, last, width // 2), last]:
        delta, quality = match(source, target, i, lag, width)
        if delta is None:
            missing.append(i)
            continue
        if lags and abs(delta - lag) >= 12:
            events.append(dict(kind="jump", ms=round(i / 48, 3), change_ms=round((delta - lag) / 48, 3)))
        lag = delta
        lags.append((i, delta, quality))
    for a, b in clusters(np.asarray(missing), width // 2):
        events.append(dict(kind="unmatched", ms=a / 48, end_ms=(b + width) / 48))
    if not lags:
        raise ValueError("No timecode matches")
    first, final = lags[0][1], lags[-1][1]
    # AAC can ring outside the music, particularly at low bitrates. Use
    # matched timecodes for the exact boundaries, including the full attack.
    first_audible, last_audible = begin, end
    begin, end = max(0, first), min(len(rendered), final + len(source))
    for i, channel in enumerate("LR"):
        x = rendered[begin:end, i]
        # Sliding 0.75 ms RMS every quarter millisecond. No 1 ms mute can
        # straddle all these windows. The synthetic signal has no rests.
        energy = np.cumsum(np.r_[0, np.square(x)], dtype=np.float64)
        quiet = np.flatnonzero((energy[36::12] - energy[:-36:12]) < 36 * 0.012**2)
        for a, b in clusters(quiet):
            events.append(dict(kind="mute", channel=channel, ms=a / 4, length_ms=(b - a + 3) / 4))
        # These music and pilot frequencies have little high-frequency
        # energy even at low AAC bitrates. Detect isolated sharp impulses.
        # A clean AAC encode can ring at the hard cut to silence. Its
        # final-sample curvature reaches 0.21 on this fixture.
        spikes = np.flatnonzero(abs(np.diff(x, 2)) > 0.24)
        for a, b in clusters(spikes, 48):
            events.append(dict(kind="click", channel=channel, ms=round(a / 48, 3)))
    for kind, samples in (("start", first_audible - first), ("end", final + len(source) - last_audible)):
        if samples >= 24:
            events.append(dict(kind=kind, samples=samples))
    return dict(events=events, start_sample=first, last_lag=final,
                drift_ms=round((final - first) / 48, 3),
                min_similarity=round(min(l[2] for l in lags), 4))


def analyze(out):
    metadata = json.loads((out / "session.json").read_text())
    expected = music(metadata["duration"]).astype(np.float32) / 32768
    clock = np.loadtxt(out / "clock.csv", delimiter=",", skiprows=1)
    result = {}
    for index, name in enumerate(DEVICES):
        monitor = np.fromfile(out / f"{name}.raw", dtype="<i2").reshape(-1, 2).astype(np.float32) / 32768
        measurement = inspect(expected, monitor)
        timestamp = np.interp(measurement["start_sample"], clock[:, index+1], clock[:, 0])
        measurement["onset_s"] = round(timestamp - metadata["started"], 4)
        result[name] = measurement
    result["approx_latency_ms"] = round((result["listener"]["onset_s"] - result["desktop"]["onset_s"]) * 1000, 1)
    result["kbps"] = metadata["kbps"]
    # Stalls following a video-to-text transition can disappear in the
    # overall median. Check each typing burst and each movie separately.
    result["stalls"] = [
        dict(scene=s["scene"], start_s=round(s["start"] - metadata["started"], 2))
        for s in metadata["scenes"]
        if s.get("fps") == 0 or s.get("stale") or s.get("incomplete")
        or (s["scene"] in ("busy", "mixed", "typing") and s["p95_ms"] > 1000)
    ]
    result["speaker_faults"] = {}
    for key in ("speaker_dropped_frames", "speaker_hole_frames", "speaker_errors"):
        delta = metadata["final"].get(key, 0) - metadata["initial"].get(key, 0)
        if delta:
            result["speaker_faults"][key] = delta
    result["audio_passed"] = not (any(result[d]["events"] for d in DEVICES) or result["speaker_faults"])
    result["passed"] = result["audio_passed"] and not result["stalls"]
    (out / "continuity.json").write_text(json.dumps(result, indent=2) + "\n")
    print(out, "PASS" if result["passed"] else "FAIL", result["kbps"], "kbps",
          "latency", result["approx_latency_ms"], "ms",
          "events", *(len(result[d]["events"]) for d in DEVICES),
          "drift", result["listener"]["drift_ms"], "ms",
          "stalls", result["stalls"], "faults", result["speaker_faults"])
    return result["passed"]


def self_test():
    import subprocess
    reference = music(1)
    for kbps in (128, 64, 24):
        base = ["ffmpeg", "-v", "error"]
        raw = ["-f", "s16le", "-ar", str(RATE), "-ac", "2"]
        encoded = subprocess.check_output(base + raw + ["-i", "-", "-c:a", "aac", "-b:a", f"{kbps}k",
                                                        "-f", "adts", "-"], input=reference.tobytes())
        decoded = subprocess.check_output(base + ["-i", "-"] + raw + ["-"], input=encoded)
        samples = np.frombuffer(decoded, dtype="<i2").reshape(-1, 2).astype(np.float32) / 32768
        expected = reference.astype(np.float32) / 32768
        control = inspect(expected, samples)
        if control["events"]:
            raise RuntimeError(f"AAC {kbps} kbps clean control flagged: {control}")
        for offset in (7533, 24829, 41539):
            start = offset + control["start_sample"]
            click = samples.copy()
            click[start, 1] += 0.35
            if not any(e["kind"] == "click" for e in inspect(expected, click)["events"]):
                raise RuntimeError("Undetected right-channel click")
            for length in (48, 96, 240, 480, 1024):
                mute = samples.copy()
                mute[start:start+length, 0] = 0
                if not any(e["kind"] == "mute" for e in inspect(expected, mute)["events"]):
                    raise RuntimeError(f"Undetected {length}-sample left-channel mute")
                for action, change in (("skip", length), ("repeat", -length)):
                    broken = np.concatenate((samples[:start], samples[start+change:]))
                    if not any(e["kind"] == "jump" for e in inspect(expected, broken)["events"]):
                        raise RuntimeError(f"Undetected {length}-sample {action}")
        print(f"PASS AAC {kbps} kbps: clean control, clicks, 1/2/5/10 ms and 1024-sample edits")


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("build", nargs="?", type=Path)
    parser.add_argument("--self-test", action="store_true")
    parser.add_argument("--analyze", type=Path, help="Reanalyze a previously captured session")
    parser.add_argument("--client-build", type=Path)
    parser.add_argument("--link", choices=LINKS, default="typical")
    parser.add_argument("--mode", choices=["auto", "off", "low", "medium", "high"], default="auto")
    parser.add_argument("--codec", choices=TAGS, default="aac")
    parser.add_argument("--out", type=Path)
    parser.add_argument("--udp", action="store_true")
    parser.add_argument("--dynamic-quality", action="store_true",
                        help="Allow the server to adapt audio bitrate on clients supporting dynamic quality")
    parser.add_argument("--duration", type=int, default=72)
    parser.add_argument("--parent-net", help=argparse.SUPPRESS)
    parser.set_defaults(depth=30, size="1920x1080", right=False, keys=32)
    args = parser.parse_args()
    if args.self_test:
        self_test()
        return
    if args.analyze:
        sys.exit(0 if analyze(args.analyze) else 1)
    if not args.build or not args.out:
        parser.error("supply BUILD and --out to run the benchmark")
    if not 8 <= args.duration <= 120:
        parser.error("expected 8 to 120 seconds")
    ns = os.readlink("/proc/self/ns/net")
    if not args.parent_net:
        os.execvp("unshare", ["unshare", "-Urn", sys.executable, "-B", __file__,
                             *sys.argv[1:], "--parent-net", ns])
    if ns == args.parent_net or run("ip", "-o", "link", "show").count(b"\n") != 1:
        raise RuntimeError("The speaker test requires its own network namespace")
    args.client_build = args.client_build or args.build
    args.out.mkdir(mode=0o700)
    args.samples = args.out / "samples.csv"
    with tempfile.TemporaryDirectory() as work, contextlib.ExitStack() as stack:
        output = stack.enter_context((args.out / "graphics.csv").open("w", buffering=1))
        with contextlib.redirect_stdout(output):
            MusicLab(args, stack, Path(work)).record()
    sys.exit(0 if analyze(args.out) else 1)


if __name__ == "__main__":
    main()
