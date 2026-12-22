#ifndef MEIOU_MONITOR_EXIT_TRACE_H
#define MEIOU_MONITOR_EXIT_TRACE_H

#include "perf_trace.h"

#if PERF_TRACE_VERBOSE
#include <stdbool.h>

/* R23 samples off the input path. Selecting the R22 probes explicitly
 * keeps the original on-thread measurements and callback logging. */
#ifndef PERF_TRACE_EXIT_MEMORY
#if defined(MEIOU_VERSION) && !defined(PERF_TRACE_EXIT_USAGE)
#define PERF_TRACE_EXIT_MEMORY 1
#else
#define PERF_TRACE_EXIT_MEMORY 0
#endif
#endif
#ifndef PERF_TRACE_EXIT_USAGE
#if defined(MEIOU_VERSION) && !PERF_TRACE_EXIT_MEMORY
#define PERF_TRACE_EXIT_USAGE 1
#else
#define PERF_TRACE_EXIT_USAGE 0
#endif
#endif

/* R31 control: omit R29 page locking by default; keep R23/R30 probes.
 * Define PERF_TRACE_EXIT_SIGNAL_PIN=1 to reproduce the R29 comparison. */
#ifndef PERF_TRACE_EXIT_SIGNAL_PIN
#define PERF_TRACE_EXIT_SIGNAL_PIN 0
#endif

/* Time the worker handoff independently of the optional UI counter reads. */
#ifndef PERF_TRACE_EXIT_HANDOFF
#define PERF_TRACE_EXIT_HANDOFF (PERF_TRACE_EXIT_MEMORY && !PERF_TRACE_EXIT_USAGE)
#endif
#if PERF_TRACE_EXIT_HANDOFF && PERF_TRACE_EXIT_USAGE
#error "Select either exit handoff or detailed exit usage probes"
#endif

/* Default to the R23 background samples. Opt in to reproduce the two
 * synchronous R25 counter windows, including their cost on the UI thread. */
#ifndef PERF_TRACE_EXIT_HANDOFF_USAGE
#define PERF_TRACE_EXIT_HANDOFF_USAGE 0
#endif
#if PERF_TRACE_EXIT_HANDOFF_USAGE && !PERF_TRACE_EXIT_HANDOFF
#error "R25 synchronous counters require exit handoff timing"
#endif

/* R30: counter reads only in the three previously measured slow windows. */
#ifndef PERF_TRACE_EXIT_PHASE_USAGE
#define PERF_TRACE_EXIT_PHASE_USAGE PERF_TRACE_EXIT_HANDOFF
#endif

/* R34: capture signal/focus press counters when phase usage is active. */
#ifndef PERF_TRACE_PRESS_USAGE
#define PERF_TRACE_PRESS_USAGE (PERF_TRACE_EXIT_USAGE || \
	(PERF_TRACE_EXIT_PHASE_USAGE && !PERF_TRACE_EXIT_HANDOFF_USAGE))
#endif

#if PERF_TRACE_EXIT_USAGE || PERF_TRACE_EXIT_HANDOFF_USAGE || PERF_TRACE_EXIT_PHASE_USAGE
/* Both endpoints must be captured by the same thread. */
struct monitor_usage_point {
	perf_trace_stamp at, ready;
	int64_t user_us, system_us;
	long minflt, majflt, nvcsw, nivcsw;
	bool present;
};
void monitor_usage_capture(struct monitor_usage_point *point, perf_trace_stamp at);
#endif

#if PERF_TRACE_EXIT_PHASE_USAGE
struct monitor_usage_cost {
	perf_trace_stamp work, probes, slow_start, slow_end;
	int64_t user_us, system_us, minflt, majflt, nvcsw, nivcsw;
	int64_t slow_majflt;
	int64_t account_wall_ns, account_cpu_ns;
	int64_t post_probe_wall_ns, post_probe_cpu_ns;
	int64_t tail_wall_ns, tail_cpu_ns;
	int64_t post_minflt, post_majflt, post_nvcsw, post_nivcsw;
	unsigned calls, invalid;
	bool have_slow, have_post;
};
/* Returns after aggregation, keeping bookkeeping in the original phase. */
perf_trace_stamp monitor_usage_cost_end(struct monitor_usage_cost *cost,
	const struct monitor_usage_point *start, perf_trace_stamp at);
void monitor_usage_cost_report(long long callback_us, const char *name,
	const struct monitor_usage_cost *cost);
void monitor_exit_usage_pair_report(long long callback_us, const char *phase,
	const struct monitor_usage_point *from, const struct monitor_usage_point *to);

/* R33: per-task execution history and handler-gap tracking on the UI thread. */
enum { MONITOR_TASK_HISTORY_SIZE = 32, MONITOR_TASK_SLOW_SIZE = 8 };
void monitor_exit_task_register(uintptr_t cb, const char *name);
void monitor_exit_task_begin(uintptr_t cb, uint32_t period, int prio);
void monitor_exit_task_end(void);
void monitor_exit_task_event(int type, unsigned long arg1);
void monitor_exit_handler_begin(void);
void monitor_exit_handler_end(void);
#endif

struct monitor_adc_timing {
	perf_trace_stamp start, opened, parsed, end;
};

struct monitor_hang_timing {
	perf_trace_stamp start, command, packet, locked, sent, unlocked, slept, returned;
};

/* Only the exact synchronous hang call receives a non-NULL timing pointer. */
#define MONITOR_EXIT_MARK(trace, member) do { \
	if ((trace) != NULL) (trace)->member = perf_trace_now(); \
} while (0)

#define MONITOR_TRACE_PAIR(a, b) perf_trace_us((a).wall_ns, (b).wall_ns), \
	perf_trace_us((a).cpu_ns, (b).cpu_ns)

static inline int64_t monitor_trace_add_ns(int64_t sum, int64_t from, int64_t to)
{
	if (sum < 0 || from < 0 || to < from || to - from > INT64_MAX - sum)
		return -1;
	return sum + (to - from);
}

static inline void monitor_trace_add_duration(perf_trace_stamp *sum, perf_trace_stamp from, perf_trace_stamp to)
{
	sum->wall_ns = monitor_trace_add_ns(sum->wall_ns, from.wall_ns, to.wall_ns);
	sum->cpu_ns = monitor_trace_add_ns(sum->cpu_ns, from.cpu_ns, to.cpu_ns);
}

void send_monitor_hang_cmd_traced(struct monitor_hang_timing *trace);

/* Accessed only by the LVGL navigation, input, hardware and event tasks. */
void monitor_exit_trace_layout(bool manual_monitor, bool monitor_to_standby);
struct monitor_adc_timing *monitor_exit_trace_adc_begin(void);
void monitor_exit_trace_arm(perf_trace_stamp callback, const struct monitor_hang_timing *hang);
bool monitor_exit_trace_pending(void);
/* One report is owned by the UI until publication. The serial worker only
 * reads the snapshots. Each module retains its own typed storage. */
void monitor_exit_report_init(void);
void monitor_exit_report_poll(bool first_presented);
void monitor_exit_report_cancel(void);
/* R28 captures nested work only during deferred clock construction. */
struct monitor_glyph_cost {
	perf_trace_stamp face_map, bitmap;
#if PERF_TRACE_EXIT_PHASE_USAGE
	struct monitor_usage_cost face_usage;
#endif
	unsigned calls, errors;
};
struct monitor_widget_cost {
	struct monitor_glyph_cost clock, shortcuts;
	perf_trace_stamp button, sources, events, badge, count, label;
	unsigned buttons, badges;
#if PERF_TRACE_EXIT_PHASE_USAGE
	struct monitor_usage_cost source_usage;
#endif
};
void monitor_exit_glyph_scope(struct monitor_glyph_cost *target);
bool monitor_exit_widgets_pending(void);
void monitor_exit_heavy_snapshot(perf_trace_stamp start, perf_trace_stamp end,
	const struct monitor_widget_cost *cost);
void monitor_exit_widgets_ready(perf_trace_stamp status_start, perf_trace_stamp status_end);
void monitor_exit_expect_widgets(bool clock, bool scheduled);
enum standby_point { STANDBY_CALL, STANDBY_BEGIN, STANDBY_BODY_END, STANDBY_LOG_END,
	STANDBY_REPORT_END, STANDBY_RETURN, STANDBY_POINT_COUNT };
void monitor_exit_enter_mark(enum standby_point point, perf_trace_stamp at);
/* Group and field names are string literals. The pointer array may be local. */
void monitor_exit_group(const char *group, const char *const *names,
	const perf_trace_stamp *points, size_t count);
bool monitor_exit_collecting(void);
void monitor_shutdown_snapshot(void);
void monitor_shutdown_report(long long callback_us);
long long monitor_touch_snapshot(void);
void monitor_refresh_snapshot(void);
long long monitor_frame_snapshot(void);
void monitor_widgets_frame_arm(void);
bool monitor_widgets_frame_get(long long *flush_us, long long *submit_us, bool cancel);
bool monitor_exit_trace_recording(void);

#if PERF_TRACE_EXIT_MEMORY
/* UI supplies only code addresses. The user-data task never sees LVGL objects. */
enum { MEM_SIGNAL, MEM_EVENT, MEM_DOWN, MEM_UP, MEM_STATE, MEM_RECHECK, MEM_SITE_COUNT };
void monitor_memory_start(const uintptr_t sites[MEM_SITE_COUNT]);
void monitor_memory_stop(void);
void monitor_memory_tick(void);
void monitor_memory_cache_cycle(int write_ok);
void monitor_memory_snapshot(void);
void monitor_memory_report(long long callback_us, int64_t down_us);
#if PERF_TRACE_EXIT_SIGNAL_PIN
bool monitor_signal_pin_pending(void);
void monitor_signal_pin(long long flip_us);
void monitor_signal_unpin(void);
#endif
int64_t monitor_touch_frozen_down_us(void);
#endif

#if PERF_TRACE_EXIT_USAGE || PERF_TRACE_EXIT_HANDOFF_USAGE
void monitor_usage_report(long long callback_us, const char *thread, const char *name,
	const struct monitor_usage_point *from, const struct monitor_usage_point *to);
#endif

#if PERF_TRACE_EXIT_HANDOFF
long long monitor_exit_armed_us(void);
#endif

#if PERF_TRACE_EXIT_USAGE
enum monitor_exit_point {
	MON_EXIT_CALLBACK, MON_EXIT_BEFORE_LOG, MON_EXIT_AFTER_LOG, MON_EXIT_HANG, MON_EXIT_HUNG,
	MON_EXIT_LAYOUT, MON_EXIT_VIDEO_BEGIN, MON_EXIT_VIDEO_END, MON_EXIT_WORKER_BEGIN,
	MON_EXIT_WORKER_END, MON_EXIT_ENTER_CALL, MON_EXIT_ENTER_BEGIN, MON_EXIT_ENTER_END,
	MON_EXIT_FRAME_ENTER, MON_EXIT_RENDER, MON_EXIT_FLUSH, MON_EXIT_POINT_COUNT
};
void monitor_exit_usage_mark(enum monitor_exit_point point, perf_trace_stamp at);
#endif

struct _lv_indev_t;
struct _lv_obj_t;
void monitor_touch_trace_exit_button(struct _lv_obj_t *button);
void monitor_touch_trace_exit_pattern(struct _lv_obj_t *button, const void *pressed_src);
void monitor_touch_trace_prewarm(int64_t flip_us, perf_trace_stamp start, perf_trace_stamp end, bool ready);
void monitor_touch_trace_reset(void);
void monitor_touch_trace_delivered(const struct _lv_indev_t *indev);
void monitor_touch_trace_event(const struct _lv_indev_t *indev, const struct _lv_obj_t *obj, bool down);
void monitor_touch_trace_press_return(const struct _lv_indev_t *indev);
enum monitor_touch_trace_phase {
	MONITOR_TOUCH_PHASE_PRESS_SEARCH,
	MONITOR_TOUCH_PHASE_PRESS_SIGNAL,
	MONITOR_TOUCH_PHASE_PRESS_PROC,
	MONITOR_TOUCH_PHASE_PRESS_FOCUS,
	MONITOR_TOUCH_PHASE_PRESSING_EVENTS,
	MONITOR_TOUCH_PHASE_POST_PRESS_READ,
	MONITOR_TOUCH_PHASE_COUNT
};
enum monitor_touch_trace_button_phase {
	MONITOR_TOUCH_BUTTON_HANDLER,
	MONITOR_TOUCH_BUTTON_TONE,
	MONITOR_TOUCH_BUTTON_OPS_DOWN,
	MONITOR_TOUCH_BUTTON_STANDBY_TIMER,
	MONITOR_TOUCH_BUTTON_PHASE_COUNT
};
bool monitor_touch_trace_press_active(const struct _lv_indev_t *indev);
#if PERF_TRACE_PRESS_USAGE
void monitor_touch_trace_usage(const struct _lv_indev_t *indev, const struct _lv_obj_t *obj,
	enum monitor_touch_trace_phase phase, bool begin, perf_trace_stamp at);
#elif PERF_TRACE_EXIT_HANDOFF_USAGE
void monitor_touch_trace_signal_begin(const struct _lv_indev_t *indev, const struct _lv_obj_t *obj,
	perf_trace_stamp at);
static inline void monitor_touch_trace_usage(const struct _lv_indev_t *indev, const struct _lv_obj_t *obj,
	enum monitor_touch_trace_phase phase, bool begin, perf_trace_stamp at)
{
	if (begin && phase == MONITOR_TOUCH_PHASE_PRESS_SIGNAL)
		monitor_touch_trace_signal_begin(indev, obj, at);
}
#else
#define monitor_touch_trace_usage(indev, obj, phase, begin, at) ((void)0)
#endif
void monitor_touch_trace_phase_record(const struct _lv_indev_t *indev,
	enum monitor_touch_trace_phase phase, perf_trace_stamp start, perf_trace_stamp end);
void monitor_touch_trace_button_phase(const struct _lv_obj_t *obj,
	enum monitor_touch_trace_button_phase phase, bool begin);
void monitor_touch_trace_sample_done(const struct _lv_indev_t *indev);
struct _lv_task_t;
/* Pass the live task before its callback and NULL after return (it may delete itself). */
void monitor_touch_trace_task(const struct _lv_task_t *task);
void monitor_touch_trace_cancel(const struct _lv_indev_t *indev);
void monitor_touch_trace_freeze(const void *obj);
void monitor_touch_trace_report(perf_trace_stamp callback);

/* The UI thread owns one R10 task span at a time. The worker publishes its
 * own lock intervals under gui_buffer_mutex; only wall timestamps overlap. */
struct _disp_drv_t;
struct monitor_refresh_gui {
	perf_trace_stamp wait_start, acquired, copy, ready, worker_start, worker_end;
	perf_trace_stamp first_driver_entry;
	const struct _disp_drv_t *expected_driver;
	unsigned initial_flush_calls, first_lock_call;
	int64_t overlap_ns;
	unsigned holds, copied_strips, copied_pixels;
	unsigned long long cleared_bytes;
	bool truncated;
};

enum monitor_refresh_point {
	REFRESH_TASK_ENTRY, REFRESH_JOIN_BEGIN, REFRESH_JOIN_END, REFRESH_AREA_ENTRY,
	REFRESH_PART_ENTRY, REFRESH_DRAW_BEGIN, REFRESH_DRAW_END, REFRESH_VDB_ENTRY,
	REFRESH_POINT_COUNT
};

struct monitor_refresh_render {
	perf_trace_stamp join, draw, tail;
	unsigned invalid, strips;
	perf_trace_stamp first[REFRESH_POINT_COUNT];
	unsigned task_calls, vdb_calls_before_lock, strips_at_flush;
};

struct _disp_t;
void monitor_refresh_trace_reset(void);
void monitor_refresh_trace_begin(unsigned long long span, perf_trace_stamp start);
void monitor_refresh_trace_end(perf_trace_stamp end);
void monitor_refresh_trace_task_entry(const struct _disp_t *display);
void monitor_refresh_trace_area(const struct _disp_t *display, unsigned index);
void monitor_refresh_trace_draw(const struct monitor_refresh_render *render, perf_trace_stamp start, perf_trace_stamp end);
void monitor_refresh_trace_vdb_entry(void);
void monitor_refresh_trace_report(perf_trace_stamp callback);
struct monitor_refresh_render *monitor_refresh_render_sample(void);
struct monitor_refresh_gui *monitor_refresh_gui_sample(void);
void monitor_refresh_watch_workers(bool enable);

void monitor_frame_trace_render_start(struct _disp_drv_t *drv);
void monitor_frame_trace_report(perf_trace_stamp callback);
#else
#define monitor_exit_group perf_trace_report
#define MONITOR_EXIT_MARK(trace, member) ((void)0)
#endif

#endif
