#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Rebuild the documentation charts with Python 3, using only the adjacent CSVs."""
import csv
from html import escape
from pathlib import Path
from statistics import median

ROOT = Path(__file__).resolve().parent
INK, SOFT, ORANGE, GRAY = "#21221e", "#565750", "#df461c", "#777971"


def values(group, link, scene, metric):
    if group == "speaker":
        with (ROOT / "speaker.csv").open(encoding="utf-8") as f:
            rows = [row for row in csv.DictReader(f) if row["link"] == link]
        return [median(float(row[metric]) for row in rows if row["version"] == v)
                for v in ("0.6.2", "0.6.3")]
    result = []
    for version in ("base", "new"):
        source = group if group in ("matrix", "cursor") else "extra"
        with (ROOT / f"{source}_{version}.csv").open(encoding="utf-8") as f:
            runs = [float(r[metric]) for r in csv.DictReader(f)
                    if r["link"] == link and r["scene"] == scene
                    and (group == "matrix" or r["run"] == group)]
        expected = 3 if group == "matrix" and link in ("lan", "wifi", "typical", "weak") else 1
        if len(runs) != expected:
            raise ValueError((group, link, scene, metric, len(runs)))
        result.append(median(runs))
    return result


def chart(name, title, subtitle, panels, group="matrix"):
    """Two aligned zero-based panels. Each row has directly labeled before/after values."""
    height = 216 + 72 * len(panels[0][-1])
    svg = [f'<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 960 {height}" '
           f'width="960" height="{height}" role="img" aria-labelledby="head desc">',
           f'<title id="head">{escape(title)}</title><desc id="desc">{escape(subtitle)}</desc>',
           '<rect width="100%" height="100%" fill="#faf9f3" rx="16"/>',
           '<g font-family="DejaVu Sans, sans-serif">']

    def text(x, y, message, size=16, weight=400, fill=INK, anchor="start"):
        svg.append(f'<text x="{x}" y="{y}" font-size="{size}" font-weight="{weight}" '
                   f'text-anchor="{anchor}" fill="{fill}">{escape(message)}</text>')

    text(30, 42, title, 26, 700)
    text(30, 74, subtitle, 16, fill=SOFT)
    old, new = ("0.6.2", "0.6.3") if group == "speaker" else ("0.5.2", "0.6.0 staging")
    for x, label, color in ((645, old, GRAY), (752, new, ORANGE)):
        svg.append(f'<rect x="{x}" y="28" width="21" height="12" fill="{color}" rx="2"/>')
        text(x + 29, 40, label, 16, 700)
    for j, (heading, metric, maximum, digits, rows) in enumerate(panels):
        origin = 30 + j * 468
        start = origin + 100
        text(origin, 126, heading, 18, 700)
        for k in range(3):
            x = start + 127 * k
            svg.append(f'<path d="M{x} 148 V{height-44}" stroke="#d9d9cf"/>')
            text(x, height - 20, f"{k * maximum / 2:g}", 14, fill=SOFT, anchor="middle")
        for i, (label, link, scene) in enumerate(rows):
            y = 158 + i * 72
            text(origin, y + 23, label, 16)
            for k, value in enumerate(values(group, link, scene, metric)):
                if metric == "down_kbytes":
                    value /= 1000
                if not 0 <= value <= maximum:
                    raise ValueError((link, scene, value))
                length = round(254 * value / maximum, 2)
                color = GRAY if k == 0 else ORANGE
                top = y + k * 23
                svg.append(f'<rect x="{start}" y="{top}" width="{length}" height="14" '
                           f'rx="2" fill="{color}"/>')
                text(start + length + 7, top + 13, f"{value:,.{digits}f}", 15, 700 if k else 400)
    (ROOT / f"{name}.svg").write_text("\n".join(svg + ['</g></svg>', '']), encoding="utf-8")


def typing(link):
    return [(label, link, scene) for label, scene in
            [("Editor", "typing"), ("Mixed", "mixed"), ("Busy", "busy")]]


def profiles(scene):
    return [(label, link, scene) for label, link in
            [("30 Mbps", "good"), ("8 Mbps", "typical"), ("2 Mbps", "weak")]]


chart("typing", "Time to see a keystroke", "95th percentile in milliseconds · 32 keys per trial · shorter is faster", [
    ("8 Mbps  /  150 ms round trip", "p95_ms", 2000, 0, typing("typical")),
    ("2 Mbps  /  300 ms round trip", "p95_ms", 2000, 0, typing("weak"))])
chart("traffic", "Typing beside an animated pane",
      "The same 32 characters in every trial · exactness checked 400 ms after the last echo", [
          ("Exact character cells (%)", "exact_pct", 100, 1, profiles("busy")),
          ("Data sent to client (MB)", "down_kbytes", 7, 2, profiles("busy"))])
chart("motion", "Video cadence and delay",
      "Five seconds of synthetic motion · higher frame rate and lower age are better", [
          ("Visible frames per second", "fps", 32, 1, profiles("video")),
          ("Frame age at p95 (ms)", "p95_ms", 1600, 0, profiles("video"))])
chart("settled", "How video settles",
      "Fresh connections · synthetic video · a 15 fps target during sustained motion", [
          ("Seconds 2–15 (fps)", "fps", 32, 1, profiles("video")),
          ("Final five seconds (fps)", "final5_fps", 32, 1, profiles("video"))], "cold")
pointer = [(f"{rate}M {label}", link, scene)
           for link, rate in (("typical", "8"), ("weak", "2"))
           for scene, label in (("busy", "pane"), ("video", "video"))]
chart("cursor", "Cursor response under load",
      "60 moves per second · 8 Mbps at 150 ms RTT and 2 Mbps at 300 ms RTT · one run each", [
          ("Input to visible position at p95 (ms)", "p95_ms", 2000, 0, pointer),
          ("Visible positions per second", "fps", 40, 1, pointer)], "cursor")
cpu = [(label, loc, "busy") for label, loc in
       [("LAN", "lan"), ("Wi-Fi", "wifi"), ("8 Mbps", "typical"), ("2 Mbps", "weak")]]
chart("cpu", "CPU used by the whole server",
      "Simultaneous pairs · 100% is one core · includes capture, encoding and transport", [
          ("Typing beside animation (%)", "cpu_pct", 40, 1, cpu),
          ("Synthetic video (%)", "cpu_pct", 140, 1, [(a, b, "video") for a, b, _ in cpu])], "paired")

speaker = [(label, link, None) for label, link in (
    ("LAN", "lan"), ("Wi-Fi", "wifi"), ("8 Mbps", "typical"), ("2 Mbps", "weak"),
    ("Variable", "unstable"), ("8 Mbps UDP", "udp"))]
chart("speaker", "Music while typing",
      "Median of three 72 s sessions per profile · measured at the receiving client", [
          ("Time muted during music (ms)", "mute_ms", 1600, 1, speaker),
          ("Key to visible glyph at p95 (ms)", "key_p95_ms", 500, 0, speaker)], "speaker")
