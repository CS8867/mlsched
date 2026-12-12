#!/usr/bin/env bash
# sweep.sh - run the experiment grid under one scheduler.
#
# Usage (as root):
#   sudo ./sweep.sh LABEL [SCHED_BINARY [ARGS...]]
#
#   sudo ./sweep.sh eevdf                                   # default scheduler
#   sudo ./sweep.sh lavd    /path/to/scx_lavd
#   sudo ./sweep.sh mlsched ~/scx-c-examples/build/scheds/c/scx_mlsched
#
# If a scheduler binary is given, it is started before the sweep and stopped
# (Ctrl+C equivalent) afterwards. Edit the grid below to change the sweep.
# REPS repeats every point with a different arrival seed (default 3).
set -euo pipefail
if [[ $EUID -ne 0 ]]; then echo "run as root (sudo)" >&2; exit 1; fi
if [[ $# -lt 1 ]]; then sed -n '2,13p' "$0"; exit 2; fi

LABEL=$1; shift
HERE=$(cd "$(dirname "$0")" && pwd)
REPS=${REPS:-3}

# ---- experiment grid -------------------------------------------------------
read -r -a MODES <<< "${MODES:-spin sleep}"
read -r -a RATES <<< "${RATES:-100 200 300}"          # requests/s
read -r -a PRE_POST <<< "${PRE_POST:-50 200 1000}"    # CPU burst before/after GPU wait (us)
GPU_US=${GPU_US:-2000}
# ---------------------------------------------------------------------------

SCHED_PID=""
cleanup() {
	if [[ -n "$SCHED_PID" ]] && kill -0 "$SCHED_PID" 2>/dev/null; then
		kill -INT "$SCHED_PID"; wait "$SCHED_PID" 2>/dev/null || true
	fi
}
trap cleanup EXIT

mkdir -p "$HERE/results"
if [[ $# -gt 0 ]]; then
	"$@" > "$HERE/results/sched_${LABEL}.log" 2>&1 &
	SCHED_PID=$!
	for _ in $(seq 1 30); do
		[[ "$(cat /sys/kernel/sched_ext/state)" == enabled ]] && break
		sleep 1
	done
	STATE=$(cat /sys/kernel/sched_ext/state)
	if [[ "$STATE" != "enabled" ]]; then
		echo "scheduler did not load (state=$STATE); see results/sched_${LABEL}.log" >&2
		exit 1
	fi
	echo "loaded: $(cat /sys/kernel/sched_ext/root/ops)"
fi

mkdir -p "$HERE/results"
for rep in $(seq 1 "$REPS"); do
	for mode in "${MODES[@]}"; do
		for rate in "${RATES[@]}"; do
			for c in "${PRE_POST[@]}"; do
				# Skip points where one request takes longer than the
				# average gap between requests (the queue never drains).
				svc=$(( 2 * c + GPU_US ))
				if (( rate * svc >= 1000000 )); then continue; fi
				SEED=$rep "$HERE/run_one.sh" "$LABEL" "$mode" "$rate" \
					"$c" "$GPU_US" "$c"
			done
		done
	done
done
