#include "monitor_exit_trace.h"

#if PERF_TRACE_VERBOSE
#include "ak_thread.h"
#include <stdatomic.h>
#include <string.h>
#if PERF_TRACE_EXIT_USAGE || PERF_TRACE_EXIT_HANDOFF_USAGE || PERF_TRACE_EXIT_PHASE_USAGE
#include <sys/resource.h>

/* The board's uClibc omits the Linux selector in sys/resource.h. Use the
 * SDK kernel's value, as in the existing PNG header diagnostic. */
#if defined(__linux__) && !defined(RUSAGE_THREAD)
#define RUSAGE_THREAD 1
#endif
#endif

/* Keep the last few completed ADC calls on this monitor page. Their monotonic
 * intervals can be compared directly to the R6 touch-read and callback lines. */
enum { ADC_HISTORY_SIZE = 8 };
static struct monitor_adc_timing history[ADC_HISTORY_SIZE];
static unsigned next_adc, adc_count;
#if PERF_TRACE_EXIT_PHASE_USAGE
/* Last completed LVGL task callbacks during a manual monitor visit. Each
 * sample attributes wall/CPU time and thread page faults to one task. */
struct monitor_task_timing {
	perf_trace_stamp start, end;
	uintptr_t cb;
	const char *name;
	uint32_t period;
	int prio;
	unsigned long long index;
	int64_t minflt, majflt, nvcsw, nivcsw;
	int64_t probe_wall_ns, probe_cpu_ns;
	int event_type;
	unsigned long event_arg;
	bool have_usage, have_event;
};
struct monitor_task_name {
	uintptr_t cb;
	const char *name;
};
static struct monitor_task_name task_names[16];
static unsigned task_name_count;
static struct monitor_task_timing task_history[MONITOR_TASK_HISTORY_SIZE];
static unsigned next_task, task_count;
static struct monitor_task_timing task_slow[MONITOR_TASK_SLOW_SIZE];
static unsigned task_slow_count;
static unsigned long long task_seq;
struct monitor_task_active {
	bool active;
	uintptr_t cb;
	const char *name;
	uint32_t period;
	int prio;
	struct monitor_usage_point usage;
	perf_trace_stamp start;
	int event_type;
	unsigned long event_arg;
	bool have_event;
};
static struct monitor_task_active task_active;
static perf_trace_stamp handler_last_end;
static bool handler_last_valid;
static struct monitor_usage_point enter_usage[2];
#endif
static enum { INACTIVE, RECORDING, ARMED, WAITING_FOR_FLIP } phase;
static perf_trace_stamp exit_callback;
#if PERF_TRACE_EXIT_USAGE
static struct monitor_usage_point ui[MON_EXIT_POINT_COUNT];
#endif

/* The UI owns all live measurements. A single slot bounds memory and keeps
 * slow serial output off the next transition. sem_post publishes all module
 * snapshots together. The worker releases them only after its final read.
 * Allow 10 exit groups plus clock, optional mailbox, shortcuts and icons. */
enum { MAX_GROUPS = 14, MAX_FIELDS = 9, REPORT_TIMEOUT_US = 10000000 };
struct trace_group {
	const char *title, *names[MAX_FIELDS];
	perf_trace_stamp points[MAX_FIELDS + 1];
	size_t count;
};
static struct {
	perf_trace_stamp callback, enter[STANDBY_POINT_COUNT];
	long long up_us, first_us, ready_us, flush_us, submit_us;
	long long heavy_start_us, heavy_end_us, status_start_us;
	struct monitor_widget_cost widgets;
	bool have_widgets;
	const char *status;
	unsigned dropped, omitted, group_count;
	struct trace_group groups[MAX_GROUPS];
	struct monitor_hang_timing hang;
	unsigned adc_count;
	struct monitor_adc_timing adc[ADC_HISTORY_SIZE];
#if PERF_TRACE_EXIT_PHASE_USAGE
	unsigned task_count, slow_count;
	struct monitor_task_timing tasks[MONITOR_TASK_HISTORY_SIZE];
	struct monitor_task_timing slow[MONITOR_TASK_SLOW_SIZE];
	struct monitor_usage_point enter_usage[2];
#endif
#if PERF_TRACE_EXIT_USAGE
	struct monitor_usage_point usage[MON_EXIT_POINT_COUNT];
#endif
#if PERF_TRACE_EXIT_MEMORY
	int64_t down_us;
#endif
} report;
static sem_t report_ready;
static atomic_bool worker_ready, slot_busy;
static bool owns_slot, captured, clock_page, scheduled, widgets_armed;
static unsigned dropped;

#if PERF_TRACE_EXIT_USAGE || PERF_TRACE_EXIT_HANDOFF_USAGE || PERF_TRACE_EXIT_PHASE_USAGE
#ifdef RUSAGE_THREAD
static int64_t usage_time_us(struct timeval t)
{
	if (t.tv_sec < 0 || t.tv_usec < 0 || t.tv_usec >= 1000000 ||
	    (uint64_t)t.tv_sec > (uint64_t)(INT64_MAX - t.tv_usec) / 1000000)
		return -1;
	return (int64_t)t.tv_sec * 1000000 + t.tv_usec;
}
#endif

void monitor_usage_capture(struct monitor_usage_point *p, perf_trace_stamp at)
{
	int saved_errno = errno;
	p->at = at;
	p->present = true;
#ifdef RUSAGE_THREAD
	struct rusage r;
	if (getrusage(RUSAGE_THREAD, &r) == 0) {
		p->user_us = usage_time_us(r.ru_utime);
		p->system_us = usage_time_us(r.ru_stime);
		p->minflt = r.ru_minflt;
		p->majflt = r.ru_majflt;
		p->nvcsw = r.ru_nvcsw;
		p->nivcsw = r.ru_nivcsw;
	} else
#endif
	{
		p->user_us = p->system_us = -1;
		p->minflt = p->majflt = p->nvcsw = p->nivcsw = -1;
	}
	p->ready = perf_trace_now();
	errno = saved_errno;
}

static long long usage_delta(int64_t from, int64_t to)
{
	return from < 0 || to < from ? -1 : to - from;
}

#if PERF_TRACE_EXIT_USAGE || PERF_TRACE_EXIT_HANDOFF_USAGE
void monitor_usage_report(long long callback_us, const char *thread, const char *name,
	const struct monitor_usage_point *from, const struct monitor_usage_point *to)
{
	if (!from->present || !to->present)
		return;
	/* Boundary-to-boundary times include the leading probe. Counter reads
	 * occur inside the two probes, so expose both costs for attribution. */
	printf(
#if PERF_TRACE_EXIT_HANDOFF
	       "[PERF_R25] usage start_us=%lld end_us=%lld "
#else
	       "[PERF_R22] usage "
#endif
	       "callback_us=%lld thread=%s phase=%s wall_us=%lld cpu_us=%lld"
	       " utime_us=%lld stime_us=%lld minflt=%lld majflt=%lld nvcsw=%lld nivcsw=%lld"
	       " probe_us=%lld end_probe_us=%lld\n",
#if PERF_TRACE_EXIT_HANDOFF
	       perf_trace_us(0, from->at.wall_ns), perf_trace_us(0, to->at.wall_ns),
#endif
	       callback_us, thread, name, MONITOR_TRACE_PAIR(from->at, to->at),
	       usage_delta(from->user_us, to->user_us), usage_delta(from->system_us, to->system_us),
	       usage_delta(from->minflt, to->minflt), usage_delta(from->majflt, to->majflt),
	       usage_delta(from->nvcsw, to->nvcsw), usage_delta(from->nivcsw, to->nivcsw),
	       perf_trace_us(from->at.wall_ns, from->ready.wall_ns),
	       perf_trace_us(to->at.wall_ns, to->ready.wall_ns));
}
#endif

#endif /* counter capture helpers */

#if PERF_TRACE_EXIT_PHASE_USAGE
static int64_t usage_sum(int64_t sum, int64_t delta)
{
	return sum < 0 || delta < 0 || delta > INT64_MAX - sum ? -1 : sum + delta;
}

perf_trace_stamp monitor_usage_cost_end(struct monitor_usage_cost *cost,
	const struct monitor_usage_point *start, perf_trace_stamp at)
{
	struct monitor_usage_point end;
	monitor_usage_capture(&end, at);
	if (!start->present)
		return end.ready;
	++cost->calls;
	monitor_trace_add_duration(&cost->work, start->ready, end.at);
	monitor_trace_add_duration(&cost->probes, start->at, start->ready);
	monitor_trace_add_duration(&cost->probes, end.at, end.ready);
	int64_t user = usage_delta(start->user_us, end.user_us);
	int64_t system = usage_delta(start->system_us, end.system_us);
	int64_t minor = usage_delta(start->minflt, end.minflt);
	int64_t major = usage_delta(start->majflt, end.majflt);
	int64_t voluntary = usage_delta(start->nvcsw, end.nvcsw);
	int64_t involuntary = usage_delta(start->nivcsw, end.nivcsw);
	cost->user_us = usage_sum(cost->user_us, user);
	cost->system_us = usage_sum(cost->system_us, system);
	cost->minflt = usage_sum(cost->minflt, minor);
	cost->majflt = usage_sum(cost->majflt, major);
	cost->nvcsw = usage_sum(cost->nvcsw, voluntary);
	cost->nivcsw = usage_sum(cost->nivcsw, involuntary);
	if (user < 0 || system < 0 || minor < 0 || major < 0 || voluntary < 0 || involuntary < 0 ||
	    start->ready.wall_ns < 0 || end.at.wall_ns < start->ready.wall_ns ||
	    start->ready.cpu_ns < 0 || end.at.cpu_ns < start->ready.cpu_ns ||
	    cost->probes.wall_ns < 0 || cost->probes.cpu_ns < 0)
		++cost->invalid;
	if (start->ready.wall_ns >= 0 && end.at.wall_ns >= start->ready.wall_ns &&
	    (!cost->have_slow || end.at.wall_ns - start->ready.wall_ns >
	     cost->slow_end.wall_ns - cost->slow_start.wall_ns)) {
		cost->have_slow = true;
		cost->slow_start = start->ready;
		cost->slow_end = end.at;
		cost->slow_majflt = major;
	}
	perf_trace_stamp post_at = perf_trace_now();
	struct monitor_usage_point post;
	monitor_usage_capture(&post, post_at);
	perf_trace_stamp ret = perf_trace_now();
	if (end.present && post.present) {
		cost->have_post = true;
		cost->account_wall_ns = usage_sum(cost->account_wall_ns,
			monitor_trace_add_ns(0, end.ready.wall_ns, post_at.wall_ns));
		cost->account_cpu_ns = usage_sum(cost->account_cpu_ns,
			monitor_trace_add_ns(0, end.ready.cpu_ns, post_at.cpu_ns));
		cost->post_probe_wall_ns = usage_sum(cost->post_probe_wall_ns,
			monitor_trace_add_ns(0, post.at.wall_ns, post.ready.wall_ns));
		cost->post_probe_cpu_ns = usage_sum(cost->post_probe_cpu_ns,
			monitor_trace_add_ns(0, post.at.cpu_ns, post.ready.cpu_ns));
		cost->tail_wall_ns = usage_sum(cost->tail_wall_ns,
			monitor_trace_add_ns(0, post.ready.wall_ns, ret.wall_ns));
		cost->tail_cpu_ns = usage_sum(cost->tail_cpu_ns,
			monitor_trace_add_ns(0, post.ready.cpu_ns, ret.cpu_ns));
		cost->post_minflt = usage_sum(cost->post_minflt, usage_delta(end.minflt, post.minflt));
		cost->post_majflt = usage_sum(cost->post_majflt, usage_delta(end.majflt, post.majflt));
		cost->post_nvcsw = usage_sum(cost->post_nvcsw, usage_delta(end.nvcsw, post.nvcsw));
		cost->post_nivcsw = usage_sum(cost->post_nivcsw, usage_delta(end.nivcsw, post.nivcsw));
	}
	return ret;
}

void monitor_usage_cost_report(long long callback_us, const char *name,
	const struct monitor_usage_cost *cost)
{
	if (!cost->calls) return;
	const perf_trace_stamp zero = {0, 0};
	/* Work excludes capture spans. Counters are read within each probe and
	 * can include part of its cost; switches alone do not identify I/O waits. */
	printf("[PERF_R30] usage callback_us=%lld phase=%s calls=%u invalid=%u"
	       " wall_us=%lld cpu_us=%lld utime_us=%lld stime_us=%lld minflt=%lld majflt=%lld"
	       " nvcsw=%lld nivcsw=%lld probe_wall_us=%lld probe_cpu_us=%lld"
	       " max_start_us=%lld max_end_us=%lld max_wall_us=%lld max_majflt=%lld"
	       " account_wall_us=%lld account_cpu_us=%lld post_probe_wall_us=%lld tail_wall_us=%lld"
	       " post_minflt=%lld post_majflt=%lld post_nvcsw=%lld post_nivcsw=%lld\n",
	       callback_us, name, cost->calls, cost->invalid,
	       MONITOR_TRACE_PAIR(zero, cost->work), (long long)cost->user_us, (long long)cost->system_us,
	       (long long)cost->minflt, (long long)cost->majflt,
	       (long long)cost->nvcsw, (long long)cost->nivcsw, MONITOR_TRACE_PAIR(zero, cost->probes),
	       cost->have_slow ? perf_trace_us(0, cost->slow_start.wall_ns) : -1LL,
	       cost->have_slow ? perf_trace_us(0, cost->slow_end.wall_ns) : -1LL,
	       cost->have_slow ? perf_trace_us(cost->slow_start.wall_ns, cost->slow_end.wall_ns) : -1LL,
	       cost->have_slow ? (long long)cost->slow_majflt : -1LL,
	       cost->have_post ? perf_trace_us(0, cost->account_wall_ns) : -1LL,
	       cost->have_post ? perf_trace_us(0, cost->account_cpu_ns) : -1LL,
	       cost->have_post ? perf_trace_us(0, cost->post_probe_wall_ns) : -1LL,
	       cost->have_post ? perf_trace_us(0, cost->tail_wall_ns) : -1LL,
	       cost->have_post ? (long long)cost->post_minflt : -1LL,
	       cost->have_post ? (long long)cost->post_majflt : -1LL,
	       cost->have_post ? (long long)cost->post_nvcsw : -1LL,
	       cost->have_post ? (long long)cost->post_nivcsw : -1LL);
}

void monitor_exit_usage_pair_report(long long callback_us, const char *phase,
	const struct monitor_usage_point *from, const struct monitor_usage_point *to)
{
	if (!from->present || !to->present)
		return;
	printf("[PERF_R34] usage callback_us=%lld phase=%s wall_us=%lld cpu_us=%lld"
	       " minflt=%lld majflt=%lld nvcsw=%lld nivcsw=%lld"
	       " probe_us=%lld end_probe_us=%lld\n",
	       callback_us, phase, MONITOR_TRACE_PAIR(from->at, to->at),
	       usage_delta(from->minflt, to->minflt), usage_delta(from->majflt, to->majflt),
	       usage_delta(from->nvcsw, to->nvcsw), usage_delta(from->nivcsw, to->nivcsw),
	       perf_trace_us(from->at.wall_ns, from->ready.wall_ns),
	       perf_trace_us(to->at.wall_ns, to->ready.wall_ns));
}
#endif

#if PERF_TRACE_EXIT_PHASE_USAGE
struct _lv_task_t;
extern void _lv_indev_read_task(struct _lv_task_t *);
extern void _lv_disp_refr_task(struct _lv_task_t *);

static const char *task_name_lookup(uintptr_t cb)
{
	for (unsigned i = 0; i < task_name_count; ++i)
		if (task_names[i].cb == cb)
			return task_names[i].name;
	if (cb == (uintptr_t)_lv_indev_read_task)
		return "indev_read";
	if (cb == (uintptr_t)_lv_disp_refr_task)
		return "disp_refr";
	return "unknown";
}

static int64_t task_wall_ns(const struct monitor_task_timing *s)
{
	return s->start.wall_ns < 0 || s->end.wall_ns < s->start.wall_ns
		? -1 : s->end.wall_ns - s->start.wall_ns;
}

static void task_history_add(struct monitor_task_timing *sample)
{
	sample->index = ++task_seq;
	task_history[next_task] = *sample;
	next_task = (next_task + 1) % MONITOR_TASK_HISTORY_SIZE;
	if (task_count < MONITOR_TASK_HISTORY_SIZE)
		++task_count;
	int64_t wall = task_wall_ns(sample);
	if (wall < 0)
		return;
	unsigned pos;
	if (task_slow_count < MONITOR_TASK_SLOW_SIZE) {
		pos = task_slow_count++;
	} else {
		unsigned worst = 0;
		int64_t worst_wall = task_wall_ns(&task_slow[0]);
		for (unsigned i = 1; i < task_slow_count; ++i) {
			int64_t w = task_wall_ns(&task_slow[i]);
			if (w < worst_wall) {
				worst_wall = w;
				worst = i;
			}
		}
		if (wall <= worst_wall)
			return;
		pos = worst;
	}
	while (pos > 0 && task_wall_ns(&task_slow[pos - 1]) < wall) {
		task_slow[pos] = task_slow[pos - 1];
		--pos;
	}
	task_slow[pos] = *sample;
}

void monitor_exit_task_register(uintptr_t cb, const char *name)
{
	if (!cb || !name)
		return;
	for (unsigned i = 0; i < task_name_count; ++i)
		if (task_names[i].cb == cb)
			return;
	if (task_name_count >= sizeof(task_names) / sizeof(task_names[0]))
		return;
	task_names[task_name_count].cb = cb;
	task_names[task_name_count].name = name;
	++task_name_count;
}

void monitor_exit_task_begin(uintptr_t cb, uint32_t period, int prio)
{
	if (phase != RECORDING || task_active.active)
		return;
	perf_trace_stamp at = perf_trace_now();
	task_active.active = true;
	task_active.cb = cb;
	task_active.name = task_name_lookup(cb);
	task_active.period = period;
	task_active.prio = prio;
	task_active.event_type = -1;
	task_active.event_arg = 0;
	task_active.have_event = false;
	monitor_usage_capture(&task_active.usage, at);
	task_active.start = task_active.usage.ready;
}

void monitor_exit_task_end(void)
{
	if (!task_active.active)
		return;
	task_active.active = false;
	perf_trace_stamp at = perf_trace_now();
	struct monitor_usage_point endp;
	monitor_usage_capture(&endp, at);
	struct monitor_task_timing sample;
	memset(&sample, 0, sizeof(sample));
	sample.start = task_active.start;
	sample.end = at;
	sample.cb = task_active.cb;
	sample.name = task_active.name;
	sample.period = task_active.period;
	sample.prio = task_active.prio;
	sample.event_type = task_active.event_type;
	sample.event_arg = task_active.event_arg;
	sample.have_event = task_active.have_event;
	int64_t probe_wall = monitor_trace_add_ns(0, task_active.usage.at.wall_ns,
		task_active.usage.ready.wall_ns);
	int64_t probe_cpu = monitor_trace_add_ns(0, task_active.usage.at.cpu_ns,
		task_active.usage.ready.cpu_ns);
	sample.probe_wall_ns = monitor_trace_add_ns(probe_wall, at.wall_ns, endp.ready.wall_ns);
	sample.probe_cpu_ns = monitor_trace_add_ns(probe_cpu, at.cpu_ns, endp.ready.cpu_ns);
	if (task_active.usage.present && endp.present) {
		sample.have_usage = true;
		sample.minflt = usage_delta(task_active.usage.minflt, endp.minflt);
		sample.majflt = usage_delta(task_active.usage.majflt, endp.majflt);
		sample.nvcsw = usage_delta(task_active.usage.nvcsw, endp.nvcsw);
		sample.nivcsw = usage_delta(task_active.usage.nivcsw, endp.nivcsw);
	}
	task_history_add(&sample);
}

void monitor_exit_task_event(int type, unsigned long arg1)
{
	if (!task_active.active)
		return;
	task_active.have_event = true;
	task_active.event_type = type;
	task_active.event_arg = arg1;
}

void monitor_exit_handler_begin(void)
{
	if (phase != RECORDING)
		return;
	perf_trace_stamp now = perf_trace_now();
	if (handler_last_valid && handler_last_end.wall_ns >= 0 &&
	    now.wall_ns >= handler_last_end.wall_ns &&
	    now.wall_ns - handler_last_end.wall_ns >= 20000000LL) {
		struct monitor_task_timing sample;
		memset(&sample, 0, sizeof(sample));
		sample.start = handler_last_end;
		sample.end = now;
		sample.name = "handler_gap";
		sample.event_type = -1;
		task_history_add(&sample);
	}
}

void monitor_exit_handler_end(void)
{
	if (phase != RECORDING) {
		handler_last_valid = false;
		return;
	}
	handler_last_end = perf_trace_now();
	handler_last_valid = true;
}
#endif

#if PERF_TRACE_EXIT_USAGE
void monitor_exit_usage_mark(enum monitor_exit_point point, perf_trace_stamp at)
{
	if ((unsigned)point >= MON_EXIT_POINT_COUNT)
		return;
	/* The callback arms navigation before quit. The monitor-to-standby
	 * transition then advances the collector before calling enter. */
	if (point < MON_EXIT_VIDEO_BEGIN) {
		if (phase != RECORDING) return;
	} else if (point < MON_EXIT_ENTER_CALL) {
		if (phase != ARMED) return;
	} else if (phase != WAITING_FOR_FLIP) {
		return;
	}
	monitor_usage_capture(&ui[point], at);
}

static void report_ui_usage(long long callback_us)
{
	/* Each name covers the previous checkpoint up to this one. Do not
	 * bridge a missing checkpoint (e.g. shutdown already pending). */
	static const char *const names[MON_EXIT_POINT_COUNT] = {
		[MON_EXIT_BEFORE_LOG] = "freeze", [MON_EXIT_AFTER_LOG] = "callback_log",
		[MON_EXIT_HANG] = "mode_check", [MON_EXIT_HUNG] = "hang_send",
		[MON_EXIT_LAYOUT] = "before_layout", [MON_EXIT_VIDEO_BEGIN] = "layout_to_video",
		[MON_EXIT_VIDEO_END] = "video_stop", [MON_EXIT_WORKER_BEGIN] = "audio_light",
		[MON_EXIT_WORKER_END] = "worker", [MON_EXIT_ENTER_CALL] = "worker_to_enter",
		[MON_EXIT_ENTER_BEGIN] = "enter_dispatch", [MON_EXIT_ENTER_END] = "standby_body",
		[MON_EXIT_FRAME_ENTER] = "standby_tail", [MON_EXIT_RENDER] = "wait_refresh",
		[MON_EXIT_FLUSH] = "draw_flush"
	};
	for (unsigned i = 1; i < MON_EXIT_POINT_COUNT; ++i)
		monitor_usage_report(callback_us, "ui", names[i], &report.usage[i - 1], &report.usage[i]);
}
#endif

void monitor_exit_trace_layout(bool manual_monitor, bool monitor_to_standby)
{
#if PERF_TRACE_EXIT_MEMORY
	if (phase == RECORDING)
		monitor_memory_stop();
#endif
	if (phase == ARMED && monitor_to_standby) {
		if (!owns_slot)
			monitor_touch_trace_reset();
		phase = WAITING_FOR_FLIP;
		return;
	}
	if (phase == WAITING_FOR_FLIP)
		monitor_exit_report_cancel();
	if (phase == ARMED && owns_slot) {
		/* The route changed before standby started. */
		owns_slot = false;
		atomic_store(&slot_busy, false);
		++dropped;
	}
	phase = manual_monitor ? RECORDING : INACTIVE;
#if PERF_TRACE_EXIT_USAGE
	if (manual_monitor) {
		for (unsigned i = 0; i < MON_EXIT_POINT_COUNT; ++i)
			ui[i].present = false;
	}
#endif
#if PERF_TRACE_EXIT_PHASE_USAGE
	task_active.active = false;
	handler_last_valid = false;
	if (manual_monitor) {
		next_task = task_count = task_slow_count = 0;
		task_seq = 0;
		enter_usage[0].present = enter_usage[1].present = false;
	}
#endif
	next_adc = adc_count = 0;
	monitor_touch_trace_reset();
}

bool monitor_exit_trace_recording(void)
{
	return phase == RECORDING;
}

struct monitor_adc_timing *monitor_exit_trace_adc_begin(void)
{
	if (phase != RECORDING)
		return NULL;
	struct monitor_adc_timing *adc = &history[next_adc];
	next_adc = (next_adc + 1) % ADC_HISTORY_SIZE;
	if (adc_count < ADC_HISTORY_SIZE)
		++adc_count;
	adc->parsed = (perf_trace_stamp){-1, -1};
	adc->start = perf_trace_now();
	return adc;
}

void monitor_exit_trace_arm(perf_trace_stamp callback, const struct monitor_hang_timing *timing)
{
	if (phase == RECORDING) {
#if PERF_TRACE_EXIT_MEMORY
		monitor_memory_stop();
#endif
		exit_callback = callback;
		phase = ARMED;
		captured = clock_page = scheduled = widgets_armed = false;
		owns_slot = atomic_load(&worker_ready) && !atomic_exchange(&slot_busy, true);
		if (!owns_slot) {
			++dropped;
			return;
		}
		report.callback = callback;
		report.hang = *timing;
		report.group_count = report.omitted = 0;
		report.up_us = report.first_us = report.ready_us = -1;
		report.flush_us = report.submit_us = -1;
		report.heavy_start_us = report.heavy_end_us = report.status_start_us = -1;
		report.have_widgets = false;
		for (unsigned i = 0; i < STANDBY_POINT_COUNT; ++i)
			report.enter[i] = (perf_trace_stamp){-1, -1};
	}
}

#if PERF_TRACE_EXIT_HANDOFF
long long monitor_exit_armed_us(void)
{
	return phase == ARMED ? perf_trace_us(0, exit_callback.wall_ns) : -1;
}
#endif

bool monitor_exit_trace_pending(void)
{
	return phase == WAITING_FOR_FLIP;
}

bool monitor_exit_collecting(void)
{
	return phase == ARMED || phase == WAITING_FOR_FLIP;
}

void monitor_exit_group(const char *group, const char *const *names,
	const perf_trace_stamp *points, size_t count)
{
	if (!monitor_exit_collecting()) {
		perf_trace_report(group, names, points, count);
		return;
	}
	if (!owns_slot)
		return;
	if (report.group_count == MAX_GROUPS || count > MAX_FIELDS) {
		++report.omitted;
		return;
	}
	struct trace_group *g = &report.groups[report.group_count++];
	g->title = group;
	g->count = count;
	memcpy(g->names, names, count * sizeof(*names));
	memcpy(g->points, points, (count + 1) * sizeof(*points));
}

void monitor_exit_enter_mark(enum standby_point point, perf_trace_stamp at)
{
	if (phase == WAITING_FOR_FLIP && owns_slot && (unsigned)point < STANDBY_POINT_COUNT) {
		report.enter[point] = at;
#if PERF_TRACE_EXIT_PHASE_USAGE
		if (point == STANDBY_CALL || point == STANDBY_BEGIN)
			monitor_usage_capture(&enter_usage[point == STANDBY_CALL ? 0 : 1], at);
#endif
	}
}

void monitor_exit_expect_widgets(bool clock, bool task_created)
{
	if (phase == WAITING_FOR_FLIP) {
		clock_page = clock;
		scheduled = task_created;
	}
}

bool monitor_exit_widgets_pending(void)
{
	return phase == WAITING_FOR_FLIP && owns_slot && clock_page && scheduled && !widgets_armed;
}

void monitor_exit_heavy_snapshot(perf_trace_stamp start, perf_trace_stamp end,
	const struct monitor_widget_cost *cost)
{
	if (!monitor_exit_widgets_pending())
		return;
	report.heavy_start_us = perf_trace_us(0, start.wall_ns);
	report.heavy_end_us = perf_trace_us(0, end.wall_ns);
	report.widgets = *cost;
	report.have_widgets = true;
}

void monitor_exit_widgets_ready(perf_trace_stamp status_start, perf_trace_stamp status_end)
{
	if (phase != WAITING_FOR_FLIP || !clock_page || !scheduled || widgets_armed)
		return;
	if (!owns_slot) {
		phase = INACTIVE;
		return;
	}
	report.status_start_us = perf_trace_us(0, status_start.wall_ns);
	report.ready_us = perf_trace_us(0, status_end.wall_ns);
	widgets_armed = true;
	monitor_widgets_frame_arm();
}

/* Keep the old R23 after-sample boundary. Never defer reading mutable UI or
 * FB records until the reporting thread runs. */
static void snapshot_exit(void)
{
	int saved_errno = errno;
#if PERF_TRACE_EXIT_MEMORY
	report.down_us = monitor_touch_frozen_down_us();
	monitor_memory_snapshot();
#endif
	report.up_us = monitor_touch_snapshot();
	report.first_us = monitor_frame_snapshot();
	monitor_shutdown_snapshot();
#if PERF_TRACE_EXIT_USAGE
	memcpy(report.usage, ui, sizeof(ui));
#endif
	report.adc_count = adc_count;
	for (unsigned i = 0; i < adc_count; ++i)
		report.adc[i] = history[(next_adc + ADC_HISTORY_SIZE - adc_count + i) % ADC_HISTORY_SIZE];
#if PERF_TRACE_EXIT_PHASE_USAGE
	report.task_count = task_count;
	for (unsigned i = 0; i < task_count; ++i)
		report.tasks[i] = task_history[(next_task + MONITOR_TASK_HISTORY_SIZE - task_count + i) %
			MONITOR_TASK_HISTORY_SIZE];
	report.slow_count = task_slow_count;
	for (unsigned i = 0; i < task_slow_count; ++i)
		report.slow[i] = task_slow[i];
	report.enter_usage[0] = enter_usage[0];
	report.enter_usage[1] = enter_usage[1];
#endif
	captured = true;
	errno = saved_errno;
}

static void finish_report(const char *reason)
{
	if (widgets_armed) {
		bool submitted = monitor_widgets_frame_get(&report.flush_us, &report.submit_us, reason != NULL);
		if (submitted) {
			bool ordered = report.first_us >= 0 && report.ready_us >= report.first_us &&
				report.flush_us >= report.ready_us && report.submit_us >= report.flush_us;
			reason = ordered ? "complete" : "invalid_time";
			if (!ordered)
				report.submit_us = -1;
		}
	}
	if (!reason)
		return;
	phase = INACTIVE;
	if (!owns_slot)
		return;
	if (!captured)
		snapshot_exit();
	report.status = reason;
	report.dropped = dropped;
	owns_slot = false;
	int saved_errno = errno;
	if (sem_post(&report_ready) == 0) {
		dropped = 0;
	} else {
		++dropped;
		atomic_store(&slot_busy, false);
	}
	errno = saved_errno;
}

void monitor_exit_report_poll(bool first_presented)
{
	if (phase != WAITING_FOR_FLIP)
		return;
	if (first_presented && owns_slot && !captured)
		snapshot_exit();
	const char *reason = NULL;
	long long elapsed = perf_trace_us(exit_callback.wall_ns, perf_trace_now().wall_ns);
	if (first_presented && !clock_page)
		reason = "non_clock";
	else if (first_presented && !scheduled)
		reason = "no_task";
	else if (elapsed < 0 || elapsed >= REPORT_TIMEOUT_US)
		reason = elapsed < 0 ? "invalid_time" : "timeout";
	finish_report(reason);
}

void monitor_exit_report_cancel(void)
{
	if (phase == WAITING_FOR_FLIP)
		finish_report("interrupted");
}

static long long since_up(long long submitted)
{
	long long cb = perf_trace_us(0, report.callback.wall_ns);
	return report.up_us >= 0 && report.up_us <= cb && cb <= submitted ? submitted - report.up_us : -1;
}

static void print_glyph_cost(long long callback_us, const char *scope, const struct monitor_glyph_cost *cost)
{
	const perf_trace_stamp zero = {0, 0};
	printf("[PERF_R28] glyphs callback_us=%lld scope=%s calls=%u errors=%u"
	       " (wall_us/thread_cpu_us) face_map=%lld/%lld bitmap=%lld/%lld\n",
	       callback_us, scope, cost->calls, cost->errors,
	       MONITOR_TRACE_PAIR(zero, cost->face_map), MONITOR_TRACE_PAIR(zero, cost->bitmap));
}

static void print_widget_cost(long long callback_us)
{
	const struct monitor_widget_cost *w = &report.widgets;
	const perf_trace_stamp zero = {0, 0};
	printf("[PERF_R28] widgets callback_us=%lld heavy_start_us=%lld heavy_end_us=%lld"
	       " status_start_us=%lld r25_usage=%d\n", callback_us, report.heavy_start_us,
	       report.heavy_end_us, report.status_start_us, (int)PERF_TRACE_EXIT_HANDOFF_USAGE);
	printf("[PERF_R28] buttons callback_us=%lld buttons=%u badges=%u (wall_us/thread_cpu_us)"
	       " create=%lld/%lld sources=%lld/%lld events=%lld/%lld badge=%lld/%lld"
	       " media_count=%lld/%lld label=%lld/%lld\n", callback_us, w->buttons, w->badges,
	       MONITOR_TRACE_PAIR(zero, w->button), MONITOR_TRACE_PAIR(zero, w->sources),
	       MONITOR_TRACE_PAIR(zero, w->events), MONITOR_TRACE_PAIR(zero, w->badge),
	       MONITOR_TRACE_PAIR(zero, w->count), MONITOR_TRACE_PAIR(zero, w->label));
	print_glyph_cost(callback_us, "clock", &w->clock);
	print_glyph_cost(callback_us, "shortcuts", &w->shortcuts);
#if PERF_TRACE_EXIT_PHASE_USAGE
	monitor_usage_cost_report(callback_us, "clock_face_map", &w->clock.face_usage);
	monitor_usage_cost_report(callback_us, "shortcuts_face_map", &w->shortcuts.face_usage);
	monitor_usage_cost_report(callback_us, "button_sources", &w->source_usage);
#endif
}

#if PERF_TRACE_EXIT_PHASE_USAGE
static void print_task_sample(long long callback_us, const char *kind,
	const struct monitor_task_timing *s)
{
	printf("[PERF_R33] %s callback_us=%lld index=%llu name=%s cb=0x%lx period=%u prio=%d"
	       " start_us=%lld end_us=%lld (wall_us/thread_cpu_us)=%lld/%lld"
	       " minflt=%lld majflt=%lld nvcsw=%lld nivcsw=%lld"
	       " probe_wall_us=%lld probe_cpu_us=%lld event_type=%d event_arg=0x%lx\n",
	       kind, callback_us, s->index, s->name ? s->name : "unknown",
	       (unsigned long)s->cb, (unsigned)s->period, s->prio,
	       perf_trace_us(0, s->start.wall_ns), perf_trace_us(0, s->end.wall_ns),
	       MONITOR_TRACE_PAIR(s->start, s->end),
	       s->have_usage ? (long long)s->minflt : -1LL,
	       s->have_usage ? (long long)s->majflt : -1LL,
	       s->have_usage ? (long long)s->nvcsw : -1LL,
	       s->have_usage ? (long long)s->nivcsw : -1LL,
	       perf_trace_us(0, s->probe_wall_ns), perf_trace_us(0, s->probe_cpu_ns),
	       s->have_event ? s->event_type : -1,
	       s->have_event ? s->event_arg : 0UL);
}
#endif

static void print_report(void)
{
	const long long callback_us = perf_trace_us(0, report.callback.wall_ns);
	const perf_trace_stamp *p = report.enter;
	printf("[PERF_R27] standby callback_us=%lld status=%s up_us=%lld first_submit_us=%lld"
	       " ready_us=%lld flush_us=%lld submit_us=%lld up_to_first_us=%lld up_to_full_us=%lld"
	       " dropped=%u omitted=%u\n", callback_us, report.status, report.up_us, report.first_us,
	       report.ready_us, report.flush_us, report.submit_us, since_up(report.first_us),
	       since_up(report.submit_us), report.dropped, report.omitted);
	printf("[PERF_R27] enter callback_us=%lld (wall_us/thread_cpu_us) total=%lld/%lld"
	       " dispatch=%lld/%lld body=%lld/%lld legacy_log=%lld/%lld diagnostics=%lld/%lld return=%lld/%lld\n",
	       callback_us, MONITOR_TRACE_PAIR(p[STANDBY_CALL], p[STANDBY_RETURN]),
	       MONITOR_TRACE_PAIR(p[STANDBY_CALL], p[STANDBY_BEGIN]),
	       MONITOR_TRACE_PAIR(p[STANDBY_BEGIN], p[STANDBY_BODY_END]),
	       MONITOR_TRACE_PAIR(p[STANDBY_BODY_END], p[STANDBY_LOG_END]),
	       MONITOR_TRACE_PAIR(p[STANDBY_LOG_END], p[STANDBY_REPORT_END]),
	       MONITOR_TRACE_PAIR(p[STANDBY_REPORT_END], p[STANDBY_RETURN]));
	if (report.have_widgets)
		print_widget_cost(callback_us);
	for (unsigned i = 0; i < report.group_count; ++i) {
		const struct trace_group *g = &report.groups[i];
		perf_trace_report(g->title, g->names, g->points, g->count);
	}
#if PERF_TRACE_EXIT_MEMORY
	monitor_memory_report(callback_us, report.down_us);
#if !PERF_TRACE_EXIT_USAGE
	printf("[PERF_DIAG] monitor exit callback source=touch mono_us=%lld\n", callback_us);
#endif
#endif
	monitor_touch_trace_report(report.callback);
	monitor_shutdown_report(callback_us);
#if PERF_TRACE_EXIT_USAGE
	report_ui_usage(callback_us);
#endif
	monitor_frame_trace_report(report.callback);
	const struct monitor_hang_timing hang = report.hang;
	printf("[PERF_R8] hang callback_us=%lld adc_count=%u (wall_us/thread_cpu_us)"
	       " command=%lld/%lld packet=%lld/%lld lock_wait=%lld/%lld sendto=%lld/%lld"
	       " error_unlock=%lld/%lld sleep=%lld/%lld return=%lld/%lld\n",
	       callback_us, report.adc_count, MONITOR_TRACE_PAIR(hang.start, hang.command),
	       MONITOR_TRACE_PAIR(hang.command, hang.packet), MONITOR_TRACE_PAIR(hang.packet, hang.locked),
	       MONITOR_TRACE_PAIR(hang.locked, hang.sent), MONITOR_TRACE_PAIR(hang.sent, hang.unlocked),
	       MONITOR_TRACE_PAIR(hang.unlocked, hang.slept), MONITOR_TRACE_PAIR(hang.slept, hang.returned));
	for (unsigned i = 0; i < report.adc_count; ++i) {
		const struct monitor_adc_timing *adc = &report.adc[i];
		printf("[PERF_R8] adc callback_us=%lld start_us=%lld end_us=%lld"
		       " popen=%lld/%lld read_parse=%lld/%lld pclose=%lld/%lld\n",
		       callback_us, perf_trace_us(0, adc->start.wall_ns), perf_trace_us(0, adc->end.wall_ns),
		       MONITOR_TRACE_PAIR(adc->start, adc->opened), MONITOR_TRACE_PAIR(adc->opened, adc->parsed),
		       MONITOR_TRACE_PAIR(adc->parsed, adc->end));
	}
#if PERF_TRACE_EXIT_PHASE_USAGE
	for (unsigned i = 0; i < report.task_count; ++i)
		print_task_sample(callback_us, "task", &report.tasks[i]);
	for (unsigned i = 0; i < report.slow_count; ++i)
		print_task_sample(callback_us, "slow", &report.slow[i]);
	if (report.enter_usage[0].present && report.enter_usage[1].present) {
		const struct monitor_usage_point *a = &report.enter_usage[0];
		const struct monitor_usage_point *b = &report.enter_usage[1];
		int64_t probe_wall = monitor_trace_add_ns(0, a->at.wall_ns, a->ready.wall_ns);
		probe_wall = monitor_trace_add_ns(probe_wall, b->at.wall_ns, b->ready.wall_ns);
		int64_t probe_cpu = monitor_trace_add_ns(0, a->at.cpu_ns, a->ready.cpu_ns);
		probe_cpu = monitor_trace_add_ns(probe_cpu, b->at.cpu_ns, b->ready.cpu_ns);
		printf("[PERF_R33] usage callback_us=%lld phase=standby_dispatch"
		       " wall_us=%lld cpu_us=%lld minflt=%lld majflt=%lld nvcsw=%lld nivcsw=%lld"
		       " probe_wall_us=%lld probe_cpu_us=%lld\n",
		       callback_us, MONITOR_TRACE_PAIR(a->at, b->at),
		       usage_delta(a->minflt, b->minflt), usage_delta(a->majflt, b->majflt),
		       usage_delta(a->nvcsw, b->nvcsw), usage_delta(a->nivcsw, b->nivcsw),
		       perf_trace_us(0, probe_wall), perf_trace_us(0, probe_cpu));
	}
#endif
}

static void *report_worker(void *arg)
{
	(void)arg;
	for (;;) {
		if (sem_wait(&report_ready) != 0) {
			if (errno == EINTR)
				continue;
			atomic_store(&worker_ready, false);
			fprintf(stderr, "[PERF_R27] report wait failed\n");
			return NULL;
		}
		print_report();
		atomic_store(&slot_busy, false);
	}
}

void monitor_exit_report_init(void)
{
	ak_pthread_t worker;
	if (sem_init(&report_ready, 0, 0) != 0) {
		fprintf(stderr, "[PERF_R27] report semaphore unavailable\n");
		return;
	}
	atomic_store(&worker_ready, true);
	if (ak_thread_create(&worker, report_worker, NULL, ANYKA_THREAD_MIN_STACK_SIZE, -1) != 0) {
		atomic_store(&worker_ready, false);
		sem_destroy(&report_ready);
		fprintf(stderr, "[PERF_R27] report thread unavailable\n");
		return;
	}
	if (ak_thread_detach(worker) != 0)
		fprintf(stderr, "[PERF_R27] report thread detach failed\n");
}
#endif
