/* SPDX-License-Identifier: GPL-2.0 */
/*
 * User-space loader for scx_mlsched. Based on scx_simple.c:
 * Copyright (c) 2022 Meta Platforms, Inc. and affiliates.
 * Copyright (c) 2022 Tejun Heo <tj@kernel.org>
 * Copyright (c) 2022 David Vernet <dvernet@meta.com>
 */
#include <stdio.h>
#include <stdlib.h>
#include <unistd.h>
#include <signal.h>
#include <assert.h>
#include <libgen.h>
#include <bpf/bpf.h>
#include <scx/common.h>
#include "scx_mlsched.bpf.skel.h"

#define NR_STATS 6

const char help_fmt[] =
"scx_mlsched: inference-first scheduler (threads named serve* = inference).\n"
"\n"
"Usage: %s [-i inf_slice_us] [-b batch_slice_us] [-S starve_ms] [-K] [-v]\n"
"\n"
"  -i US   Inference slice in microseconds (default 1000)\n"
"  -b US   Batch slice in microseconds (default 20000)\n"
"  -S MS   Starvation guard in milliseconds (default 100)\n"
"  -K      Disable kicking batch CPUs (ablation)\n"
"  -v      Print libbpf debug messages\n"
"  -h      Display this help and exit\n";

static bool verbose;
static volatile int exit_req;

static int libbpf_print_fn(enum libbpf_print_level level, const char *format, va_list args)
{
	if (level == LIBBPF_DEBUG && !verbose)
		return 0;
	return vfprintf(stderr, format, args);
}

static void sigint_handler(int sig)
{
	exit_req = 1;
}

static void read_stats(struct scx_mlsched *skel, __u64 *stats)
{
	int nr_cpus = libbpf_num_possible_cpus();
	assert(nr_cpus > 0);
	__u64 cnts[nr_cpus];
	__u32 idx;

	memset(stats, 0, sizeof(stats[0]) * NR_STATS);

	for (idx = 0; idx < NR_STATS; idx++) {
		int ret, cpu;

		ret = bpf_map_lookup_elem(bpf_map__fd(skel->maps.stats), &idx, cnts);
		if (ret < 0)
			continue;
		for (cpu = 0; cpu < nr_cpus; cpu++)
			stats[idx] += cnts[cpu];
	}
}

int main(int argc, char **argv)
{
	struct scx_mlsched *skel;
	struct bpf_link *link;
	__u32 opt;
	__u64 ecode;

	libbpf_set_print(libbpf_print_fn);
	signal(SIGINT, sigint_handler);
	signal(SIGTERM, sigint_handler);
restart:
	skel = SCX_OPS_OPEN(mlsched_ops, scx_mlsched);
	skel->rodata->nr_cpus = libbpf_num_possible_cpus();

	optind = 1;
	while ((opt = getopt(argc, argv, "i:b:S:Kvh")) != -1) {
		switch (opt) {
		case 'i':
			skel->rodata->inf_slice_ns = strtoull(optarg, NULL, 0) * 1000;
			break;
		case 'b':
			skel->rodata->batch_slice_ns = strtoull(optarg, NULL, 0) * 1000;
			break;
		case 'S':
			skel->rodata->starve_ns = strtoull(optarg, NULL, 0) * 1000000;
			break;
		case 'K':
			skel->rodata->no_kick = true;
			break;
		case 'v':
			verbose = true;
			break;
		default:
			fprintf(stderr, help_fmt, basename(argv[0]));
			return opt != 'h';
		}
	}

	SCX_OPS_LOAD(skel, mlsched_ops, scx_mlsched, uei);
	link = SCX_OPS_ATTACH(skel, mlsched_ops, scx_mlsched);

	while (!exit_req && !UEI_EXITED(skel, uei)) {
		__u64 s[NR_STATS];

		read_stats(skel, s);
		printf("inf_direct=%llu inf_queued=%llu kicks=%llu batch_queued=%llu starve=%llu inf_kept_running=%llu\n",
		       s[0], s[1], s[2], s[3], s[4], s[5]);
		fflush(stdout);
		sleep(1);
	}

	bpf_link__destroy(link);
	ecode = UEI_REPORT(skel, uei);
	scx_mlsched__destroy(skel);

	if (UEI_ECODE_RESTART(ecode))
		goto restart;
	return 0;
}
