#!/usr/bin/env python3
# SPDX-License-Identifier: Apache-2.0
"""Rebuild scheduling.svg from the paired, anonymous scheduling.csv."""
from html import escape
from statistics import median

from scheduling import OUTPUT, VERSIONS, check, read_csv

INK, SOFT, ORANGE, GRAY = "#21221e", "#565750", "#df461c", "#777971"
PROFILES = (
    ("clean-lan", "All CPUs on LAN", "No added load"),
    ("loaded-lan", "Two CPUs on LAN", "2 competing tasks"),
    ("single", "One CPU on LAN", "4 competing tasks"),
    ("loaded-typical", "Two CPUs at 8 Mbps", "2 competing tasks · 150 ms RTT"),
)


def chart(rows):
    title = "Console RDP under CPU load"
    subtitle = "Median of three sessions per version and profile · Same Linux client throughout"
    data = {(profile, version): [r for r in rows if r["profile"] == profile and r["version"] == version]
            for profile, _, _ in PROFILES for version in VERSIONS}
    tests = [r for group in data.values() for r in group]
    clean = sum(not any(int(r[k]) for k in ("listener_flags", "source_flags", "speaker_faults"))
                for r in tests)
    payload = [float(r["payload_kbps"]) for r in tests]
    audio = (f"{clean} of {len(tests)} sessions had no detected interruptions"
             f" · {min(payload):.1f}–{max(payload):.1f} kbps average payload")
    svg = ['<svg xmlns="http://www.w3.org/2000/svg" viewBox="0 0 1060 544" width="1060" height="544"'
           ' role="img" aria-labelledby="title desc">',
           f'<title id="title">{title}</title><desc id="desc">{subtitle}. {audio}</desc>',
           '<rect width="100%" height="100%" fill="#faf9f3" rx="16"/>',
           '<g font-family="DejaVu Sans, sans-serif">']

    def text(x, y, message, size=16, weight=400, color=INK, anchor="start"):
        svg.append(f'<text x="{x}" y="{y}" font-size="{size}" font-weight="{weight}" '
                   f'text-anchor="{anchor}" fill="{color}">{escape(message)}</text>')

    text(32, 44, title, 27, 700)
    text(32, 76, subtitle, color=SOFT)
    for i, version in enumerate(VERSIONS):
        x = 797 + 125 * i
        color = (GRAY, ORANGE)[i]
        svg.append(f'<rect x="{x}" y="31" width="21" height="13" rx="2" fill="{color}"/>')
        text(x + 30, 44, version, weight=700)
    text(32, 128, "Server and link", 18, 700)
    for i, (_, label, note) in enumerate(PROFILES):
        y = 179 + i * 76
        text(32, y, label, 17, 700)
        text(32, y + 23, note, 14, color=SOFT)

    panels = ((295, "Key-to-pixel p95 (ms) ↓", "key_p95_ms", 200),
              (679, "Movie playback (FPS) ↑", "video_fps", 32))
    for left, heading, metric, maximum in panels:
        text(left, 128, heading, 18, 700)
        for i in range(3):
            x = left + i * 140
            svg.append(f'<path d="M{x} 149 V449" stroke="#d9d9cf"/>')
            text(x, 470, f"{maximum * i / 2:g}", 14, color=SOFT, anchor="middle")
        for i, (profile, _, _) in enumerate(PROFILES):
            for j, version in enumerate(VERSIONS):
                value = median(float(r[metric]) for r in data[profile, version])
                if not 0 <= value <= maximum:
                    raise ValueError((metric, profile, version, value))
                length = round(280 * value / maximum, 2)
                y = 164 + i * 76 + j * 24
                color = (GRAY, ORANGE)[j]
                svg.append(f'<rect x="{left}" y="{y}" width="{length}" height="15" rx="2" fill="{color}"/>')
                text(left + length + 8, y + 13, f"{value:.1f}", 15, 700 if j else 400)
    svg.append('<path d="M32 492 H1028" stroke="#d9d9cf"/>')
    text(32, 523, "AAC playback", weight=700)
    text(185, 523, audio, color=SOFT)
    return "\n".join(svg + ["</g></svg>", ""])


if __name__ == "__main__":
    rows = read_csv(OUTPUT)
    check(rows)
    OUTPUT.with_suffix(".svg").write_text(chart(rows), encoding="utf-8")
