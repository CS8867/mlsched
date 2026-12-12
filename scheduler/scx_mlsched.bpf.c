/* SPDX-License-Identifier: GPL-2.0 */
/*
 * scx_mlsched v3: protect latency-sensitive ML inference threads from
 * co-located CPU-hungry batch work.
 *
 * Classes
 *   inference : threads whose name starts with "serve"
 *   batch     : every other thread (the batch job and the rest of the system)
 *
 * Policy
 *   1. Two shared queues. Any CPU that needs work takes from the inference
 *      queue first, and from the batch queue only when the inference queue
 *      is empty (class priority, applied on every dispatch).
 *   2. A waking inference thread goes to an idle CPU if there is one.
 *      Otherwise it is queued and one CPU running batch work is kicked,
 *      so the inference thread runs immediately instead of waiting for
 *      the batch thread's slice to end.
 *   3. Per-class slices: short for inference, long for batch (fewer
 *      switches for batch work).
 *   4. (v3) When an inference thread's slice ends while it still wants the
 *      CPU (it never slept, e.g. it spins) and no other inference thread is
 *      waiting, it keeps running. Batch work does not get that CPU.
 *   5. Starvation guard: if no batch thread has started running anywhere
 *      for starve_ns, the next dispatch serves the batch queue first.
 *
 * Batch threads are ordered among themselves by weighted vtime, exactly as
 * in scx_simple, on which this scheduler is based:
 * Copyright (c) 2022 Meta Platforms, Inc. and affiliates.
 * Copyright (c) 2022 Tejun Heo <tj@kernel.org>
 * Copyright (c) 2022 David Vernet <dvernet@meta.com>
 */
#include <scx/common.bpf.h>

char _license[] SEC("license") = "GPL";

#define INF_DSQ		0
#define BATCH_DSQ	1
#define MAX_CPUS	256

enum cpu_class { CLASS_IDLE = 0, CLASS_INF = 1, CLASS_BATCH = 2 };

/* Tunables, set from user space before loading. */
const volatile u32 nr_cpus = 1;
const volatile u64 inf_slice_ns   = 1000000ULL;		/*   1 ms */
const volatile u64 batch_slice_ns = 20000000ULL;	/*  20 ms */
const volatile u64 starve_ns      = 100000000ULL;	/* 100 ms */
const volatile bool no_kick;				/* -K: disable kicks */

static u64 vtime_now;
static u64 last_batch_start;
static u8 cpu_class[MAX_CPUS];	/* what each CPU is running right now */
static u64 nr_kicks_logged;
UEI_DEFINE(uei);

enum stat_idx {
	STAT_INF_DIRECT,	/* inference woke onto an idle CPU */
	STAT_INF_QUEUED,	/* inference went through the queue */
	STAT_KICK,		/* a batch CPU was kicked for inference */
	STAT_BATCH_QUEUED,	/* batch/other went through the queue */
	STAT_STARVE,		/* starvation guard served batch first */
	STAT_INF_REQUEUE_LOCAL,	/* v3: inference slice ended, kept running */
	MLS_NR_STATS,
};

struct {
	__uint(type, BPF_MAP_TYPE_PERCPU_ARRAY);
	__uint(key_size, sizeof(u32));
	__uint(value_size, sizeof(u64));
	__uint(max_entries, MLS_NR_STATS);
} stats SEC(".maps");

static void stat_inc(u32 idx)
{
	u64 *cnt_p = bpf_map_lookup_elem(&stats, &idx);
	if (cnt_p)
		(*cnt_p)++;
}

/* Inference threads are recognised by name: "serve-0", "serve-1", ... */
static bool is_inference(const struct task_struct *p)
{
	return p->comm[0] == 's' && p->comm[1] == 'e' && p->comm[2] == 'r' &&
	       p->comm[3] == 'v' && p->comm[4] == 'e';
}

static u64 task_slice(const struct task_struct *p)
{
	return is_inference(p) ? inf_slice_ns : batch_slice_ns;
}

static void set_cpu_class(s32 cpu, u8 class)
{
	if (cpu >= 0 && cpu < MAX_CPUS)
		cpu_class[cpu] = class;
}

static u8 get_cpu_class(s32 cpu)
{
	if (cpu >= 0 && cpu < MAX_CPUS)
		return cpu_class[cpu];
	return CLASS_IDLE;
}

/*
 * Make room for a queued inference thread: preempt one CPU that is running
 * batch work and that the thread is allowed to run on. Try the thread's
 * previous CPU first (its data may still be in that CPU's cache).
 */
static void kick_batch_cpu(struct task_struct *p)
{
	s32 prev = scx_bpf_task_cpu(p);
	u32 i;

	if (no_kick)
		return;

	if (get_cpu_class(prev) == CLASS_BATCH &&
	    bpf_cpumask_test_cpu(prev, p->cpus_ptr)) {
		scx_bpf_kick_cpu(prev, SCX_KICK_PREEMPT);
		stat_inc(STAT_KICK);
		return;
	}

	bpf_for(i, 0, nr_cpus) {
		if (i >= MAX_CPUS)
			break;
		if (get_cpu_class(i) == CLASS_BATCH &&
		    bpf_cpumask_test_cpu(i, p->cpus_ptr)) {
			scx_bpf_kick_cpu(i, SCX_KICK_PREEMPT);
			stat_inc(STAT_KICK);
			if (__sync_fetch_and_add(&nr_kicks_logged, 1) % 1000 == 0)
				bpf_printk("mlsched: kick cpu=%d for %s pid=%d",
					   i, p->comm, p->pid);
			return;
		}
	}
}

s32 BPF_STRUCT_OPS(mlsched_select_cpu, struct task_struct *p, s32 prev_cpu, u64 wake_flags)
{
	bool is_idle = false;
	s32 cpu;

	cpu = scx_bpf_select_cpu_dfl(p, prev_cpu, wake_flags, &is_idle);
	if (is_idle) {
		if (is_inference(p))
			stat_inc(STAT_INF_DIRECT);
		scx_bpf_dsq_insert(p, SCX_DSQ_LOCAL, task_slice(p), 0);
	}
	return cpu;
}

void BPF_STRUCT_OPS(mlsched_enqueue, struct task_struct *p, u64 enq_flags)
{
	if (is_inference(p)) {
		stat_inc(STAT_INF_QUEUED);
		scx_bpf_dsq_insert(p, INF_DSQ, inf_slice_ns, enq_flags);
		/* Waking up: make room by kicking a CPU running batch work. */
		if (enq_flags & SCX_ENQ_WAKEUP)
			kick_batch_cpu(p);
		return;
	}

	stat_inc(STAT_BATCH_QUEUED);
	{
		u64 vtime = p->scx.dsq_vtime;

		/* Limit the credit an idle task can bank to one batch slice. */
		if (time_before(vtime, vtime_now - batch_slice_ns))
			vtime = vtime_now - batch_slice_ns;
		scx_bpf_dsq_insert_vtime(p, BATCH_DSQ, batch_slice_ns, vtime, enq_flags);
	}
}

void BPF_STRUCT_OPS(mlsched_dispatch, s32 cpu, struct task_struct *prev)
{
	u64 now = scx_bpf_now();

	/* Starvation guard. */
	if (scx_bpf_dsq_nr_queued(BATCH_DSQ) > 0 &&
	    now - last_batch_start > starve_ns) {
		if (scx_bpf_dsq_move_to_local(BATCH_DSQ)) {
			stat_inc(STAT_STARVE);
			return;
		}
	}

	/* Class priority: inference first, then batch. */
	if (scx_bpf_dsq_move_to_local(INF_DSQ))
		return;

	/*
	 * v3: @prev is the task whose slice just ended on this CPU. It has
	 * not been put back in any queue yet: the kernel asks us for the next
	 * task first. If @prev is an inference thread that still wants the
	 * CPU (e.g. it spins) and no other inference thread is waiting, keep
	 * it running instead of handing the CPU to batch work for a whole
	 * batch slice. (v2 queued it behind that batch task on this CPU, so a
	 * spinning thread waited a full batch slice after every inference
	 * slice.)
	 */
	if (prev && is_inference(prev) && (prev->scx.flags & SCX_TASK_QUEUED)) {
		prev->scx.slice = inf_slice_ns;
		stat_inc(STAT_INF_REQUEUE_LOCAL);
		return;
	}

	scx_bpf_dsq_move_to_local(BATCH_DSQ);
}

void BPF_STRUCT_OPS(mlsched_running, struct task_struct *p)
{
	s32 cpu = scx_bpf_task_cpu(p);

	if (is_inference(p)) {
		set_cpu_class(cpu, CLASS_INF);
		return;
	}

	set_cpu_class(cpu, CLASS_BATCH);
	last_batch_start = scx_bpf_now();
	if (time_before(vtime_now, p->scx.dsq_vtime))
		vtime_now = p->scx.dsq_vtime;
}

void BPF_STRUCT_OPS(mlsched_stopping, struct task_struct *p, bool runnable)
{
	set_cpu_class(scx_bpf_task_cpu(p), CLASS_IDLE);

	if (is_inference(p))
		return;
	/* Charge batch threads for the time they used, scaled by weight. */
	p->scx.dsq_vtime += (batch_slice_ns - p->scx.slice) * 100 / p->scx.weight;
}

void BPF_STRUCT_OPS(mlsched_enable, struct task_struct *p)
{
	p->scx.dsq_vtime = vtime_now;
}

s32 BPF_STRUCT_OPS_SLEEPABLE(mlsched_init)
{
	s32 ret;

	bpf_printk("mlsched: init, inf_slice=%llu batch_slice=%llu ns",
		   inf_slice_ns, batch_slice_ns);
	last_batch_start = scx_bpf_now();

	ret = scx_bpf_create_dsq(INF_DSQ, -1);
	if (ret)
		return ret;
	return scx_bpf_create_dsq(BATCH_DSQ, -1);
}

void BPF_STRUCT_OPS(mlsched_exit, struct scx_exit_info *ei)
{
	UEI_RECORD(uei, ei);
}

SCX_OPS_DEFINE(mlsched_ops,
	       .select_cpu		= (void *)mlsched_select_cpu,
	       .enqueue			= (void *)mlsched_enqueue,
	       .dispatch		= (void *)mlsched_dispatch,
	       .running			= (void *)mlsched_running,
	       .stopping		= (void *)mlsched_stopping,
	       .enable			= (void *)mlsched_enable,
	       .init			= (void *)mlsched_init,
	       .exit			= (void *)mlsched_exit,
	       .name			= "mlsched");
