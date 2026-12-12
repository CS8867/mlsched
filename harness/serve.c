// serve.c - synthetic ML serving loop with open-loop request arrivals.
//
// Each request: CPU burst (pre) -> wait for "GPU" -> CPU burst (post).
//   - CPU bursts are measured in *thread CPU time*, so a preempted burst
//     still does its full amount of work (like real compute).
//   - The GPU wait ends at a fixed wall-clock deadline (the GPU finishes on
//     its own schedule). In spin mode the thread busy-polls until the
//     deadline; in sleep mode it sleeps until the deadline and must then be
//     woken and scheduled.
//   - Waiting for the next request arrival uses the same mode.
//
// Arrivals are open-loop: request i has an intended arrival time fixed in
// advance (Poisson process). Latency = completion time - intended arrival
// time, so delays are never hidden by the load generator falling behind.
//
// Output: one line of key=value pairs on stdout (for scripts), and
// optionally every latency to a file (-o) for CDF plots.
#define _GNU_SOURCE
#include <errno.h>
#include <math.h>
#include <pthread.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

enum mode { MODE_SPIN, MODE_SLEEP };

static enum mode g_mode = MODE_SPIN;
static double g_rate = 200.0;       // total requests/s across workers
static long g_pre_us = 200;         // CPU burst before GPU wait
static long g_gpu_us = 2000;        // GPU wait
static long g_post_us = 200;        // CPU burst after GPU wait
static double g_dur_s = 30.0;       // measured duration
static double g_warm_s = 2.0;       // warm-up, excluded from stats
static int g_workers = 1;
static const char *g_out = NULL;
static unsigned g_seed = 42;

static uint64_t g_t0;               // common start time (ns, MONOTONIC)

static inline uint64_t now_ns(clockid_t c)
{
	struct timespec ts;
	clock_gettime(c, &ts);
	return (uint64_t)ts.tv_sec * 1000000000ull + ts.tv_nsec;
}

// Busy-work until this thread has consumed `us` microseconds of CPU time.
static void cpu_burst(long us)
{
	uint64_t end = now_ns(CLOCK_THREAD_CPUTIME_ID) + (uint64_t)us * 1000;
	volatile uint64_t x = 88172645463325252ull;
	while (now_ns(CLOCK_THREAD_CPUTIME_ID) < end)
		for (int i = 0; i < 64; i++) {
			x ^= x << 13; x ^= x >> 7; x ^= x << 17;
		}
}

// Wait until an absolute MONOTONIC deadline, by spinning or sleeping.
static void wait_until(uint64_t deadline_ns)
{
	if (g_mode == MODE_SPIN) {
		while (now_ns(CLOCK_MONOTONIC) < deadline_ns)
			;
	} else {
		struct timespec ts = {
			.tv_sec = deadline_ns / 1000000000ull,
			.tv_nsec = deadline_ns % 1000000000ull,
		};
		while (clock_nanosleep(CLOCK_MONOTONIC, TIMER_ABSTIME, &ts, NULL) == EINTR)
			;
	}
}

// Marker for the per-request demo watcher (demo/watch_req.bt attaches a
// uprobe here). It does nothing; the call itself is the signal.
// phase: 1 = compute (pre), 2 = GPU wait spinning, 3 = GPU wait sleeping,
//        4 = compute (post), 5 = done. arrival_ns is set for phase 1.
__attribute__((noipa)) void serve_mark(uint64_t req, int phase, uint64_t arrival_ns)
{
	__asm__ volatile("" : : "r"(req), "r"(phase), "r"(arrival_ns) : "memory");
}

struct worker {
	int id;
	pthread_t th;
	uint64_t *lat_ns;   // latencies of measured requests
	size_t n, cap;
	size_t late;        // requests that started after their arrival time
	struct rusage ru;   // per-thread context-switch counts
};

static void *worker_main(void *arg)
{
	struct worker *w = arg;
	char name[16];
	snprintf(name, sizeof(name), "serve-%d", w->id);
	prctl(PR_SET_NAME, name);

	// Each worker gets its own Poisson stream at rate/workers.
	unsigned seed = g_seed + 7919u * w->id;
	double mean_gap_ns = 1e9 * g_workers / g_rate;
	uint64_t end = g_t0 + (uint64_t)((g_warm_s + g_dur_s) * 1e9);
	uint64_t warm_end = g_t0 + (uint64_t)(g_warm_s * 1e9);
	double t = (double)g_t0;
	uint64_t req = 0;

	for (;;) {
		double u = (rand_r(&seed) + 1.0) / ((double)RAND_MAX + 2.0);
		t += -log(u) * mean_gap_ns;
		uint64_t arrival = (uint64_t)t;
		if (arrival >= end)
			break;

		if (now_ns(CLOCK_MONOTONIC) < arrival)
			wait_until(arrival);
		else
			w->late++;

		req++;
		serve_mark(req, 1, arrival);
		cpu_burst(g_pre_us);
		serve_mark(req, g_mode == MODE_SPIN ? 2 : 3, 0);
		wait_until(now_ns(CLOCK_MONOTONIC) + (uint64_t)g_gpu_us * 1000);
		serve_mark(req, 4, 0);
		cpu_burst(g_post_us);
		serve_mark(req, 5, 0);

		uint64_t done = now_ns(CLOCK_MONOTONIC);
		if (arrival >= warm_end) {
			if (w->n == w->cap) {
				w->cap = w->cap ? w->cap * 2 : 4096;
				w->lat_ns = realloc(w->lat_ns, w->cap * sizeof(uint64_t));
				if (!w->lat_ns) { perror("realloc"); exit(1); }
			}
			w->lat_ns[w->n++] = done - arrival;
		}
	}
	getrusage(RUSAGE_THREAD, &w->ru);
	return NULL;
}

static int cmp_u64(const void *a, const void *b)
{
	uint64_t x = *(const uint64_t *)a, y = *(const uint64_t *)b;
	return x < y ? -1 : x > y;
}

static double pct(const uint64_t *v, size_t n, double p)
{
	if (!n) return 0;
	size_t i = (size_t)(p / 100.0 * (n - 1) + 0.5);
	return v[i] / 1000.0; // us
}

static void usage(const char *p)
{
	fprintf(stderr,
		"usage: %s [-m spin|sleep] [-r rate] [-c pre_us] [-g gpu_us] [-C post_us]\n"
		"          [-d dur_s] [-W warm_s] [-w workers] [-s seed] [-o lat_file]\n", p);
	exit(2);
}

int main(int argc, char **argv)
{
	int opt;
	while ((opt = getopt(argc, argv, "m:r:c:g:C:d:W:w:s:o:h")) != -1) {
		switch (opt) {
		case 'm':
			if (!strcmp(optarg, "spin")) g_mode = MODE_SPIN;
			else if (!strcmp(optarg, "sleep")) g_mode = MODE_SLEEP;
			else usage(argv[0]);
			break;
		case 'r': g_rate = atof(optarg); break;
		case 'c': g_pre_us = atol(optarg); break;
		case 'g': g_gpu_us = atol(optarg); break;
		case 'C': g_post_us = atol(optarg); break;
		case 'd': g_dur_s = atof(optarg); break;
		case 'W': g_warm_s = atof(optarg); break;
		case 'w': g_workers = atoi(optarg); break;
		case 's': g_seed = (unsigned)atoi(optarg); break;
		case 'o': g_out = optarg; break;
		default: usage(argv[0]);
		}
	}
	if (g_rate <= 0 || g_workers < 1 || g_dur_s <= 0) usage(argv[0]);

	struct worker *ws = calloc(g_workers, sizeof(*ws));
	g_t0 = now_ns(CLOCK_MONOTONIC) + 50000000ull; // start 50 ms from now
	for (int i = 0; i < g_workers; i++) {
		ws[i].id = i;
		pthread_create(&ws[i].th, NULL, worker_main, &ws[i]);
	}

	size_t total = 0, late = 0;
	long nvcsw = 0, nivcsw = 0;
	for (int i = 0; i < g_workers; i++) {
		pthread_join(ws[i].th, NULL);
		total += ws[i].n;
		late += ws[i].late;
		nvcsw += ws[i].ru.ru_nvcsw;
		nivcsw += ws[i].ru.ru_nivcsw;
	}

	uint64_t *all = malloc((total ? total : 1) * sizeof(uint64_t));
	size_t k = 0;
	for (int i = 0; i < g_workers; i++) {
		memcpy(all + k, ws[i].lat_ns, ws[i].n * sizeof(uint64_t));
		k += ws[i].n;
	}
	qsort(all, total, sizeof(uint64_t), cmp_u64);

	if (g_out) {
		FILE *f = fopen(g_out, "w");
		if (!f) { perror(g_out); return 1; }
		for (size_t i = 0; i < total; i++)
			fprintf(f, "%.1f\n", all[i] / 1000.0);
		fclose(f);
	}

	double ideal_us = g_pre_us + g_gpu_us + g_post_us;
	printf("mode=%s rate=%g workers=%d pre_us=%ld gpu_us=%ld post_us=%ld "
	       "n=%zu late=%zu ideal_us=%.0f p50_us=%.1f p90_us=%.1f p99_us=%.1f "
	       "p999_us=%.1f max_us=%.1f serve_nvcsw=%ld serve_nivcsw=%ld\n",
	       g_mode == MODE_SPIN ? "spin" : "sleep", g_rate, g_workers,
	       g_pre_us, g_gpu_us, g_post_us, total, late, ideal_us,
	       pct(all, total, 50), pct(all, total, 90), pct(all, total, 99),
	       pct(all, total, 99.9), total ? all[total - 1] / 1000.0 : 0.0,
	       nvcsw, nivcsw);
	return 0;
}
