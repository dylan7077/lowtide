"""Render the README benchmark charts (light + dark) from bench/results/*.jsonl."""
import json
import os
import statistics as st

import matplotlib

matplotlib.use("Agg")
import matplotlib.pyplot as plt  # noqa: E402

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "..", "docs", "img")

runs = [json.loads(l) for l in open(os.path.join(HERE, "results", "results.jsonl")) if l.startswith("{")]
SHORT = {"lowtide": "lowtide", "GrumpyScreen (COSMOS 26.10.1)": "GrumpyScreen\n(COSMOS stock)",
         "GrumpyScreen (latest, f71bdb6)": "GrumpyScreen\n(latest build)"}


def p50(xs):
    xs = [x for x in xs if x >= 0]
    return st.median(xs) if xs else float("nan")


metrics = [
    ("Memory", "MB, resident (excl. framebuffer)", lambda r: (r["idle"]["anon_kb"] + r["idle"]["file_kb"]) / 1024, "{:.2f}"),
    ("CPU at idle", "% of one core", lambda r: r["idle"]["cpu_pct"], "{:.1f}"),
    ("Tap to screen change", "ms, median of 30 taps", lambda r: p50(r["latency_ms"]), "{:.0f}"),
    ("Cold start to first frame", "ms, median of 5", lambda r: p50(r["startup_ms"]), "{:.0f}"),
    ("Binary size", "MB on disk", lambda r: r["binary_bytes"] / 1048576, "{:.2f}"),
]

THEMES = {
    "light": dict(bg="#ffffff", ink="#1f2328", muted="#656d76", grid="#d0d7de", hero="#1f2328", other="#afb8c1"),
    "dark": dict(bg="#0d1117", ink="#e6edf3", muted="#8b949e", grid="#30363d", hero="#e6edf3", other="#484f58"),
}

for theme, c in THEMES.items():
    plt.rcParams.update({"font.family": "DejaVu Sans", "font.size": 10})
    fig, axes = plt.subplots(len(metrics), 1, figsize=(7.2, 1.18 * len(metrics) + 0.3), facecolor=c["bg"])
    names = [SHORT.get(r["name"], r["name"]) for r in runs]
    for ax, (title, unit, fn, fmt) in zip(axes, metrics):
        vals = [fn(r) for r in runs]
        colors = [c["hero"] if r["name"] == "lowtide" else c["other"] for r in runs]
        y = list(range(len(runs)))[::-1]
        ax.barh(y, vals, height=0.62, color=colors, edgecolor=c["bg"], linewidth=2)
        vmax = max(v for v in vals if v == v) or 1
        for yi, v, r in zip(y, vals, runs):
            ax.text(v + vmax * 0.015, yi, fmt.format(v), va="center", ha="left", color=c["ink"],
                    fontsize=9.5, fontweight="bold" if r["name"] == "lowtide" else "normal")
        ax.set_yticks(y)
        ax.set_yticklabels(names, color=c["ink"], fontsize=8.5, linespacing=0.95)
        ax.set_xlim(0, vmax * 1.22)
        ax.set_facecolor(c["bg"])
        for s in ("top", "right", "left"):
            ax.spines[s].set_visible(False)
        ax.spines["bottom"].set_color(c["grid"])
        ax.tick_params(axis="x", colors=c["muted"], labelsize=8)
        ax.tick_params(axis="y", length=0)
        ax.set_title(f"{title}  ", loc="left", color=c["ink"], fontsize=10.5, fontweight="bold", pad=4)
        ax.text(1.0, 1.04, unit + " (lower is better)", transform=ax.transAxes, ha="right", va="bottom",
                color=c["muted"], fontsize=8)
    fig.tight_layout(h_pad=1.1)
    path = os.path.join(OUT, f"bench-{theme}.svg")
    fig.savefig(path, facecolor=c["bg"])
    fig.savefig(path.replace(".svg", ".png"), facecolor=c["bg"], dpi=160)
    plt.close(fig)
    print("wrote", path)

# render throughput of lowtide itself
bench = [json.loads(l) for l in open(os.path.join(HERE, "results", "lowtide-bench.jsonl")) if l.startswith("{")]
if bench:
    keys = ["render_ms", "full_frame_ms", "anim_frame_ms", "menu_frame_ms", "fps_full", "fps_anim"]
    print({k: round(st.median(b[k] for b in bench), 2) for k in keys})
