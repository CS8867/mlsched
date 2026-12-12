#!/usr/bin/env bash
# run_one.sh - one experiment: batch job (optional) + serving loop.
#
# Usage (as root):
#   sudo ./run_one.sh LABEL MODE RATE PRE_US GPU_US POST_US
#   e.g. sudo ./run_one.sh eevdf spin 200 200 2000 200
#
# Environment:
#   BATCH_THREADS  number of batch threads (default: nproc; 0 = no batch)
#   DUR            measured seconds (default 30)
#   WARM           warm-up seconds (default 2)
#   WORKERS        serving threads (default 1)
#   RESULTS        output directory (default ./results)
#   SEED           RNG seed for arrivals (default 42)
#
# The serving process is placed in cgroup "mlinfer" and the batch process
# in "mlinfer" too by default (BATCH_CG=mlbatch to separate them; with the
# cpu controller on, separate cgroups change how EEVDF shares the CPU).
# Appends one line to $RESULTS/results.txt and saves raw latencies.
set -euo pipefail

if [[ $EUID -ne 0 ]]; then echo "run as root (sudo)" >&2; exit 1; fi
if [[ $# -ne 6 ]]; then
	sed -n '2,20p' "$0"; exit 2
fi

LABEL=$1 MODE=$2 RATE=$3 PRE=$4 GPU=$5 POST=$6
HERE=$(cd "$(dirname "$0")" && pwd)
BATCH_THREADS=${BATCH_THREADS:-$(nproc)}
DUR=${DUR:-30}
WARM=${WARM:-2}
WORKERS=${WORKERS:-1}
SEED=${SEED:-42}
RESULTS=${RESULTS:-$HERE/results}
mkdir -p "$RESULTS/lat"

CG=/sys/fs/cgroup
mkdir -p "$CG/mlinfer" "$CG/mlbatch"

TAG="${LABEL}_${MODE}_r${RATE}_c${PRE}_g${GPU}_C${POST}_b${BATCH_THREADS}_w${WORKERS}_s${SEED}"
TMP=$(mktemp -d)

# Active scheduler, recorded with every result.
SCHED=$(cat /sys/kernel/sched_ext/root/ops 2>/dev/null || true)
[[ -z "$SCHED" ]] && SCHED=eevdf

# 1. Batch job, started first so the cores are saturated before measuring.
BATCH_PID=""
if (( BATCH_THREADS > 0 )); then
	"$HERE/batch" -t "$BATCH_THREADS" -d "$(echo "$DUR + $WARM + 3" | bc)" \
		> "$TMP/batch.out" &
	BATCH_PID=$!
	echo "$BATCH_PID" > "$CG/${BATCH_CG:-mlinfer}/cgroup.procs"
	sleep 1
fi

# 2. System-wide counters for the measured window (context switches etc.).
perf stat -a -x, -o "$TMP/perf.csv" \
	-e context-switches,cpu-migrations,cache-misses \
	sleep "$(echo "$DUR + $WARM" | bc)" 2>/dev/null &
PERF_PID=$!

# 3. Serving loop. Started via a small wrapper so it is already in the
#    mlinfer cgroup before its threads are created.
sh -c 'echo $$ > '"$CG/mlinfer/cgroup.procs"'; exec "$0" "$@"' \
	"$HERE/serve" -m "$MODE" -r "$RATE" -c "$PRE" -g "$GPU" -C "$POST" \
	-d "$DUR" -W "$WARM" -w "$WORKERS" -s "$SEED" \
	-o "$RESULTS/lat/$TAG.txt" > "$TMP/serve.out"

wait "$PERF_PID" 2>/dev/null || true
[[ -n "$BATCH_PID" ]] && wait "$BATCH_PID"

CS="" MIG="" CM=""
if [[ -s "$TMP/perf.csv" ]]; then
	CS=$(awk -F, '$3=="context-switches"{print $1}' "$TMP/perf.csv")
	MIG=$(awk -F, '$3=="cpu-migrations"{print $1}' "$TMP/perf.csv")
	CM=$(awk -F, '$3=="cache-misses"{print $1}' "$TMP/perf.csv")
fi
BATCH_LINE=$(cat "$TMP/batch.out" 2>/dev/null || echo "batch_threads=0")

LINE="label=$LABEL sched=$SCHED $(cat "$TMP/serve.out") $BATCH_LINE sys_cs=${CS:-NA} sys_migr=${MIG:-NA} sys_cache_miss=${CM:-NA}"
echo "$LINE" | tee -a "$RESULTS/results.txt"
rm -rf "$TMP"
