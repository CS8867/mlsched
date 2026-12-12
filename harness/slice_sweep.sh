#!/usr/bin/env bash
# slice_sweep.sh - thrashing analysis: run the scheduler with different batch
# slice lengths on a reduced grid (one load level, both modes, 3 repeats).
#
# Usage (as root):  sudo ./slice_sweep.sh SCHED_BINARY
# Labels: v3_b3000, v3_b20000, v3_b50000 (set PREFIX to change) (batch slice in microseconds).
set -euo pipefail
if [[ $EUID -ne 0 ]]; then echo "run as root (sudo)" >&2; exit 1; fi
if [[ $# -ne 1 ]]; then sed -n '2,8p' "$0"; exit 2; fi
HERE=$(cd "$(dirname "$0")" && pwd)
SCHED=$1
for b in ${SLICES:-3000 20000 50000}; do
	MODES="spin sleep" RATES="200" PRE_POST="200" \
		"$HERE/sweep.sh" "${PREFIX:-v3}_b$b" "$SCHED" -b "$b"
done
