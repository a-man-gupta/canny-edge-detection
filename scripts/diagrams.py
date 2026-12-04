#!/usr/bin/env python3
"""Explanatory figures for the report (no measurements): writes report/fig_*.pdf.

    python3 scripts/diagrams.py
"""
import pathlib
from collections import defaultdict
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt
from matplotlib.patches import Rectangle, FancyArrowPatch

OUT = pathlib.Path(__file__).resolve().parent.parent / "report"
OUT.mkdir(exist_ok=True)
plt.rcParams.update({"font.size": 8, "font.family": "DejaVu Sans", "pdf.fonttype": 42})
BLUE, GREEN, PURPLE, ORANGE, GRAY, RED = "#2f6fde", "#2a9d63", "#7b4fd0", "#d9822b", "#6b7280", "#d64545"
FILL = {BLUE: "#dce8fb", GREEN: "#d8f0e3", PURPLE: "#e9e1f8", ORANGE: "#fdebd3", GRAY: "#eef0f3", RED: "#fde2e1"}


def box(ax, x, y, w, h, color, text="", size=8, bold=False):
    ax.add_patch(Rectangle((x, y), w, h, fc=FILL[color], ec=color, lw=1))
    if text:
        ax.text(x + w / 2, y + h / 2, text, ha="center", va="center", fontsize=size,
                fontweight="bold" if bold else "normal", color="#111827")


def arrow(ax, x0, y0, x1, y1):
    ax.add_patch(FancyArrowPatch((x0, y0), (x1, y1), arrowstyle="-|>", mutation_scale=8, lw=1, color=GRAY))


def save(fig, name):
    fig.savefig(OUT / name, bbox_inches="tight", pad_inches=0.02)
    plt.close(fig)


# ---------------------------------------------------------------- 1. pipeline overview
def pipeline():
    fig, ax = plt.subplots(figsize=(7.1, 1.45))
    ax.set_xlim(0, 112); ax.set_ylim(0, 22); ax.axis("off")
    box(ax, 0, 6, 12, 10, GRAY, "8-bit image\n3840 x 2160", size=7)
    arrow(ax, 12, 11, 14.5, 11)
    ax.add_patch(Rectangle((14.5, 1), 56, 20, fc="white", ec=GRAY, lw=0.8, ls="--"))
    ax.text(42.5, 18.6, "Phase 1 (OpenMP static): one worker runs a whole 64 x 320 tile", ha="center", fontsize=7, color=GRAY)
    box(ax, 16.5, 6, 16, 10, BLUE, "Gaussian 5x5\n12 blurred rows", size=7)
    arrow(ax, 32.5, 11, 35, 11)
    box(ax, 35, 6, 16, 10, GREEN, "Sobel 3x3\n10 rows M, Gx, Gy", size=7)
    arrow(ax, 51, 11, 53.5, 11)
    box(ax, 53.5, 6, 15.5, 10, PURPLE, "NMS + threshold\n8 label rows", size=7)
    ax.text(42.5, 2.6, "intermediate rows stay in the worker's own buffers (L1/L2); 8 passes per tile", ha="center", fontsize=6.5, color=GRAY)
    arrow(ax, 70.5, 11, 73, 11)
    box(ax, 73, 6, 10, 10, GRAY, "labels\n0 / 1 / 2", size=7)
    arrow(ax, 83, 11, 85.5, 11)
    box(ax, 85.5, 6, 14, 10, ORANGE, "Hysteresis\nslabs + seams", size=7)
    ax.text(92.5, 18.6, "Phase 2 (dynamic)", ha="center", fontsize=7, color=GRAY)
    arrow(ax, 99.5, 11, 102, 11)
    box(ax, 102, 6, 10, 10, GRAY, "edges\n0 / 255", size=7)
    save(fig, "fig_pipeline.pdf")


# ---------------------------------------------------------------- 2. shifted loads (horizontal pass)
def shifted_loads():
    fig, ax = plt.subplots(figsize=(3.45, 2.25))
    ax.set_xlim(-4.6, 10.2); ax.set_ylim(-0.6, 8.2); ax.axis("off")
    pixels = [38, 33, 31, 31, 33, 40, 52, 61, 64, 60, 55, 49]
    ax.text(-4.5, 7.0, "row in\nmemory", fontsize=7, color=GRAY, va="center")
    for i, v in enumerate(pixels[:12]):
        if i - 2 < 10: box(ax, i - 2, 6.5, 1, 1, GRAY, str(v), size=7)
    ax.text(0.5, 7.85, "p", ha="center", fontsize=8, fontweight="bold", color=RED)
    ax.annotate("", (0.5, 7.5), (0.5, 7.75), arrowprops=dict(arrowstyle="-|>", color=RED, lw=0.8))
    names = ["load p-2", "load p-1", "load p", "load p+1", "load p+2"]
    colors = [ORANGE, GREEN, BLUE, GREEN, ORANGE]
    for r, (n, c) in enumerate(zip(names, colors)):
        y = 5.0 - r * 1.05
        ax.text(-4.5, y + 0.45, n, fontsize=7.5, va="center")
        for lane in range(8):
            box(ax, lane, y, 1, 0.9, c, str(pixels[lane + r]), size=7)
    ax.add_patch(Rectangle((-0.06, 0.75), 1.12, 5.2, fill=False, ec=RED, lw=1.3))
    for lane in range(8):
        ax.text(lane + 0.5, 0.35, f"x{lane}" if lane else "x", ha="center", fontsize=6.5, color=GRAY)
    ax.text(4.0, -0.35, "lanes (16 per ymm register; 8 shown)", ha="center", fontsize=7, color=GRAY)
    save(fig, "fig_shifted_loads.pdf")


# ---------------------------------------------------------------- 3. rows per pass, working backwards
def passes():
    fig, ax = plt.subplots(figsize=(3.45, 2.2))
    ax.set_xlim(0, 30); ax.set_ylim(-1.5, 21); ax.axis("off")
    cols = [(1, 12, BLUE, "blurred"), (11, 10, GREEN, "Sobel"), (21, 8, PURPLE, "labels")]
    for x0, n, c, name in cols:
        top = 19 - (12 - n) / 2 * 1.4
        for i in range(n):
            box(ax, x0, top - (i + 1) * 1.4, 7, 1.25, c)
        ax.text(x0 + 3.5, 19.6, f"{n} {name}", ha="center", fontsize=8, fontweight="bold", color=c)
    # next pass: last 4 blurred rows reused
    for i in range(8, 12):
        ax.add_patch(Rectangle((1, 19 - (i + 1) * 1.4), 7, 1.25, fc="none", ec=RED, lw=1.2))
    ax.text(4.5, 0.0, "bottom 4 rows are\nreused by the next pass", ha="center", fontsize=6.8, color=RED, va="top")
    arrow(ax, 8.3, 11, 10.7, 11); arrow(ax, 18.3, 11, 20.7, 11)
    ax.text(9.5, 12.2, "3x3", ha="center", fontsize=6.5, color=GRAY)
    ax.text(19.5, 12.2, "1 nbr", ha="center", fontsize=6.5, color=GRAY)
    save(fig, "fig_passes.pdf")


# ---------------------------------------------------------------- 4. L1 sets x ways, one row = one way
def lines(start, nbytes):
    return list(range(start // 64, (start + nbytes - 1) // 64 + 1))


def cache_rows():
    rows = []
    for j in range(12):
        rows.append((f"B{j}", BLUE, [l % 64 for l in lines(j * 960, 708)]))
    for p, (name, c) in enumerate([("M", PURPLE), ("X", GREEN), ("Y", ORANGE)]):
        for r in range(10):
            rows.append((f"{name}{r}", c, [l % 64 for l in lines(68 * 960 + (p * 10 + r) * 960, 704)]))
    return rows


def cache():
    rows = cache_rows()
    used, placed = set(), []
    for lab, c, sets in rows:            # each row takes ONE way in every set it touches
        k = 0
        while any((s, k) in used for s in sets): k += 1
        for s in sets: used.add((s, k))
        placed.append((lab, c, sets, k))
    per_set = defaultdict(int)
    for _, _, sets, _ in placed:
        for s in sets: per_set[s] += 1
    top = max(k for *_, k in placed) + 1
    fig, axes = plt.subplots(2, 1, figsize=(7.1, 3.55))
    for band, ax in enumerate(axes):
        for s in range(32):
            for k in range(8):
                ax.add_patch(Rectangle((s, k), 1, 1, fill=False, ec="#d4d9e1", lw=0.4))
            ax.text(s + 0.5, -0.55, str(band * 32 + s), ha="center", fontsize=5.5, color=GRAY)
            n = per_set[band * 32 + s]
            ax.text(s + 0.5, top + 0.35, str(n), ha="center", fontsize=5.5, color=RED if n > 8 else GRAY,
                    fontweight="bold" if n > 8 else "normal")
        ax.add_patch(Rectangle((0, 0), 32, 8, fill=False, ec="#4b5563", lw=0.9))
        for lab, c, sets, k in placed:
            for s in sets:
                if s // 32 != band: continue
                over = k >= 8
                ax.add_patch(Rectangle((s % 32 + 0.05, k + 0.05), 0.9, 0.9, fc=FILL[RED] if over else FILL[c],
                                       ec=RED if over else c, lw=0.6))
                ax.text(s % 32 + 0.5, k + 0.5, lab, ha="center", va="center", fontsize=4.2,
                        color=RED if over else "#111827")
        ax.set_xlim(-0.8, 32.2); ax.set_ylim(-1.1, top + 0.9); ax.axis("off")
        ax.text(-0.5, 4, "8 ways", rotation=90, ha="center", va="center", fontsize=6.5, color=GRAY)
        ax.text(-0.5, top + 0.35, "lines", ha="right", va="center", fontsize=5.5, color=GRAY)
    save(fig, "fig_cache.pdf")
    n = sum(len(s) for _, _, s, _ in placed)
    over_rows = [lab for lab, _, _, k in placed if k >= 8]
    print("cache:", n, "lines, max/set", max(per_set.values()), "lines over", sum(max(0, v - 8) for v in per_set.values()),
          "sets", sorted(s for s, v in per_set.items() if v > 8), "rows without a way", over_rows)




# ---------------------------------------------------------------- 5. input and edge map (needs the frame output)
def edges_figure():
    import numpy as np
    root = OUT.parent
    src, out = root / "inputs" / "earth-1920x1080.raw", root / "results" / "edges-earth-1920x1080.raw"
    if not out.exists():
        print("skip edges figure: run build/canny_frame.x 1920 1080 8 3 inputs/earth-1920x1080.raw", out); return
    crop = (slice(270, 810), slice(160, 1120))   # left limb of the Earth: planet edge + cloud bands
    a = np.fromfile(str(src), np.uint8).reshape(1080, 1920)[crop]
    e = np.fromfile(str(out), np.uint8).reshape(1080, 1920)[crop]
    fig, ax = plt.subplots(1, 2, figsize=(3.45, 1.0))
    ax[0].imshow(a, cmap="gray", vmin=0, vmax=255, interpolation="none")
    ax[1].imshow(255 - e, cmap="gray", vmin=0, vmax=255, interpolation="none")
    for x in ax: x.axis("off")
    fig.subplots_adjust(wspace=0.03, left=0, right=1, top=1, bottom=0)
    fig.savefig(OUT / "fig_edges.pdf", dpi=600, bbox_inches="tight", pad_inches=0.01)
    plt.close(fig)


# ---------------------------------------------------------------- 6. port schedule: 1 group vs 4 groups (no bubbles)
def schedule():
    def run(groups):
        ops = []   # (name, kind, deps, group)
        for g in range(groups):
            b = len(ops)
            ops += [("add", "a", [], g), ("add", "a", [], g), ("mul", "m", [], g),     # pair x-1+x+1, pair x-2+x+2, centre*c0
                    ("mul", "m", [b], g), ("mul", "m", [b + 1], g),                     # pairs * c1, c2
                    ("add", "a", [b + 2, b + 3], g), ("add", "a", [b + 5, b + 4], g)]   # sum
        lat = {"a": 1, "m": 5}
        done, slots, t = {}, [], 0
        while len(done) < len(ops):
            free = {"p0": True, "p1": True, "p5": True}
            ready = [i for i, o in enumerate(ops) if i not in done and all(d in done and done[d] <= t for d in o[2])]
            ready.sort(key=lambda i: (ops[i][1] != "m", i))            # multiplies first
            for i in ready:
                ports = ["p0", "p1"] if ops[i][1] == "m" else ["p5", "p0", "p1"]
                for p in ports:
                    if free[p]:
                        free[p] = False; done[i] = t + lat[ops[i][1]]; slots.append((t, p, ops[i][1], ops[i][3])); break
            t += 1
        return slots, max(done.values())
    fig, axes = plt.subplots(2, 1, figsize=(3.45, 1.75), sharex=True)
    gc = [BLUE, GREEN, PURPLE, ORANGE]
    for ax, groups in zip(axes, [1, 4]):
        slots, end = run(groups)
        for t, p, kind, g in slots:
            y = {"p0": 2, "p1": 1, "p5": 0}[p]
            ax.add_patch(Rectangle((t + 0.05, y + 0.1), 0.9, 0.8, fc=FILL[gc[g]], ec=gc[g], lw=0.7))
            ax.text(t + 0.5, y + 0.5, "M" if kind == "m" else "+", ha="center", va="center", fontsize=6)
        busy = len(slots)
        ax.set_yticks([0.5, 1.5, 2.5]); ax.set_yticklabels(["port 5", "port 1", "port 0"], fontsize=6.5)
        ax.set_xlim(0, 13); ax.set_ylim(0, 3)
        ax.set_title(f"{groups} group{'s' if groups > 1 else ''} of 16 pixels: {7 * groups} ops, done in {end} cycles "
                     f"({100 * busy / (3 * end):.0f}% of port slots used)", fontsize=6.5, loc="left")
        ax.tick_params(length=0); ax.grid(False)
        for s in ax.spines.values(): s.set_visible(False)
    axes[1].set_xticks(range(0, 14, 2)); axes[1].set_xlabel("cycle", fontsize=7)
    fig.tight_layout(h_pad=0.4)
    save(fig, "fig_schedule.pdf")


# ---------------------------------------------------------------- 7. lines per set: 15-line vs 16-line row pitch
def pitch():
    fig, axes = plt.subplots(2, 1, figsize=(3.45, 1.9), sharex=True)
    for ax, (pitch_lines, name) in zip(axes, [(15, "pitch 480 values = 15 lines (ours)"), (16, "pitch 512 values = 16 lines")]):
        count = defaultdict(int)
        for j in range(12):                                  # blurred rows, 12 lines each
            for l in lines(j * pitch_lines * 64, 708): count[l % 64] += 1
        base = 68 * pitch_lines * 64
        for r in range(30):                                  # M, Gx, Gy rows, 11 lines each
            for l in lines(base + r * pitch_lines * 64, 704): count[l % 64] += 1
        v = [count[s] for s in range(64)]
        over = sum(max(0, x - 8) for x in v)
        ax.bar(range(64), [min(x, 8) for x in v], 0.85, color=FILL[BLUE], edgecolor=BLUE, lw=0.4)
        ax.bar(range(64), [max(0, x - 8) for x in v], 0.85, bottom=8, color=FILL[RED], edgecolor=RED, lw=0.4)
        ax.axhline(8, color=GRAY, lw=0.8, ls="--")
        ax.set_ylim(0, 13); ax.set_yticks([0, 4, 8, 12]); ax.tick_params(labelsize=6)
        ax.set_title(f"{name}: max {max(v)} per set, {over} lines over 8 ways", fontsize=6.5, loc="left")
        ax.spines["top"].set_visible(False); ax.spines["right"].set_visible(False)
    axes[1].set_xlabel("L1 set (one Sobel step, 474 lines)", fontsize=7)
    axes[0].set_ylabel("lines", fontsize=7); axes[1].set_ylabel("lines", fontsize=7)
    fig.tight_layout(h_pad=0.3)
    save(fig, "fig_pitch.pdf")


if __name__ == "__main__":
    pitch(); pipeline(); shifted_loads(); passes(); cache(); edges_figure(); schedule()
    print("wrote", sorted(p.name for p in OUT.glob("fig_*.pdf")))
