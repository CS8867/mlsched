#!/usr/bin/env python3
"""summarize.py - turn results/results.txt into a compact comparison table.

Usage:  python3 summarize.py [results/results.txt] [label1,label2,...]

Averages the repeated runs (seeds) of each setting and prints one row per
(mode, rate, burst) with p50 / p99 latency for every label side by side,
plus batch throughput and how often the serving thread was switched out.
"""
import sys
from collections import defaultdict
from statistics import mean

path = sys.argv[1] if len(sys.argv) > 1 else "results/results.txt"
want = sys.argv[2].split(",") if len(sys.argv) > 2 else None

rows = []
with open(path) as f:
    for line in f:
        kv = dict(tok.split("=", 1) for tok in line.split() if "=" in tok)
        if "label" in kv and "p99_us" in kv:
            rows.append(kv)

labels = []
for r in rows:
    if r["label"] not in labels and r["label"] != "test":
        labels.append(r["label"])
if want:
    labels = [l for l in want if l in labels]

groups = defaultdict(list)
for r in rows:
    groups[(r["mode"], int(r["rate"]), int(r["pre_us"]), r["label"])].append(r)

def avg(rs, key):
    vals = [float(r[key]) for r in rs if key in r and r[key] not in ("NA", "")]
    return mean(vals) if vals else float("nan")

settings = sorted({(m, rt, c) for (m, rt, c, _) in groups})

def table(title, key, fmt, scale=1.0, only_batch=False):
    print(f"\n== {title} ==")
    head = f"{'mode':<6}{'rate':>5}{'burst':>6}{'ideal':>7}"
    for l in labels:
        if only_batch and l == "alone":
            continue
        head += f"{l[:9]:>10}"
    print(head)
    for (m, rt, c) in settings:
        line = f"{m:<6}{rt:>5}{c:>6}{(2*c+2000)/1000:>7.1f}"
        for l in labels:
            if only_batch and l == "alone":
                continue
            rs = groups.get((m, rt, c, l), [])
            line += f"{fmt.format(avg(rs, key) * scale) if rs else '-':>10}"
        print(line)

print(f"runs per setting averaged; labels: {', '.join(labels)}")
print("latencies in ms; 'burst' = CPU burst before and after the GPU wait (us)")
table("p50 latency (ms)", "p50_us", "{:.1f}", 1e-3)
table("p99 latency (ms)", "p99_us", "{:.1f}", 1e-3)
table("serving thread switched out (count per run)", "serve_nivcsw", "{:.0f}")
table("batch throughput (million sweeps/s)", "batch_sweeps_per_s", "{:.3f}", 1e-6,
      only_batch=True)
