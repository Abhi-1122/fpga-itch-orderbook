#!/usr/bin/env python3
# Writes docs/throughput-{light,dark}.svg, the README chart. No dependencies.
# FPGA and server numbers: results/card/v2-263MHz/nasdaq/metrics.txt; laptop: build/cpu_book bench.
import pathlib

ROWS = [  # label, M events/s, is_fpga
    ("FPGA, Alveo U50 at 262.6 MHz", 258.1, True),
    ("FastBook, laptop i7-12650H core", 34.9, False),
    ("FastBook, server Xeon E5-2640 v4 core", 18.6, False),
    ("RefBook (std::map), laptop core", 11.8, False),
    ("RefBook (std::map), server core", 5.3, False),
]
THEMES = {  # surface, text, muted text, grid, FPGA bar, CPU bar
    "light": ("#ffffff", "#191919", "#666666", "#e6e6e6", "#257de0", "#8c8c8c"),
    "dark": ("#0d1117", "#efefef", "#9c9c9c", "#30363d", "#338ced", "#6e6e6e"),
}
W, LX, X0, X1, TOP, PITCH, BH = 780, 290, 300, 650, 78, 38, 24
scale = (X1 - X0) / 260


def svg(theme):
    bg, text, muted, grid, hi, lo = THEMES[theme]
    h = TOP + PITCH * len(ROWS) + 44
    o = [f'<svg xmlns="http://www.w3.org/2000/svg" width="{W}" height="{h}" viewBox="0 0 {W} {h}" '
         f'font-family="-apple-system, Segoe UI, Helvetica, Arial, sans-serif">',
         f'<rect width="{W}" height="{h}" fill="{bg}"/>',
         f'<text x="16" y="28" font-size="17" font-weight="600" fill="{text}">'
         f'Order book throughput, full NASDAQ day (46.5 M events)</text>',
         f'<text x="16" y="50" font-size="13" fill="{muted}">Million events per second. '
         f'CPU books run on one core. All outputs checked: 0 mismatches.</text>']
    base = TOP + PITCH * len(ROWS)
    for v in range(0, 251, 50):
        x = X0 + v * scale
        o.append(f'<line x1="{x:.1f}" y1="{TOP - 8}" x2="{x:.1f}" y2="{base}" stroke="{grid}" stroke-width="1"/>')
        o.append(f'<text x="{x:.1f}" y="{base + 18}" font-size="12" fill="{muted}" text-anchor="middle">{v}</text>')
    for i, (label, v, fpga) in enumerate(ROWS):
        y = TOP + i * PITCH
        x2 = X0 + v * scale
        r = min(4, (x2 - X0) / 2)  # rounded data end, square at the baseline
        o.append(f'<path d="M{X0},{y} H{x2 - r:.1f} Q{x2:.1f},{y} {x2:.1f},{y + r} V{y + BH - r} '
                 f'Q{x2:.1f},{y + BH} {x2 - r:.1f},{y + BH} H{X0} Z" fill="{hi if fpga else lo}"/>')
        weight = ' font-weight="600"' if fpga else ''
        o.append(f'<text x="{LX}" y="{y + 17}" font-size="13" fill="{text}" text-anchor="end"{weight}>{label}</text>')
        o.append(f'<text x="{x2 + 8:.1f}" y="{y + 17}" font-size="13" fill="{text}"{weight}>{v:g}</text>')
    o.append('</svg>')
    return "\n".join(o) + "\n"


out = pathlib.Path(__file__).resolve().parent.parent / "docs"
for t in THEMES:
    (out / f"throughput-{t}.svg").write_text(svg(t))
