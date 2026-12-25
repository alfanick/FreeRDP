#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Export paired scheduling test results or check the bundled per-run CSV.

python3 -B scheduling.py /tmp/old /tmp/new reads /tmp/old-clean-lan-1,
...-loaded-lan-1, ...-loaded-typical-1, ...-single-1, repeated for runs 2
and 3 and both versions, plus one ...-local-1 diagnostic per version.
TestShadowScheduling.py records the fixtures. Keep the client build fixed.

Layouts for a 16-thread machine with SMT sibling pairs 0+8, 1+9, ...:
  clean-lan      --link lan
  loaded-lan     --link lan --cpus 4,5 --load 2
  loaded-typical --link typical --cpus 6,7 --load 2
  single         --link lan --cpus 4 --load 4 --duration 34
  local          --link lan --cpus 4,5 --load 2 --duration 36 --local-x11
If both loaded links run concurrently, use taskset to restrict each lab to
disjoint physical cores, including fixture processes and all SMT siblings.

Only synthetic aggregates are exported. Probe columns measure timer lateness.
The separate local diagnostic also measures key-to-pixel time on a private
display. A zero worker limit retains default codec parallelism. Worker limits
are sampled at scene boundaries.
"""
import csv
import json
from pathlib import Path
from statistics import median, quantiles
import sys

from speaker import read_csv, summarize as playback

PROFILES = ("clean-lan", "loaded-lan", "loaded-typical", "single", "local")
VERSIONS = ("0.6.3", "0.6.4")
OUTPUT = Path(__file__).with_suffix(".csv")


def diagnostic(path, version, profile, trial, meta, session, keys):
    # Short diagnostics stop before the second movie and have no panel score.
    local = profile == "local"
    if (session["duration"] != (36 if local else 34) or session["link"] != "lan"
            or not session["dynamic_quality"] or session["codec"] != 0xa106
            or session["final"]["codec"] != "Progressive" or session["udp_speaker"]
            or (len(meta["server"]), meta["competitors"]) != ((2, 2) if local else (1, 4))):
        raise ValueError(f"Unexpected diagnostic settings in {path}")
    result = json.loads((path / "continuity.json").read_text())
    graphics = read_csv(path / "graphics.csv")
    video = next(r for r in graphics if r["scene"] == "video")
    typing = [r for r in graphics if r["scene"] in ("typing", "mixed", "busy")]
    duration = sum(float(r["seconds"]) for r in graphics)
    cpu = sum(float(r["cpu_pct"]) * float(r["seconds"]) for r in graphics) / duration
    row = dict(version=version, link="lan", run=trial, passed=int(result["passed"]),
               source_flags=len(result["desktop"]["events"]), listener_flags=len(result["listener"]["events"]),
               speaker_faults=sum(result["speaker_faults"].values()), stalls=len(result["stalls"]),
               approximate_start_ms=result["approx_latency_ms"], payload_kbps=result["kbps"],
               min_exact_pct=min(float(r["exact_pct"]) for r in typing),
               worst_burst_p95_ms=max(float(r["p95_ms"]) for r in typing),
               keys=len(keys), key_p95_ms=round(quantiles(keys, n=100, method="inclusive")[94], 2),
               video_fps=video["fps"], video_cpu_pct=video["cpu_pct"], session_cpu_pct=round(cpu, 2))
    if local:
        events = [float(r["echo_ms"]) for r in read_csv(path / "local.csv")]
        if len(events) < 600:
            raise ValueError(f"Insufficient local X11 events in {path}")
        q = quantiles(events, n=100, method="inclusive")
        row.update(local_keys=len(events), local_p95_ms=round(q[94], 4), local_p99_ms=round(q[98], 4))
    return row


def summarize(path, version, profile, trial):
    session = json.loads((path / "session.json").read_text())
    meta = json.loads((path / "scheduling.json").read_text())
    mode, _, link = profile.partition("-")
    probe = [float(r["late_ms"]) for r in read_csv(path / "probe.csv")]
    keys = [float(r["latency_ms"]) for r in read_csv(path / "samples.csv")
            if r["scene"] in ("typing", "busy", "mixed")]
    if mode == "loaded" and (len(meta["server"]), meta["competitors"]) != (2, 2):
        raise ValueError(f"Expected two loaded CPUs in {path}")
    if mode != "clean" and (set(meta["server"]).intersection(meta["fixture"])
                            or meta["load_start"] != meta["probe_start"]):
        raise ValueError(f"Expected isolated CPUs and continuous contention in {path}")
    if mode == "clean" and (meta["competitors"] or meta["server"] != meta["fixture"]):
        raise ValueError(f"Expected unrestricted service without added load in {path}")
    if (bool(meta.get("local_x11")) != (mode == "local") or len(probe) < (6000 if link else 2700)
            or len(keys) < (192 if link else 96)):
        raise ValueError(f"Unexpected probe or insufficient samples in {path}")
    row = (playback(path, version, link, trial) if link else
           diagnostic(path, version, profile, trial, meta, session, keys))
    timer = quantiles(probe, n=100, method="inclusive")
    row.update(profile=profile, cpus=len(meta["server"]), load=meta["competitors"],
               key_p99_ms=round(quantiles(keys, n=100, method="inclusive")[98], 2),
               probe_samples=len(probe), probe_p95_ms=round(timer[94], 4),
               probe_p99_ms=round(timer[98], 4), probe_max_ms=round(max(probe), 4))
    initial, final = session["initial"], session["final"]
    enabled = final.get("scheduler_enabled", False)
    if enabled != (version == VERSIONS[1]):
        raise ValueError(f"Unexpected scheduling policy in {path}")

    if enabled and final.get("scheduler_eligible_cpus") != len(meta["server"]):
        raise ValueError(f"Incorrect CPU eligibility in {path}")

    def delta(field):
        key = "scheduler_" + field
        return final[key] - initial[key] if enabled else None

    def average_time(counter, denominator):
        if not enabled or not delta(denominator):
            return None
        return round(delta(counter) / delta(denominator), 1)

    observed = sum(delta(state + "_us") for state in
                   ("healthy", "busy", "contended", "saturated")) if enabled else 0
    row.update(scheduler_cpu_pct=round(100 * delta("cpu_us") / observed, 4) if observed else None,
               scheduler_cpu_ms=round(delta("cpu_us") / 1000, 2) if enabled else None,
               limit_min=min(s["scheduler"]["scheduler_worker_limit"] for s in session["scenes"])
               if enabled else None,
               runqueue_actions=delta("runqueue_actions"), recover_actions=delta("recover_actions"),
               mean_graphics_us=average_time("graphics_us", "graphics_passes"),
               mean_worker_wait_us=average_time("worker_queue_us", "worker_jobs"),
               contended_ms=round((delta("contended_us") + delta("saturated_us")) / 1000)
               if enabled else None)
    return row


def check(rows):
    failures = []
    for profile in PROFILES:
        groups = [[r for r in rows if r["profile"] == profile and r["version"] == version]
                  for version in VERSIONS]
        expected = [1] if profile == "local" else [1, 2, 3]
        if any(sorted(int(r["run"]) for r in group) != expected for group in groups):
            raise ValueError(f"Missing or duplicate results in {profile}")
        if any(int(r["source_flags"]) for group in groups for r in group):
            failures.append((profile, "source"))
        if any(float(r["scheduler_cpu_pct"]) >= 1 for r in groups[1]):
            failures.append((profile, "scheduler overhead"))
        if any(not int(r["passed"]) for r in groups[1]):
            failures.append((profile, "continuity"))

        def pair(metric):
            return [median(float(r[metric]) for r in group) for group in groups]

        old, new = pair("key_p95_ms")
        if new > old + max(5, old * .1):
            failures.append((profile, "typing"))
        old, new = pair("probe_p99_ms")
        if new > old + max(1, old * .1):
            failures.append((profile, "timer"))
        if profile == "local":
            old, new = pair("local_p95_ms")
            if new > old + max(5, old * .1):
                failures.append((profile, "local X11 input"))
        if profile == "single":
            old, new = pair("key_p95_ms")
            old_breaks = sum(bool(int(r["listener_flags"]) or int(r["speaker_faults"])) for r in groups[0])
            if old - new < max(5, old * .1) and old_breaks < 2:
                failures.append((profile, "insufficient benefit under saturation"))
        if profile.endswith("-lan") or profile == "single":
            for scene in (("video_fps",) if profile == "single" else ("video_fps", "panel_fps")):
                old, new = pair(scene)
                if new < old * .95:
                    failures.append((profile, scene))
        print(profile, *(f"{k}={pair(k)}" for k in
                         ("key_p95_ms", "key_p99_ms", "probe_p99_ms", "session_cpu_pct", "video_fps")))
    if failures:
        raise SystemExit(f"Failed checks {failures}")


if __name__ == "__main__":
    if len(sys.argv) == 3:
        rows = [summarize(Path(f"{prefix}-{profile}-{trial}"), version, profile, trial)
                for profile in PROFILES for version, prefix in zip(VERSIONS, sys.argv[1:])
                for trial in range(1, 2 if profile == "local" else 4)]
        with OUTPUT.open("w", encoding="utf-8", newline="") as output:
            fields = list(dict.fromkeys(key for row in rows for key in row))
            writer = csv.DictWriter(output, fieldnames=fields, lineterminator="\n")
            writer.writeheader()
            writer.writerows(rows)
    elif len(sys.argv) != 1:
        raise SystemExit("usage: scheduling.py [OLD_PREFIX NEW_PREFIX]")
    check(read_csv(OUTPUT))
