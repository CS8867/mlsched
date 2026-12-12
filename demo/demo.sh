#!/usr/bin/env bash
# demo.sh - the live demo for the video (about 2.5 minutes of running).
#
# Usage:  sudo ./demo/demo.sh            (from the repository root)
#
# Press Enter at each pause to continue, so you can talk over each step.
# Paths can be overridden: SCHED, BENCH, MODEL.
set -euo pipefail
if [[ $EUID -ne 0 ]]; then echo "run as root (sudo)" >&2; exit 1; fi

ROOT=$(cd "$(dirname "$0")/.." && pwd)
H="$ROOT/harness"
UH=$(getent passwd "${SUDO_USER:-$USER}" | cut -d: -f6)
SCHED=${SCHED:-$UH/scx-c-examples/build/scheds/c/scx_mlsched}
BENCH=${BENCH:-$UH/llama.cpp/build/bin/serve-llama-bench}
MODEL=${MODEL:-$UH/models/qwen0.5b.gguf}
export RESULTS="$ROOT/demo/results"
mkdir -p "$RESULTS"

pause() { echo; read -r -p "---- press Enter: $1 ----" _; echo; }
show()  { grep -oE "p50_us=[0-9.]+|p99_us=[0-9.]+|batch_sweeps_per_s=[0-9.]+" | tr '\n' ' '; echo; }
SCHED_PID=""
stop_sched() {
	if [[ -n "$SCHED_PID" ]] && kill -0 "$SCHED_PID" 2>/dev/null; then
		kill -INT "$SCHED_PID"; wait "$SCHED_PID" 2>/dev/null || true
	fi
	SCHED_PID=""
}
trap stop_sched EXIT

echo "== Machine =="
echo "kernel: $(uname -r)   CPUs: $(nproc)"
echo "sched_ext state: $(cat /sys/kernel/sched_ext/state)"

pause "1. inference + 12 batch threads under the DEFAULT scheduler (EEVDF)"
DUR=10 WARM=1 "$H/run_one.sh" demo_eevdf spin 100 200 2000 200 | show

pause "2. load scx_mlsched"
"$SCHED" > "$RESULTS/demo_sched.log" 2>&1 &
SCHED_PID=$!
for _ in $(seq 1 30); do
	[[ "$(cat /sys/kernel/sched_ext/state)" == enabled ]] && break; sleep 1
done
echo "sched_ext state: $(cat /sys/kernel/sched_ext/state)   active scheduler: $(cat /sys/kernel/sched_ext/root/ops)"

pause "3. the same experiment under scx_mlsched"
DUR=10 WARM=1 "$H/run_one.sh" demo_mlsched spin 100 200 2000 200 | show
echo "scheduler counters: $(tail -1 "$RESULTS/demo_sched.log")"

pause "4. real inference: llama.cpp with 12 batch threads, under scx_mlsched"
"$H/batch" -d 600 > /dev/null & BP=$!
sleep 1
"$BENCH" -m "$MODEL" -t 4 -p 0 -n 64 -r 2 -o md 2>/dev/null | grep -E "test|tg64"
kill "$BP" 2>/dev/null || true; wait "$BP" 2>/dev/null || true

pause "5. unload scx_mlsched, same llama.cpp run under EEVDF"
stop_sched
echo "sched_ext state: $(cat /sys/kernel/sched_ext/state)"
"$H/batch" -d 600 > /dev/null & BP=$!
sleep 1
"$BENCH" -m "$MODEL" -t 4 -p 0 -n 64 -r 2 -o md 2>/dev/null | grep -E "test|tg64"
kill "$BP" 2>/dev/null || true; wait "$BP" 2>/dev/null || true

echo; echo "== demo done =="
