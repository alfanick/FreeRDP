#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Export paired 72 s AAC fixtures as anonymous per-run rows and check the release gates.

Pass two run directory prefixes, e.g. /tmp/old /tmp/new, for directories
/tmp/old-typical-m1, ..., /tmp/new-udp-m3. Without arguments, check the
published speaker.csv. No recordings, session JSON or host labels are exported.
"""
import csv
import json
import sys
from pathlib import Path
from statistics import median, quantiles

LINKS = ("lan", "wifi", "typical", "weak", "unstable", "udp")
VERSIONS = ("0.6.2", "0.6.3")
OUTPUT = Path(__file__).with_suffix(".csv")


def read_csv(path):
    with path.open(encoding="utf-8") as f:
        return list(csv.DictReader(f))


def summarize(path, version, link, trial):
    session = json.loads((path / "session.json").read_text())
    result = json.loads((path / "continuity.json").read_text())
    if (session["duration"] != 72 or not session["dynamic_quality"] or session["codec"] != 0xa106
            or session["link"] != ("typical" if link == "udp" else link)
            or bool(session["udp_speaker"]) != (link == "udp")
            or session["final"]["codec"] != "Progressive"):
        raise ValueError(f"{path} does not match the test profile")
    graphics = read_csv(path / "graphics.csv")
    samples = read_csv(path / "samples.csv")
    typing = ("busy", "typing", "mixed")
    keys = [float(r["latency_ms"]) for r in samples if r["scene"] in typing]
    events = result["listener"]["events"]
    # A stereo outage typically flags both channels and also a timing jump.
    # One channel measures the duration. All flags in either channel fail the run.
    mutes = [e["length_ms"] for e in events if e["kind"] == "mute" and e["channel"] == "L"]

    def values(metric, scenes):
        return [float(r[metric]) for r in graphics if r["scene"] in scenes]

    def cpu(scenes):
        seconds = values("seconds", scenes)
        return round(sum(t * c for t, c in zip(seconds, values("cpu_pct", scenes))) / sum(seconds), 2)

    return dict(version=version, link=link, run=trial, passed=int(result["passed"]),
                source_flags=len(result["desktop"]["events"]), listener_flags=len(events),
                mute_ms=round(sum(mutes), 3), longest_mute_ms=max(mutes, default=0),
                approximate_start_ms=result["approx_latency_ms"], payload_kbps=result["kbps"],
                speaker_faults=sum(result["speaker_faults"].values()), stalls=len(result["stalls"]),
                keys=len(keys), key_p95_ms=round(quantiles(keys, n=100, method="inclusive")[94], 2),
                worst_burst_p95_ms=max(values("p95_ms", typing)),
                min_exact_pct=min(values("exact_pct", typing)),
                video_fps=median(values("fps", ["video"])),
                panel_fps=median(values("fps", ["video-panel"])),
                video_cpu_pct=cpu(["video"]), key_cpu_pct=cpu(typing),
                session_cpu_pct=cpu((*typing, "video", "video-panel")))


def check(rows):
    failed = []
    for link in LINKS:
        before, after = [[r for r in rows if r["link"] == link and r["version"] == version]
                         for version in VERSIONS]
        if any(sorted(int(r["run"]) for r in group) != [1, 2, 3] for group in (before, after)):
            raise ValueError(f"Missing or duplicate runs for {link}")
        if any(int(r["source_flags"]) for r in before + after):
            failed.append((link, "source"))
        for r in after:
            if not int(r["passed"]) or any(int(r[k]) for k in ("listener_flags", "stalls", "speaker_faults")):
                failed.append((link, r["run"], "continuity"))

        def pair(metric):
            return [median(float(r[metric]) for r in group) for group in (before, after)]

        old, new = pair("key_p95_ms")
        if new > old + max(20, old * .1):
            failed.append((link, "typing"))
        for metric in ("video_cpu_pct", "session_cpu_pct"):
            old, new = pair(metric)
            if new > old * 1.1:
                failed.append((link, metric))
        if link in ("lan", "wifi"):
            for scene in ("video_fps", "panel_fps"):
                old, new = pair(scene)
                if new < old * .95:
                    failed.append((link, scene))
        print(link, *(f"{key}={pair(key)}" for key in
                      ("mute_ms", "key_p95_ms", "video_fps", "panel_fps", "video_cpu_pct",
                       "session_cpu_pct")))
    if failed:
        raise SystemExit(f"Failed checks {failed}")


if __name__ == "__main__":
    if len(sys.argv) == 3:
        rows = [summarize(Path(f"{prefix}-{link}-m{run}"), version, link, run)
                for link in LINKS for version, prefix in zip(VERSIONS, sys.argv[1:])
                for run in range(1, 4)]
        with OUTPUT.open("w", encoding="utf-8", newline="") as f:
            out = csv.DictWriter(f, fieldnames=list(rows[0]), lineterminator="\n")
            out.writeheader()
            out.writerows(rows)
    elif len(sys.argv) != 1:
        raise SystemExit("usage: speaker.py [OLD_PREFIX NEW_PREFIX]")
    check(read_csv(OUTPUT))
