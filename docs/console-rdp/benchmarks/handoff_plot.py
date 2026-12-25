#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Rebuild handoff.svg, optionally refreshing the source CSV from two handoff tests."""

import csv
from pathlib import Path
import sys

HERE = Path(__file__).resolve().parent
DATA = HERE / "handoff.csv"
RUNS = ("Before fix", "With fix")
INK, SOFT, ORANGE = "#21221e", "#565750", "#df461c"


def collect(paths):
    samples = []
    for name, path in zip(RUNS, paths, strict=True):
        with (Path(path) / "handoff.csv").open() as stream:
            for row in csv.DictReader(stream):
                if 0 <= float(row["time_s"]) <= 35 and row["exact_pct"]:
                    samples.append((name, row["time_s"], row["exact_pct"]))
    with DATA.open("w", newline="") as stream:
        writer = csv.writer(stream, lineterminator="\n")
        writer.writerow(["run", "seconds_after_switch", "sampled_exact_pct"])
        writer.writerows(samples)


def chart():
    with DATA.open() as stream:
        rows = list(csv.DictReader(stream))
    svg = [
        '<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1000 400" role="img" '
        'aria-labelledby="title desc" font-family="system-ui,sans-serif" font-size="16">',
        '<title id="title">Stationary editor detail after the network improves</title>',
        '<desc id="desc">The updated server restores exact editor pixels while the adjacent '
        'pane scrolls. Previously the editor stayed soft even after scrolling stopped.</desc>',
        '<rect width="1000" height="400" fill="#faf9f5" rx="14"/>',
    ]

    def label(x, y, message, color=SOFT, anchor="start", size=16, weight=400):
        svg.append(f'<text x="{x}" y="{y}" font-size="{size}" font-weight="{weight}" '
                   f'text-anchor="{anchor}" fill="{color}">{message}</text>')

    label(32, 43, "Editor pixels matching the source", INK, size=26, weight=700)
    label(32, 74, "4K session · 100 Mbps ceiling · Measured at the client")
    svg.append('<rect x="824" y="105" width="122" height="210" fill="#ebeae4"/>')
    for tick in range(0, 101, 25):
        y = 315 - 2.1 * tick
        label(78, y + 5, f"{tick}%", anchor="end")
        svg.append(f'<path d="M92 {y}H946" stroke="#d3d2ca"/>')
    for sec in range(0, 36, 5):
        label(92 + 24.4 * sec, 343, f"{sec}", anchor="middle")
    label(519, 380, "Seconds since the link improved", INK, anchor="middle")
    label(885, 90, "Scroll stops", anchor="middle", size=14)
    for i, run in enumerate(RUNS):
        color = (SOFT, ORANGE)[i]
        x = 675 + i * 160
        dash = ' stroke-dasharray="7 4"' if not i else ""
        svg.append(f'<path d="M{x} 40h32" stroke="{color}" stroke-width="4"{dash}/>')
        label(x + 40, 46, run, INK, weight=600)
        points = [(float(r["seconds_after_switch"]), float(r["sampled_exact_pct"]))
                  for r in rows if r["run"] == run]
        if len(points) < 40 or points[0][0] > 1 or points[-1][0] < 34:
            raise ValueError(f"Incomplete trace for {run}")
        line = " ".join(f"{92 + 24.4 * t:.1f},{315 - 2.1 * p:.1f}" for t, p in points)
        svg.append(f'<polyline fill="none" stroke="{color}" stroke-width="4"{dash} '
                   f'stroke-linejoin="round" points="{line}"/>')
    (HERE / "handoff.svg").write_text("\n".join([*svg, "</svg>", ""]))


if __name__ == "__main__":
    if len(sys.argv) == 3:
        collect(sys.argv[1:])
    elif len(sys.argv) != 1:
        sys.exit("Usage: handoff_plot.py [BEFORE_DIR AFTER_DIR]")
    chart()
