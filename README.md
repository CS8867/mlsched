# scx_mlsched: protecting ML inference latency from co-located batch work

CSE 506 (Operating Systems, Fall 2026) course project, Chaitanya Subhedar.

`scx_mlsched` is a sched_ext (eBPF) Linux scheduler for machines that run
latency-sensitive ML inference next to CPU-hungry batch jobs. Inference
threads (recognised by name, `serve*`) are always dispatched before batch
threads, take a CPU from batch work immediately when they wake, and keep their
CPU when their slice ends; batch threads share whatever is left, with long
slices.

## Contents

| Path | What it is |
|---|---|
| `scheduler/scx_mlsched.bpf.c` | The scheduler (BPF, final version v3). Based on `scx_simple`. |
| `scheduler/scx_mlsched.c` | User-space loader; prints per-second counters. Flags: `-i` inference slice (us), `-b` batch slice (us), `-S` starvation guard (ms), `-K` disable kicks. |
| `harness/serve.c` | Synthetic serving loop: open-loop Poisson arrivals; per request a CPU burst, a 2 ms "GPU" wait, a CPU burst. Waits either spin or sleep (`-m spin|sleep`). |
| `harness/batch.c` | CPU-bound batch job (one thread per CPU, 256 KiB working set each); reports sweeps/s. |
| `harness/run_one.sh` | One experiment: batch + serve + `perf stat`; appends a line to `results/results.txt`. |
| `harness/sweep.sh` | The full grid under one scheduler (spin/sleep x 100/200/300 req/s x 50/200/1000 us bursts x 3 seeds). |
| `harness/slice_sweep.sh` | Batch-slice sweep (3/20/50 ms) for the thrashing analysis. |
| `harness/llama_run.sh` | llama.cpp token-generation benchmark with the batch job running. |
| `harness/summarize.py` | Comparison tables from `results.txt`. |
| `analysis/` | Raw results used in the report, `plots.py`, figures, summary table. |
| `demo/demo.sh` | The live demo shown in the video. |

## Requirements

- Linux 6.12 or newer with `CONFIG_SCHED_CLASS_EXT=y` (tested: Ubuntu 24.04, kernel 7.0.0-38 HWE).
- clang (18 is enough for scx_mlsched; scx_lavd needs clang 19), libbpf 1.7, bpftool matching the kernel, `perf`, Python 3 with matplotlib.

On Ubuntu 24.04 the packaged libbpf (1.3) is older than the kernel-7.0 bpftool
expects; build libbpf 1.7 from source and install it to `/usr/local`:

```
git clone https://github.com/libbpf/libbpf.git && cd libbpf/src && make
sudo make install PREFIX=/usr/local LIBDIR=/usr/local/lib/x86_64-linux-gnu && sudo ldconfig
```

## Build

The scheduler builds inside the sched_ext C examples tree:

```
git clone --recurse-submodules https://github.com/sched-ext/scx-c-examples.git ~/scx-c-examples
cp scheduler/scx_mlsched.bpf.c scheduler/scx_mlsched.c ~/scx-c-examples/scheds/c/
sed -i '13s/scx_simple /scx_simple scx_mlsched /' ~/scx-c-examples/scheds/c/Makefile
make -C ~/scx-c-examples all
# binary: ~/scx-c-examples/build/scheds/c/scx_mlsched
```

Harness:

```
make -C harness
```

Baseline scx_lavd (optional): `git clone https://github.com/sched-ext/scx.git ~/scx && cd ~/scx && git checkout v1.1.1 && BPF_CLANG=clang-19 cargo build --release -p scx_lavd`.

llama.cpp (optional): build `llama-bench` from https://github.com/ggml-org/llama.cpp, copy it to
`serve-llama-bench` (so scx_mlsched treats its threads as inference), and download
`qwen2.5-0.5b-instruct-q4_k_m.gguf` to `~/models/qwen0.5b.gguf`.

## Reproduce the key results

All commands as root, from `harness/`. Each full sweep takes about 30 minutes;
keep the machine plugged in and otherwise idle.

```
S=~/scx-c-examples/build/scheds/c/scx_mlsched
BATCH_THREADS=0 ./sweep.sh alone          # inference alone (latency floor)
./sweep.sh eevdf                          # default scheduler, same cgroup
BATCH_CG=mlbatch ./sweep.sh eevdf_cg      # EEVDF with inference and batch in separate cgroups
./sweep.sh lavd ~/scx/target/release/scx_lavd
./sweep.sh v3 $S                          # scx_mlsched
./slice_sweep.sh $S                       # batch slice 3/20/50 ms
BATCH_THREADS=0 ./llama_run.sh alone; ./llama_run.sh eevdf; ./llama_run.sh v3 $S
python3 summarize.py results/results.txt alone,eevdf,eevdf_cg,lavd,v3
```

Figures: copy `results/results.txt` and `results/llama.txt` into `analysis/` and run
`cd analysis && python3 plots.py`.

## Credits

`scx_mlsched` starts from `scx_simple` (Meta Platforms; Tejun Heo, David Vernet) in
the sched_ext C examples. Baseline `scx_lavd` from the sched-ext/scx project.
llama.cpp from ggml-org. The harness, the scheduling policy and the experiments
are this project's own work; AI assistance (Claude) was used for coding and
debugging, as permitted by the course.

## Notes on paths

- llama.cpp: the scripts expect the copied binary at `~/llama.cpp/build/bin/serve-llama-bench`
  (`cp ~/llama.cpp/build/bin/llama-bench ~/llama.cpp/build/bin/serve-llama-bench`).
  Override with `BENCH=...` and `MODEL=...`.
- Model: Qwen2.5-0.5B-Instruct, `qwen2.5-0.5b-instruct-q4_k_m.gguf` from
  https://huggingface.co/Qwen/Qwen2.5-0.5B-Instruct-GGUF

## Live demo (as in the video)

Needs `bpftrace` (`sudo apt install bpftrace`). `serve` calls an empty marker
function `serve_mark()` at each phase of each request, so the watcher can show
per-request timelines; it does not change serve's behaviour.

Two terminals, from the repository root:

    # right: per-request view (every 20th request: ran vs. waited-for-CPU per phase)
    sudo bpftrace demo/watch_req.bt
    # left: EEVDF run, load scx_mlsched, same run, then llama.cpp under both
    sudo ./demo/demo.sh

`demo/watch_all.bt` gives a per-second view (wake-up waits, times pushed off a
CPU, CPUs used) that also works for llama.cpp. `watch_req.bt` contains the
absolute path to `harness/serve`; edit its first `uprobe:` line if your
checkout is elsewhere.
