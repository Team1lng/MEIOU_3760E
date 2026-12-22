#include "monitor_exit_trace.h"

#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_MEMORY
#include <fcntl.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

/* One producer on the existing user-data loop. Never call into LVGL here.
 * All times use the R9 monotonic clock. No procfs I/O under the lock. */
enum { RECENT = 6 };
struct memory_targets {
	unsigned visit;
	long tid;
	uintptr_t site[MEM_SITE_COUNT];
};

struct sample {
	long long start_us, end_us;
	long free_kb, available, cached, active_file, inactive_file, dirty, writeback, shmem;
	long long minor, major;
	char page[MEM_SITE_COUNT + 1];
};

struct memory_history {
	struct memory_targets target;
	unsigned count;
	struct sample first, recent[RECENT];
	long long in_progress_us;
};

static struct memory_history history;
static pthread_mutex_t guard = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool sampling;
static struct cache_cycle {
	long long start_us, end_us;
	int write_ok;
} last_cycle = {-1, -1, -1};

static long long monotonic_us(void)
{
	struct timespec ts;
	if (clock_gettime(CLOCK_MONOTONIC, &ts) != 0)
		return -1;
	return (long long)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

#if PERF_TRACE_EXIT_SIGNAL_PIN
/* Only the UI changes the pin. The report worker reads a frozen copy.
 * Keep ownership across visits if an unlock fails. */
enum { PIN_NOT_ATTEMPTED = -2 };
static struct signal_pin_stats {
	long page_size, prior_locked_kb;
	long long flip_us, start_us, lock_us, unlock_us;
	int lock_rc, lock_errno, unlock_rc, unlock_errno;
	char before, after;
	bool carried;
} pin, saved_pin;
static bool pin_pending;
static void *locked_page;
static size_t locked_size;

bool monitor_signal_pin_pending(void)
{
	return pin_pending;
}
#endif

void monitor_memory_start(const uintptr_t sites[MEM_SITE_COUNT])
{
	int saved = errno;
	long tid = syscall(SYS_gettid);
#if PERF_TRACE_EXIT_SIGNAL_PIN
	pin = (struct signal_pin_stats){
		.page_size = -1, .prior_locked_kb = -1, .flip_us = -1, .start_us = -1,
		.lock_us = -1, .unlock_us = -1,
		.lock_rc = PIN_NOT_ATTEMPTED, .unlock_rc = PIN_NOT_ATTEMPTED,
		.before = '?', .after = '?', .carried = locked_page != NULL
	};
	pin_pending = sites[MEM_SIGNAL] && !pin.carried;
#endif
	pthread_mutex_lock(&guard);
	++history.target.visit;
	history.target.tid = tid;
	memcpy(history.target.site, sites, sizeof(history.target.site));
	history.count = 0;
	history.in_progress_us = -1;
	atomic_store(&sampling, true);
	pthread_mutex_unlock(&guard);
	errno = saved;
}

void monitor_memory_stop(void)
{
#if PERF_TRACE_EXIT_SIGNAL_PIN
	pin_pending = false;
#endif
	atomic_store(&sampling, false);
}

/* Same background thread as monitor_memory_tick. Include the preceding sync. */
void monitor_memory_cache_cycle(int write_ok)
{
	int saved = errno;
	long long now = monotonic_us();
	pthread_mutex_lock(&guard);
	if (write_ok < 0)
		last_cycle = (struct cache_cycle){now, -1, -1};
	else {
		last_cycle.end_us = now;
		last_cycle.write_ok = write_ok;
	}
	pthread_mutex_unlock(&guard);
	errno = saved;
}

/* Both files are small seq_file reports. Only parse complete fields. */
static void read_proc(const char *path, char *buf, size_t size)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC);
	ssize_t n = -1;
	if (fd >= 0) {
		do {
			n = read(fd, buf, size - 1);
		} while (n < 0 && errno == EINTR);
		close(fd);
	}
	buf[n > 0 ? n : 0] = '\0';
}

static long read_kb(const char *buf, const char *field)
{
	const char *p = strstr(buf, field);
	if (!p)
		return -1;
	p += strlen(field);
	while (*p == ' ' || *p == '\t') ++p;
	if (*p < '0' || *p > '9')
		return -1;
	char *end;
	errno = 0;
	long value = strtol(p, &end, 10);
	return !errno && !strncmp(end, " kB\n", 4) ? value : -1;
}

/* /proc/self/task/<tid>/stat fields 10 and 12 are this thread's counters.
 * Field 2 may contain spaces and parentheses. Require a full numeric field. */
static long long stat_count(const char *buf, unsigned field)
{
	const char *p = strrchr(buf, ')');
	if (!p || p[1] != ' ')
		return -1;
	p += 2;
	for (unsigned i = 3; i < field; ++i) {
		p = strchr(p, ' ');
		if (!p) return -1;
		++p;
	}
	if (*p < '0' || *p > '9') return -1;
	char *end;
	errno = 0;
	long long value = strtoll(p, &end, 10);
	return !errno && *end == ' ' ? value : -1;
}

static void capture(struct sample *s, const struct memory_targets *target)
{
	char buf[1536], path[64];
	s->minor = s->major = -1;
	if (target->tid > 0) {
		snprintf(path, sizeof(path), "/proc/self/task/%ld/stat", target->tid);
		read_proc(path, buf, sizeof(buf));
		s->minor = stat_count(buf, 10);
		s->major = stat_count(buf, 12);
	}
	read_proc("/proc/meminfo", buf, sizeof(buf));
	s->free_kb = read_kb(buf, "\nMemFree:");
	s->available = read_kb(buf, "\nMemAvailable:");
	s->cached = read_kb(buf, "\nCached:");
	s->active_file = read_kb(buf, "\nActive(file):");
	s->inactive_file = read_kb(buf, "\nInactive(file):");
	s->dirty = read_kb(buf, "\nDirty:");
	s->writeback = read_kb(buf, "\nWriteback:");
	s->shmem = read_kb(buf, "\nShmem:");

	/* Query just the page containing each function entry without touching it. */
	long size = sysconf(_SC_PAGESIZE);
	for (int i = 0; i < MEM_SITE_COUNT; ++i) {
		uintptr_t addr = target->site[i];
		unsigned char vec;
		s->page[i] = '?';
		if (addr && size > 0 && mincore((void *)(addr - addr % (uintptr_t)size), 1, &vec) == 0)
			s->page[i] = (vec & 1) ? '1' : '0';
	}
	s->page[MEM_SITE_COUNT] = '\0';
	s->end_us = monotonic_us();
}

void monitor_memory_tick(void)
{
	if (!atomic_load(&sampling)) return;
	int saved = errno;
	struct sample s = {0};
	pthread_mutex_lock(&guard);
	struct memory_targets target = history.target;
	bool active = atomic_load(&sampling);
	if (active) {
		s.start_us = monotonic_us();
		history.in_progress_us = s.start_us;
	}
	pthread_mutex_unlock(&guard);
	if (active) {
		capture(&s, &target);
		pthread_mutex_lock(&guard);
		/* A slow read can span navigation. Never mix different visits. */
		if (history.target.visit == target.visit) {
			history.in_progress_us = -1;
			if (!history.count) history.first = s;
			history.recent[history.count++ % RECENT] = s;
		}
		pthread_mutex_unlock(&guard);
	}
	errno = saved;
}

static void report_sample(long long cb, const char *label, const struct sample *s)
{
	printf("[PERF_R23] memory callback_us=%lld phase=%s start_us=%lld end_us=%lld"
	       " MemFree_kB=%ld MemAvailable_kB=%ld Cached_kB=%ld ActiveFile_kB=%ld InactiveFile_kB=%ld"
	       " Dirty_kB=%ld Writeback_kB=%ld Shmem_kB=%ld ui_minflt=%lld ui_majflt=%lld pages=%s\n",
	       cb, label, s->start_us, s->end_us, s->free_kb, s->available, s->cached,
	       s->active_file, s->inactive_file, s->dirty, s->writeback, s->shmem,
	       s->minor, s->major, s->page);
}

static long long difference(long long from, long long to)
{
	return from < 0 || to < from ? -1 : to - from;
}

#if PERF_TRACE_EXIT_SIGNAL_PIN
static char signal_page_resident(void)
{
	unsigned char vec;
	if (mincore(locked_page, locked_size, &vec) != 0) return '?';
	return (vec & 1) ? '1' : '0';
}

void monitor_signal_unpin(void)
{
	pin_pending = false;
	if (!locked_page) return;
	int saved = errno;
	long long start = monotonic_us();
	pin.unlock_rc = munlock(locked_page, locked_size);
	pin.unlock_errno = pin.unlock_rc ? errno : 0;
	pin.unlock_us = difference(start, monotonic_us());
	if (!pin.unlock_rc) locked_page = NULL;
	errno = saved;
}

void monitor_signal_pin(long long flip_us)
{
	if (!pin_pending || flip_us <= 0) return;
	pin_pending = false;
	int saved = errno;
	pin.flip_us = flip_us;
	pin.page_size = sysconf(_SC_PAGESIZE);
	/* Locks do not stack. Skip this visit if the process already has locked
	 * pages or its lock state cannot be established. */
	char buf[1024];
	read_proc("/proc/self/status", buf, sizeof(buf));
	pin.prior_locked_kb = read_kb(buf, "\nVmLck:");
	if (pin.page_size > 0 && pin.prior_locked_kb == 0) {
		/* The UI is the only writer of the target. No sampling mutex over I/O. */
		uintptr_t addr = history.target.site[MEM_SIGNAL];
		locked_size = (size_t)pin.page_size;
		locked_page = (void *)(addr - addr % locked_size);
		pin.before = signal_page_resident();
		pin.start_us = monotonic_us();
		pin.lock_rc = mlock(locked_page, locked_size);
		pin.lock_errno = pin.lock_rc ? errno : 0;
		pin.lock_us = difference(pin.start_us, monotonic_us());
		pin.after = signal_page_resident();
		/* The SDK kernel sets VM_LOCKED before populating the page. */
		if (pin.lock_rc) monitor_signal_unpin();
	}
	errno = saved;
}
#endif

/* Keep the R23 time boundary on the UI. Only the serial worker walks this
 * copy, even if the next monitor visit has already reset the live history. */
static struct memory_history saved_history;
static struct cache_cycle saved_cycle;
static struct sample saved_after;

void monitor_memory_snapshot(void)
{
	saved_after = (struct sample){.start_us = monotonic_us()};
#if PERF_TRACE_EXIT_SIGNAL_PIN
	saved_pin = pin;
#endif
	pthread_mutex_lock(&guard);
	saved_history = history;
	saved_cycle = last_cycle;
	pthread_mutex_unlock(&guard);
	capture(&saved_after, &saved_history.target);
}

void monitor_memory_report(long long callback_us, int64_t down_us)
{
	const struct memory_history *copy = &saved_history;
	const struct sample *after = &saved_after;
	const struct sample *before = NULL, *previous = NULL, *during = NULL;
	unsigned kept = copy->count < RECENT ? copy->count : RECENT;
	if (down_us < 0 || down_us > callback_us) down_us = -1;
	for (unsigned i = copy->count - kept; i < copy->count; ++i) {
		const struct sample *s = &copy->recent[i % RECENT];
		if (down_us < 0 || s->start_us < 0 || s->end_us < s->start_us) continue;
		if (s->end_us < down_us) {
			previous = before;
			before = s;
		} else if (s->start_us <= callback_us) {
			during = s;
		}
	}
	bool ordered = before && callback_us >= 0 && after->start_us >= callback_us && after->end_us >= after->start_us;
	printf("[PERF_R23] window callback_us=%lld down_us=%lld tid=%ld samples=%u"
	       " pre_age_us=%lld in_progress_us=%lld ui_minflt_delta=%lld ui_majflt_delta=%lld"
	       " pages=signal,event,down,up,state,recheck\n",
	       callback_us, (long long)down_us, copy->target.tid, copy->count,
	       before ? difference(before->end_us, down_us) : -1, copy->in_progress_us,
	       ordered ? difference(before->minor, after->minor) : -1,
	       ordered ? difference(before->major, after->major) : -1);
	printf("[PERF_R23] cache_cycle callback_us=%lld sync_start_us=%lld end_us=%lld write_ok=%d\n",
	       callback_us, saved_cycle.start_us, saved_cycle.end_us, saved_cycle.write_ok);
	/* A short visit can put the first sample in one of the slots below. */
	if (copy->count && (!before || copy->first.end_us != before->end_us) &&
	    (!previous || copy->first.end_us != previous->end_us) &&
	    (!during || copy->first.end_us != during->end_us))
		report_sample(callback_us, "first", &copy->first);
	if (previous) report_sample(callback_us, "previous", previous);
	if (before) report_sample(callback_us, "before", before);
	if (during) report_sample(callback_us, "overlap", during);
	report_sample(callback_us, "after", after);
#if PERF_TRACE_EXIT_SIGNAL_PIN
	const struct signal_pin_stats *p = &saved_pin;
	printf("[PERF_R29] signal_pin callback_us=%lld flip_us=%lld start_us=%lld"
	       " page_size=%ld prior_locked_kB=%ld carried=%d attempted=%d before=%c after=%c"
	       " lock_rc=%d lock_errno=%d lock_us=%lld unlock_rc=%d unlock_errno=%d unlock_us=%lld\n",
	       callback_us, p->flip_us, p->start_us, p->page_size, p->prior_locked_kb,
	       p->carried, p->lock_rc != PIN_NOT_ATTEMPTED, p->before, p->after,
	       p->lock_rc, p->lock_errno, p->lock_us,
	       p->unlock_rc, p->unlock_errno, p->unlock_us);
#endif
}
#endif
