#ifndef MEIOU_PERF_TRACE_H
#define MEIOU_PERF_TRACE_H

#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <time.h>

/* Sample and report on the same thread. -1 means unavailable; do not substitute
 * process CPU time or wall-clock time for a missing per-thread CPU clock. */
typedef struct {
	int64_t wall_ns;
	int64_t cpu_ns;
} perf_trace_stamp;

static inline perf_trace_stamp perf_trace_now(void)
{
	int saved_errno = errno;
	perf_trace_stamp stamp = {-1, -1};
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) == 0)
		stamp.wall_ns = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
#ifdef CLOCK_THREAD_CPUTIME_ID
	if (clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts) == 0)
		stamp.cpu_ns = (int64_t)ts.tv_sec * 1000000000LL + ts.tv_nsec;
#endif
	errno = saved_errno;
	return stamp;
}

static inline long long perf_trace_us(int64_t start, int64_t end)
{
	return start < 0 || end < start ? -1 : (long long)((end - start) / 1000);
}

/* Detailed [PERF_R4]/[PERF_R5] lines cost 15-20 ms each on the 115200 serial
 * console and sit on the monitor-exit path. Build with -DPERF_TRACE_VERBOSE=1
 * to re-enable them. */
#ifndef PERF_TRACE_VERBOSE
#define PERF_TRACE_VERBOSE 0
#endif

/* Collect all checkpoints before emitting one bounded line per group. This
 * keeps added output outside the intervals being diagnosed. */
static inline void perf_trace_report(const char *group, const char *const *names,
	const perf_trace_stamp *points, size_t count)
{
#if !PERF_TRACE_VERBOSE
	(void)group; (void)names; (void)points; (void)count;
	return;
#endif
	int saved_errno = errno;
	char line[1024];
	int n = snprintf(line, sizeof(line), "[PERF_R4] %s (wall_us/thread_cpu_us; -1=unavailable):", group);
	size_t used = n > 0 && (size_t)n < sizeof(line) ? (size_t)n : 0;
	for (size_t i = 0; i < count; ++i) {
		n = snprintf(line + used, sizeof(line) - used, " %s=%lld/%lld", names[i],
			perf_trace_us(points[i].wall_ns, points[i + 1].wall_ns),
			perf_trace_us(points[i].cpu_ns, points[i + 1].cpu_ns));
		if (n < 0 || (size_t)n >= sizeof(line) - used)
			break;
		used += (size_t)n;
	}
	line[used] = '\0';
	printf("%s\n", line);
	errno = saved_errno;
}

#endif
