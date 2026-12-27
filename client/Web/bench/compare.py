#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Collect completed trials. The manifest also records failed attempts."""

import csv
import json
import sys
from pathlib import Path
from statistics import median

LINKS = ("lan", "5g", "unstable")
CLIENTS = ("xfreerdp", "viewer", "viewer-ws", "stream", "auto", "websocket")
SCENES = ("mixed", "scroll", "video", "image")


def read(path):
    with path.open(newline="") as file:
        return list(csv.DictReader(file))


def collect(out, manifest, destination):
    rows = []
    for link in LINKS:
        for i in range(1, 4):
            stem = out / "native" / f"{link}-{i}"
            data = read(stem.with_suffix(".csv")) + read(stem.with_name(stem.name + "-image.csv"))
            assert [r["scene"] for r in data] == list(SCENES), stem
            for r in data:
                rows.append(dict(client="xfreerdp", trial=str(i), **r))
    fields = list(rows[0]) + [
        "down_mbps",
        "up_mbps",
        "client_bridge_pct",
        "rss_sum_mib",
        "launch_to_send_s",
    ]
    for line in manifest.read_text().splitlines():
        mode, link, trial, rc, *_ = line.split()
        if rc != "rc=0":
            print("Incomplete", mode, link, trial, file=sys.stderr)
            continue
        stem = out / "results" / f"{mode}-{link}-{trial}"
        data = read(stem.with_suffix(".csv"))
        costs = {}
        for entry in stem.with_suffix(".log").read_text(errors="replace").splitlines():
            if entry.startswith("browser {"):
                sample = json.loads(entry[8:])
                costs[sample.pop("scene")] = sample
        assert [r["scene"] for r in data] == list(SCENES), stem
        for r in data:
            assert r["link"] == link
            assert r["transport"] == ("UDP" if mode == "auto" else "TCP"), stem
            r.update(client=mode, trial=trial, **costs[r["scene"]])
            rows.append(r)
    for r in rows:
        for direction in ("up", "down"):
            r[direction + "_mbps"] = round(
                float(r[direction + "_kbytes"]) * 0.008 / float(r["seconds"]), 3
            )
    with destination.open("w", newline="") as fp:
        writer = csv.DictWriter(fp, fieldnames=fields, lineterminator="\n")
        writer.writeheader()
        writer.writerows(
            sorted(
                rows,
                key=lambda r: (
                    LINKS.index(r["link"]),
                    CLIENTS.index(r["client"]),
                    r["trial"],
                    SCENES.index(r["scene"]),
                ),
            )
        )


def summary(rows):
    print(
        "| Link | Client | Runs | Type p50 / p95 ms | Scroll FPS | Video FPS | Video Mbit/s | Image dB |"
    )
    print("|---|---|---:|---:|---:|---:|---:|---:|")
    for link in LINKS:
        for client in CLIENTS:
            group = [r for r in rows if r["link"] == link and r["client"] == client]
            if not group:
                continue

            def stat(scene, field, digits=1):
                values = [float(r[field]) for r in group if r["scene"] == scene and r[field]]
                return f"{median(values):.{digits}f}" if values else "–"

            print(
                f"| {link} | {client} | {len(group) // 4} | "
                f"{stat('mixed', 'p50_ms', 0)} / {stat('mixed', 'p95_ms', 0)} | "
                f"{stat('scroll', 'fps')} | {stat('video', 'fps')} | "
                f"{stat('video', 'down_mbps')} | {stat('image', 'psnr_final')} |"
            )


if __name__ == "__main__":
    path = Path(__file__).with_name("results.csv")
    if len(sys.argv) == 4:
        root, manifest, path = map(Path, sys.argv[1:])
        collect(root, manifest, path)
    elif len(sys.argv) != 1:
        sys.exit("usage: compare.py [build-web manifest.txt output.csv]")
    summary(read(path))
