import sys
from collections import defaultdict
from statistics import mean, pstdev
import matplotlib
matplotlib.use("Agg")
import matplotlib.pyplot as plt

rows = []
for line in open("results.txt"):
    kv = dict(t.split("=", 1) for t in line.split() if "=" in t)
    if "p99_us" in kv:
        rows.append(kv)

# plain EEVDF was measured twice (Dec 4 and Dec 6): pool both runs
for r in rows:
    if r["label"] == "eevdf2":
        r["label"] = "eevdf"

SERIES = [  # label, legend name, colour, marker, linestyle
    ("alone",    "Inference alone (no batch)", "#8a8a8a", "o", "--"),
    ("eevdf",    "EEVDF (default)",            "#257de0", "s", "-"),
    ("eevdf_cg", "EEVDF + separate cgroups",   "#f47230", "D", "-"),
    ("lavd",     "scx_lavd",                   "#00b894", "^", "-"),
    ("mlsched",  "mlsched v1",                 "#f2a600", "v", "-"),
    ("v3",       "mlsched v3 (final)",         "#ee7fac", "P", "-"),
]

g = defaultdict(list)
for r in rows:
    g[(r["label"], r["mode"], int(r["rate"]), int(r["pre_us"]))].append(r)

def avg(label, mode, rate, burst, key):
    rs = g.get((label, mode, rate, burst), [])
    return mean(float(r[key]) for r in rs) if rs else None

plt.rcParams.update({"font.size": 9, "axes.spines.top": False,
                     "axes.spines.right": False, "axes.edgecolor": "#9c9c9c",
                     "axes.labelcolor": "#333333", "xtick.color": "#555555",
                     "ytick.color": "#555555"})

# ---- Figure 1: p99 vs load, both modes, burst 200 us ----------------------
fig, axes = plt.subplots(1, 2, figsize=(7.0, 2.8), sharey=True)
rates = [100, 200, 300]
for ax, mode in zip(axes, ["sleep", "spin"]):
    for lab, name, col, mk, ls in SERIES:
        ys = [avg(lab, mode, rt, 200, "p99_us") for rt in rates]
        alone = lab == "alone"
        ax.plot(rates, [y / 1000 for y in ys], color="#555555" if alone else col,
                marker=mk, ms=4 if alone else 6, lw=1.2 if alone else 2, ls=ls,
                label=name, zorder=5 if alone else 2)
    ax.set_yscale("log")
    ax.set_xticks(rates)
    ax.set_xlabel("requests per second")
    ax.set_title(f"{mode} mode (200 µs CPU bursts)", fontsize=9)
    ax.grid(axis="y", color="#e6e6e6", lw=0.8)
axes[0].set_ylabel("p99 latency (ms, log scale)")
axes[1].legend(frameon=False, fontsize=7.5, loc="upper left")
fig.tight_layout()
fig.savefig("figures/fig_p99_vs_load.pdf"); fig.savefig("figures/fig_p99_vs_load.png", dpi=200)

# ---- Figure 2: batch throughput per scheduler (mean over all settings) ----
fig, ax = plt.subplots(figsize=(3.9, 2.5))
labs = [s for s in SERIES if s[0] != "alone"]
means, sds = [], []
for lab, *_ in labs:
    vals = [float(r["batch_sweeps_per_s"]) / 1e6 for r in rows if r["label"] == lab]
    means.append(mean(vals)); sds.append(pstdev(vals))
ypos = range(len(labs))[::-1]
ax.barh(list(ypos), means, xerr=sds, color=[s[2] for s in labs], height=0.6,
        error_kw={"ecolor": "#555555", "lw": 1, "capsize": 2})
ax.set_yticks(list(ypos)); ax.set_yticklabels([s[1] for s in labs], fontsize=8)
for y, m, sd in zip(ypos, means, sds):
    ax.text(m + sd + 0.05, y, f"{m:.2f}", va="center", ha="left", fontsize=7.5,
            color="#333333")
ax.set_xlabel("batch throughput, million sweeps/s\n(mean ± SD over all settings)", fontsize=8)
ax.set_xlim(0, 2.6)
ax.grid(axis="x", color="#e6e6e6", lw=0.8)
fig.tight_layout()
fig.savefig("figures/fig_batch_throughput.pdf"); fig.savefig("figures/fig_batch_throughput.png", dpi=200)

# ---- Figure 3: llama.cpp token generation ---------------------------------
tg = {}
cur = None
for line in open("llama.txt"):
    if line.startswith("### label="):
        cur = line.split()[1].split("=")[1]
    elif "tg64" in line and cur:
        tg[cur] = float(line.split("|")[-2].split("±")[0])
order = [("alone", "Alone", "#8a8a8a"), ("eevdf", "EEVDF", "#257de0"),
         ("v2", "mlsched v2", "#6a4ce2"), ("v3", "mlsched v3", "#ee7fac")]
fig, ax = plt.subplots(figsize=(3.4, 2.2))
xs = range(len(order))
vals = [tg[k] for k, *_ in order]
ax.bar(list(xs), vals, color=[c for *_, c in order], width=0.6)
for x, v in zip(xs, vals):
    ax.text(x, v + 1, f"{v:.1f}", ha="center", fontsize=8, color="#333333")
ax.set_xticks(list(xs)); ax.set_xticklabels([n for _, n, _ in order], fontsize=8)
ax.set_ylabel("tokens/s (generation)")
ax.set_ylim(0, 52)
ax.grid(axis="y", color="#e6e6e6", lw=0.8)
fig.tight_layout()
fig.savefig("figures/fig_llama.pdf"); fig.savefig("figures/fig_llama.png", dpi=200)

# ---- Summary table (for the report) ---------------------------------------
with open("summary.md", "w") as f:
    f.write("| mode | rate | burst | " + " | ".join(s[1] for s in SERIES) + " |\n")
    f.write("|---" * (3 + len(SERIES)) + "|\n")
    for mode in ["sleep", "spin"]:
        for rt in rates:
            for b in [50, 200, 1000]:
                if rt * (2 * b + 2000) >= 1e6:
                    continue
                cells = []
                for lab, *_ in SERIES:
                    v = avg(lab, mode, rt, b, "p99_us")
                    cells.append(f"{v/1000:.1f}" if v else "-")
                f.write(f"| {mode} | {rt} | {b} | " + " | ".join(cells) + " |\n")
print("tg:", tg)
