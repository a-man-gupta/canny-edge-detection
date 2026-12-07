#!/usr/bin/env python3
"""Plots for the report from results/*.csv: writes report/plot_*.pdf and report/numbers.tex.

    python3 scripts/plot.py

Each configuration was measured several times (scripts/sweep.sh); the fastest repeat is used,
because other users' jobs on the shared machine can only slow a run down.
"""
import csv
import pathlib
from collections import defaultdict
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

ROOT = pathlib.Path(__file__).resolve().parent.parent
RES, OUT = ROOT / "results", ROOT / "report"
OUT.mkdir(exist_ok=True)
plt.rcParams.update({"font.size": 8, "font.family": "DejaVu Sans", "pdf.fonttype": 42,
                     "axes.spines.top": False, "axes.spines.right": False, "axes.grid": True,
                     "grid.color": "#e5e7eb", "grid.linewidth": 0.6, "axes.axisbelow": True})
GRAY, BLUE, GREEN, PURPLE, ORANGE = "#6b7280", "#2f6fde", "#2a9d63", "#7b4fd0", "#d9822b"
read = lambda name: list(csv.DictReader(open(RES / name)))
numbers = {}


def best(rows, key, value="total_ms"):
    out = {}
    for r in rows:
        k = key(r)
        if k not in out or float(r[value]) < float(out[k][value]): out[k] = r
    return out


# ---------------------------------------------------------------- sizes
sizes = read("sizes.csv")
b = best(sizes, lambda r: (int(r["width"]), int(r["height"]), int(r["threads"])))
base = defaultdict(lambda: 1e9)
for r in sizes:
    if float(r["baseline_ms"]) > 0:
        k = (int(r["width"]), int(r["height"]))
        base[k] = min(base[k], float(r["baseline_ms"]))
dims = sorted(base)
mp = [w * h / 1e6 for w, h in dims]
names = ["360p", "720p", "1080p", "1440p", "4K", "8K"]
t1 = [float(b[(w, h, 1)]["total_ms"]) for w, h in dims]
t16 = [float(b[(w, h, 16)]["total_ms"]) for w, h in dims]
tb = [base[d] for d in dims]

fig, ax = plt.subplots(1, 2, figsize=(7.1, 2.35))
for y, c, m, lab in [(tb, GRAY, "s", "scalar baseline (1 thread)"), (t1, BLUE, "o", "ours, 1 thread"),
                     (t16, PURPLE, "^", "ours, 16 threads")]:
    ax[0].plot(range(len(mp)), [m_ / t for m_, t in zip(mp, y)], marker=m, color=c, lw=1.4, ms=4, label=lab)
ax[0].set_yscale("log")
ax[0].set_xticks(range(len(mp))); ax[0].set_xticklabels(names)
ax[0].set_ylabel("throughput (megapixels / ms)"); ax[0].set_xlabel("image size")
ax[0].legend(frameon=False, fontsize=7, loc="center right", bbox_to_anchor=(1.0, 0.36))
ax[0].set_title("(a) Performance across image sizes", fontsize=8, loc="left")
x = range(len(dims))
s1 = [a / t for a, t in zip(tb, t1)]; s16 = [a / t for a, t in zip(tb, t16)]
ax[1].bar([i - 0.2 for i in x], s1, 0.38, color=BLUE, label="1 thread")
ax[1].bar([i + 0.2 for i in x], s16, 0.38, color=PURPLE, label="16 threads")
for i in x:
    ax[1].text(i - 0.2, s1[i] + 2, f"{s1[i]:.0f}", ha="center", fontsize=6.5)
    ax[1].text(i + 0.2, s16[i] + 2, f"{s16[i]:.0f}", ha="center", fontsize=6.5)
ax[1].set_xticks(list(x)); ax[1].set_xticklabels(names)
ax[1].set_ylabel("speedup over baseline (x)"); ax[1].legend(frameon=False, fontsize=7, loc="upper left")
ax[1].set_title("(b) Speedup over the scalar baseline", fontsize=8, loc="left")
fig.tight_layout(); fig.savefig(OUT / "plot_sizes.pdf", bbox_inches="tight"); plt.close(fig)

for (w, h), n, a, o1, o16 in zip(dims, names, tb, t1, t16):
    numbers[n] = dict(base=a, t1=o1, t16=o16, f1=float(b[(w, h, 1)]["filter_ms"]), k1=float(b[(w, h, 1)]["track_ms"]),
                      f16=float(b[(w, h, 16)]["filter_ms"]), k16=float(b[(w, h, 16)]["track_ms"]))

# ---------------------------------------------------------------- threads
th = read("threads.csv")
bt = best(th, lambda r: (int(r["width"]), int(r["threads"])))
fig, ax = plt.subplots(1, 2, figsize=(7.1, 2.25))
threads = [1, 2, 4, 8, 12, 16]
for wdt, c, lab in [(1920, BLUE, "1080p"), (3840, PURPLE, "4K")]:
    tot = [float(bt[(wdt, t)]["total_ms"]) for t in threads]
    fil = [float(bt[(wdt, t)]["filter_ms"]) for t in threads]
    trk = [float(bt[(wdt, t)]["track_ms"]) for t in threads]
    ax[0].plot(threads, [tot[0] / v for v in tot], marker="o", color=c, lw=1.4, ms=4, label=f"{lab} whole frame")
    ax[0].plot(threads, [fil[0] / v for v in fil], marker="o", color=c, lw=1, ms=3, ls="--", label=f"{lab} filters only")
    if wdt == 3840:
        idx = list(range(len(threads)))
        ax[1].bar(idx, fil, 0.6, color=BLUE, label="filters (Gaussian, Sobel, NMS)")
        ax[1].bar(idx, trk, 0.6, bottom=fil, color=ORANGE, label="hysteresis + seams")
        for i in idx:
            ax[1].text(i, fil[i] + trk[i] + 0.2, f"{fil[i] + trk[i]:.2f}", ha="center", fontsize=6.5)
            numbers[f"thr{threads[i]}"] = dict(f=fil[i], k=trk[i], t=fil[i] + trk[i])
        ax[1].set_xticks(idx); ax[1].set_xticklabels(threads)
    for t in threads:
        numbers[f"{lab}_t{t}"] = float(bt[(wdt, t)]["total_ms"])
ax[0].plot(threads, threads, color="#9ca3af", lw=0.8, ls=":", label="ideal")
ax[0].axvline(8.5, color="#9ca3af", lw=0.6); ax[0].text(8.7, 13.8, "2nd socket", fontsize=6.5, color=GRAY)
ax[0].set_xlabel("threads (one per physical core)"); ax[0].set_ylabel("speedup over 1 thread")
ax[0].set_xticks(threads); ax[0].legend(frameon=False, fontsize=6.3, loc="upper left")
ax[0].set_title("(a) Strong scaling", fontsize=8, loc="left")
ax[1].set_xlabel("threads"); ax[1].set_ylabel("ms per 4K frame")
ax[1].legend(frameon=False, fontsize=6.5); ax[1].set_title("(b) Where the 4K time goes", fontsize=8, loc="left")
fig.tight_layout(); fig.savefig(OUT / "plot_threads.pdf", bbox_inches="tight"); plt.close(fig)

# ---------------------------------------------------------------- kernels vs peak + ports
l1 = read("l1.csv")
bk = {}
for r in l1:
    if r["kernel"] not in bk or float(r["ops_per_cycle"]) > float(bk[r["kernel"]]["ops_per_cycle"]): bk[r["kernel"]] = r
ports = read("ports.csv")
pe = {k: {r["event"]: float(r["per_cycle"]) for r in ports if r["kernel"] == k and r["core"] == bk[k]["core"]}
      for k in ("gaussian", "sobel", "nms")}
peaks = {"gaussian": 48.0, "sobel": 48.0, "nms": 41.38}
labels = {"gaussian": "Gaussian", "sobel": "Sobel", "nms": "NMS +\nthreshold"}
# Gaussian front-end ceiling: measured micro-ops per 16 outputs / 4 per cycle
g = bk["gaussian"]; gcpp = float(g["cycles_per_pixel"])
uops16 = pe["gaussian"]["issued"] * gcpp * 16
ceiling = 14 * 16 / (uops16 / 4)
numbers["gauss_uops16"], numbers["gauss_ceiling"] = uops16, ceiling

fig, ax = plt.subplots(1, 2, figsize=(7.1, 2.3))
ks = ["gaussian", "sobel", "nms"]
meas = [float(bk[k]["ops_per_cycle"]) for k in ks]
ax[0].bar(range(3), [peaks[k] for k in ks], 0.55, color="#e5e7eb", edgecolor=GRAY, label="peak (functional units)")
ax[0].bar(range(3), meas, 0.55, color=[BLUE, GREEN, PURPLE], label="measured")
ax[0].plot([-0.3, 0.3], [ceiling, ceiling], color=ORANGE, lw=1.5)
ax[0].text(0.33, ceiling, f"issue limit\nfor our code\n{ceiling:.1f}", fontsize=6.3, color=ORANGE, va="center")
for i, k in enumerate(ks):
    ax[0].text(i, meas[i] + 1, f"{meas[i]:.1f}\n({100 * meas[i] / peaks[k]:.0f}%)", ha="center", fontsize=6.8)
ax[0].set_xticks(range(3)); ax[0].set_xticklabels([labels[k] for k in ks])
ax[0].set_ylabel("int16 lane operations / cycle"); ax[0].set_ylim(0, 62)
ax[0].legend(frameon=False, fontsize=6.5, loc="upper center", ncol=2)
ax[0].set_title("(a) Kernels on L1-resident data, one core", fontsize=8, loc="left")
ev = [("p0", "port 0"), ("p1", "port 1"), ("p5", "port 5"), ("p2", "load 2"), ("p3", "load 3"), ("p4", "store"), ("issued", "issue/4")]
for j, k in enumerate(ks):
    vals = [pe[k][e] / (4 if e == "issued" else 1) for e, _ in ev]
    ax[1].bar([i + (j - 1) * 0.26 for i in range(len(ev))], [100 * v for v in vals], 0.26,
              color=[BLUE, GREEN, PURPLE][j], label=labels[k].replace("\n", " "))
ax[1].set_xticks(range(len(ev))); ax[1].set_xticklabels([n for _, n in ev], fontsize=7)
ax[1].set_ylabel("% of cycles busy"); ax[1].set_ylim(0, 100)
ax[1].legend(frameon=False, fontsize=6.5, ncol=3, loc="upper center")
ax[1].set_title("(b) Measured port use (PMU)", fontsize=8, loc="left")
fig.tight_layout(); fig.savefig(OUT / "plot_kernels.pdf", bbox_inches="tight"); plt.close(fig)

for k in ("gaussian", "sobel", "nms", "hysteresis_sparse", "hysteresis_dense"):
    numbers[k] = {"cpp": float(bk[k]["cycles_per_pixel"]), "opc": float(bk[k]["ops_per_cycle"])}
for k in pe: numbers[k + "_ports"] = pe[k]

# ---------------------------------------------------------------- numbers for the text
with open(OUT / "numbers.txt", "w") as f:
    for k, v in numbers.items(): f.write(f"{k}: {v}\n")
print(open(OUT / "numbers.txt").read())
