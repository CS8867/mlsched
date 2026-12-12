#!/usr/bin/env bash
# llama_run.sh - real-inference check: llama.cpp token generation speed with
# the batch job running, under the default scheduler or a sched_ext one.
#
# Usage (as root):
#   sudo BATCH_THREADS=0 ./llama_run.sh alone          # no batch job
#   sudo ./llama_run.sh eevdf                          # batch, default scheduler
#   sudo ./llama_run.sh v2 ~/scx-c-examples/build/scheds/c/scx_mlsched
#
# llama.cpp runs as "serve-llama-bench", so scx_mlsched classifies its
# threads as inference (names starting with "serve").
# Appends llama-bench's table to results/llama.txt.
set -euo pipefail
if [[ $EUID -ne 0 ]]; then echo "run as root (sudo)" >&2; exit 1; fi
if [[ $# -lt 1 ]]; then sed -n '2,12p' "$0"; exit 2; fi

LABEL=$1; shift
HERE=$(cd "$(dirname "$0")" && pwd)
UH=$(getent passwd "${SUDO_USER:-$USER}" | cut -d: -f6)
BENCH=${BENCH:-$UH/llama.cpp/build/bin/serve-llama-bench}
MODEL=${MODEL:-$UH/models/qwen0.5b.gguf}
LTHREADS=${LTHREADS:-4}
BATCH_THREADS=${BATCH_THREADS:-$(nproc)}
mkdir -p "$HERE/results"

SCHED_PID="" BATCH_PID=""
cleanup() {
	[[ -n "$BATCH_PID" ]] && kill "$BATCH_PID" 2>/dev/null || true
	if [[ -n "$SCHED_PID" ]] && kill -0 "$SCHED_PID" 2>/dev/null; then
		kill -INT "$SCHED_PID"; wait "$SCHED_PID" 2>/dev/null || true
	fi
}
trap cleanup EXIT

if [[ $# -gt 0 ]]; then
	"$@" > "$HERE/results/llama_sched_${LABEL}.log" 2>&1 &
	SCHED_PID=$!
	for _ in $(seq 1 30); do
		[[ "$(cat /sys/kernel/sched_ext/state)" == enabled ]] && break
		sleep 1
	done
	[[ "$(cat /sys/kernel/sched_ext/state)" == enabled ]] || { echo "scheduler did not load" >&2; exit 1; }
fi

if (( BATCH_THREADS > 0 )); then
	"$HERE/batch" -t "$BATCH_THREADS" -d 3600 > /dev/null &
	BATCH_PID=$!
	sleep 1
fi

SCHED_NAME=$(cat /sys/kernel/sched_ext/root/ops 2>/dev/null || true)
{
	echo "### label=$LABEL sched=${SCHED_NAME:-eevdf} batch_threads=$BATCH_THREADS llama_threads=$LTHREADS"
	"$BENCH" -m "$MODEL" -t "$LTHREADS" -p 128 -n 64 -r 5 -o md
	echo
} | tee -a "$HERE/results/llama.txt"
