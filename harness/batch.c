// batch.c - CPU-bound batch job with a measurable throughput.
//
// Runs T threads for D seconds. Each thread repeatedly sweeps its own
// working set (default 256 KiB, about half of a Zen 2 L2 cache) doing
// arithmetic, so the job is sensitive to cache pollution from preemption.
// Reports total work completed per second, and context-switch counts.
#define _GNU_SOURCE
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <time.h>
#include <unistd.h>

static int g_threads = 0;
static double g_dur_s = 30.0;
static size_t g_ws_kib = 256;
static atomic_int g_stop;

struct bt {
	int id;
	pthread_t th;
	uint64_t sweeps;
	struct rusage ru;
};

static void *batch_main(void *arg)
{
	struct bt *b = arg;
	char name[16];
	snprintf(name, sizeof(name), "batch-%d", b->id);
	prctl(PR_SET_NAME, name);

	size_t n = g_ws_kib * 1024 / sizeof(uint64_t);
	uint64_t *buf = malloc(n * sizeof(uint64_t));
	for (size_t i = 0; i < n; i++) buf[i] = i * 2654435761u;

	volatile uint64_t sink = 0;
	uint64_t acc = 1;
	while (!atomic_load_explicit(&g_stop, memory_order_relaxed)) {
		for (size_t i = 0; i < n; i += 8) {   // one access per 64-byte line
			acc = acc * 6364136223846793005ull + buf[i];
			buf[i] = acc;
		}
		b->sweeps++;
	}
	sink = acc;
	(void)sink;
	getrusage(RUSAGE_THREAD, &b->ru);
	free(buf);
	return NULL;
}

int main(int argc, char **argv)
{
	int opt;
	while ((opt = getopt(argc, argv, "t:d:k:h")) != -1) {
		switch (opt) {
		case 't': g_threads = atoi(optarg); break;
		case 'd': g_dur_s = atof(optarg); break;
		case 'k': g_ws_kib = (size_t)atol(optarg); break;
		default:
			fprintf(stderr, "usage: %s [-t threads (default nproc)] [-d dur_s] [-k ws_kib]\n", argv[0]);
			return 2;
		}
	}
	if (g_threads <= 0) g_threads = (int)sysconf(_SC_NPROCESSORS_ONLN);

	struct bt *bs = calloc(g_threads, sizeof(*bs));
	struct timespec a, z;
	clock_gettime(CLOCK_MONOTONIC, &a);
	for (int i = 0; i < g_threads; i++) {
		bs[i].id = i;
		pthread_create(&bs[i].th, NULL, batch_main, &bs[i]);
	}

	struct timespec d = { (time_t)g_dur_s, (long)((g_dur_s - (time_t)g_dur_s) * 1e9) };
	nanosleep(&d, NULL);
	atomic_store(&g_stop, 1);

	uint64_t sweeps = 0;
	long nvcsw = 0, nivcsw = 0;
	for (int i = 0; i < g_threads; i++) {
		pthread_join(bs[i].th, NULL);
		sweeps += bs[i].sweeps;
		nvcsw += bs[i].ru.ru_nvcsw;
		nivcsw += bs[i].ru.ru_nivcsw;
	}
	clock_gettime(CLOCK_MONOTONIC, &z);
	double secs = (z.tv_sec - a.tv_sec) + (z.tv_nsec - a.tv_nsec) / 1e9;

	printf("batch_threads=%d ws_kib=%zu batch_sweeps_per_s=%.1f "
	       "batch_nvcsw=%ld batch_nivcsw=%ld\n",
	       g_threads, g_ws_kib, sweeps / secs, nvcsw, nivcsw);
	return 0;
}
