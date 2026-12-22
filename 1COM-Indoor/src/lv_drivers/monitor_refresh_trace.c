/* Per-contact monitor-page refresh measurements. All state here is UI-owned. */
#include "../include/api/monitor_exit_trace.h"

#if PERF_TRACE_VERBOSE
#include "../lvgl/src/lv_hal/lv_hal_disp.h"
#include "monitor_button_draw_trace.h"
#include <string.h>

struct refresh_area {
	lv_area_t bounds;
	unsigned first_strip, timed_strips;
	perf_trace_stamp draw;
};

struct refresh_sample {
	perf_trace_stamp start, end;
	unsigned long long index;
	struct monitor_refresh_render render;
	struct monitor_refresh_gui gui;
	unsigned area_count, pixels;
	int first_draw_area;
	bool area_overflow;
	struct refresh_area areas[LV_INV_BUF_SIZE];
};

/* Keep the longest completed refresh without copying its area list on the UI
 * path. Another refresh can reuse the other slot while the button is held. */
static struct refresh_sample slots[2];
static _Thread_local struct refresh_sample *current;
static struct refresh_sample *longest;
static unsigned long long refresh_count;
static const perf_trace_stamp missing = {-1, -1};

void monitor_refresh_trace_reset(void)
{
	current = longest = NULL;
	refresh_count = 0;
	monitor_button_draw_reset();
}

void monitor_refresh_trace_begin(unsigned long long span, perf_trace_stamp start)
{
	current = longest == &slots[0] ? &slots[1] : &slots[0];
	memset(current, 0, sizeof(*current));
	current->index = span;
	current->start = start;
	current->first_draw_area = -1;
	for (unsigned i = 0; i < REFRESH_POINT_COUNT; ++i)
		current->render.first[i] = missing;
	current->gui.first_driver_entry = missing;
	current->gui.wait_start = current->gui.acquired = missing;
	current->gui.worker_start = current->gui.worker_end = missing;
	monitor_button_draw_frame_begin(span, start);
}

void monitor_refresh_trace_end(perf_trace_stamp end)
{
	if (!current)
		return;

	monitor_button_draw_frame_end(end);
	current->end = end;
	int64_t elapsed = monitor_trace_add_ns(0, current->start.wall_ns, end.wall_ns);
	if (!longest || elapsed > monitor_trace_add_ns(0, longest->start.wall_ns, longest->end.wall_ns))
		longest = current;
	++refresh_count;
	current = NULL;
}

struct monitor_refresh_render *monitor_refresh_render_sample(void)
{
	return current ? &current->render : NULL;
}

struct monitor_refresh_gui *monitor_refresh_gui_sample(void)
{
	return current ? &current->gui : NULL;
}

void monitor_refresh_trace_task_entry(const lv_disp_t *display)
{
	if (current && ++current->render.task_calls == 1) {
		current->render.first[REFRESH_TASK_ENTRY] = perf_trace_now();
		current->gui.expected_driver = &display->driver;
	}
}

void monitor_refresh_trace_area(const lv_disp_t *display, unsigned index)
{
	if (!current)
		return;
	if (current->area_count >= LV_INV_BUF_SIZE) {
		current->area_overflow = true;
		return;
	}
	if (current->render.task_calls == 1 && !current->render.strips)
		current->render.first[REFRESH_AREA_ENTRY] = perf_trace_now();

	struct refresh_area *area = &current->areas[current->area_count++];
	area->bounds = display->inv_areas[index];
	area->first_strip = current->render.strips;
	current->pixels += lv_area_get_size(&area->bounds);
}

void monitor_refresh_trace_draw(const struct monitor_refresh_render *render, perf_trace_stamp start, perf_trace_stamp end)
{
	if (!current || render != &current->render || render->task_calls != 1 ||
	    !current->area_count || current->area_overflow)
		return;
	unsigned i = current->area_count - 1;
	struct refresh_area *area = &current->areas[i];
	monitor_trace_add_duration(&area->draw, start, end);
	++area->timed_strips;
	if (!render->strips) {
		current->first_draw_area = (int)i;
		current->render.first[REFRESH_DRAW_BEGIN] = start;
		current->render.first[REFRESH_DRAW_END] = end;
	}
}

void monitor_refresh_trace_vdb_entry(void)
{
	if (!current || current->render.task_calls != 1 || current->gui.first_lock_call)
		return;
	struct monitor_refresh_render *r = &current->render;
	if (++r->vdb_calls_before_lock == 1) {
		r->first[REFRESH_VDB_ENTRY] = perf_trace_now();
		r->strips_at_flush = r->strips;
	}
}

static perf_trace_stamp duration(perf_trace_stamp start, perf_trace_stamp end)
{
	perf_trace_stamp elapsed = {0, 0};
	monitor_trace_add_duration(&elapsed, start, end);
	return elapsed;
}

static int64_t subtract_duration(int64_t total, int64_t part)
{
	return part < 0 || total < part ? -1 : total - part;
}

#define DURATION_US(stamp) perf_trace_us(0, (stamp).wall_ns), perf_trace_us(0, (stamp).cpu_ns)

static void report_first_lock(long long cb, const struct refresh_sample *sample)
{
	const struct monitor_refresh_render *r = &sample->render;
	const struct monitor_refresh_gui *g = &sample->gui;
	const perf_trace_stamp *p = r->first;
	const perf_trace_stamp request = g->first_lock_call ? g->wait_start : missing;
	/* If the first lock follows another flush or several draw strips, the
	 * interval is real but cannot be attributed to a single strip. */
	const bool matched = r->task_calls == 1 && !sample->area_overflow && sample->first_draw_area >= 0 &&
	                     r->vdb_calls_before_lock == 1 && r->strips_at_flush == 1 && g->first_lock_call == 1;
	printf("[PERF_R17] prelock callback_us=%lld index=%llu area=%d matched=%u task_calls=%u"
	       " vdb_calls=%u strips_at_flush=%u lock_call=%u start_us=%lld wait_start_us=%lld"
	       " (wall_us/thread_cpu_us) total=%lld/%lld\n",
	       cb, sample->index, sample->first_draw_area, (unsigned)matched, r->task_calls,
	       r->vdb_calls_before_lock, r->strips_at_flush, g->first_lock_call, perf_trace_us(0, sample->start.wall_ns),
	       perf_trace_us(0, request.wall_ns), MONITOR_TRACE_PAIR(sample->start, request));
	if (!matched)
		return;
	printf("[PERF_R17] phases callback_us=%lld index=%llu area=%d (wall_us/thread_cpu_us)"
	       " dispatch=%lld/%lld setup=%lld/%lld join=%lld/%lld select_area=%lld/%lld"
	       " prepare_part=%lld/%lld before_draw=%lld/%lld draw=%lld/%lld"
	       " to_vdb=%lld/%lld vdb_to_driver=%lld/%lld driver_to_lock=%lld/%lld\n",
	       cb, sample->index, sample->first_draw_area, MONITOR_TRACE_PAIR(sample->start, p[REFRESH_TASK_ENTRY]),
	       MONITOR_TRACE_PAIR(p[REFRESH_TASK_ENTRY], p[REFRESH_JOIN_BEGIN]),
	       MONITOR_TRACE_PAIR(p[REFRESH_JOIN_BEGIN], p[REFRESH_JOIN_END]),
	       MONITOR_TRACE_PAIR(p[REFRESH_JOIN_END], p[REFRESH_AREA_ENTRY]),
	       MONITOR_TRACE_PAIR(p[REFRESH_AREA_ENTRY], p[REFRESH_PART_ENTRY]),
	       MONITOR_TRACE_PAIR(p[REFRESH_PART_ENTRY], p[REFRESH_DRAW_BEGIN]),
	       MONITOR_TRACE_PAIR(p[REFRESH_DRAW_BEGIN], p[REFRESH_DRAW_END]),
	       MONITOR_TRACE_PAIR(p[REFRESH_DRAW_END], p[REFRESH_VDB_ENTRY]),
	       MONITOR_TRACE_PAIR(p[REFRESH_VDB_ENTRY], g->first_driver_entry),
	       MONITOR_TRACE_PAIR(g->first_driver_entry, request));
}

static struct refresh_sample refresh_snapshot;
static unsigned long long snapshot_count;

void monitor_refresh_snapshot(void)
{
	snapshot_count = refresh_count;
	if (longest) {
		refresh_snapshot = *longest;
		refresh_snapshot.gui.expected_driver = NULL;
	}
	monitor_button_draw_snapshot();
}

void monitor_refresh_trace_report(perf_trace_stamp callback)
{
	const long long callback_us = perf_trace_us(0, callback.wall_ns);
	const struct refresh_sample *sample = snapshot_count ? &refresh_snapshot : NULL;
	if (!sample) {
		printf("[PERF_R11] refresh callback_us=%lld refresh_n=0\n", callback_us);
		monitor_button_draw_report(callback, -1);
		return;
	}

	const struct monitor_refresh_render *render = &sample->render;
	const struct monitor_refresh_gui *gui = &sample->gui;
	perf_trace_stamp total = duration(sample->start, sample->end);
	perf_trace_stamp wait = {0, 0};
	if (gui->copied_strips)
		wait = duration(gui->wait_start, gui->acquired);
	perf_trace_stamp other = total;
	const perf_trace_stamp parts[] = {render->join, render->draw, wait, gui->copy, gui->ready, render->tail};
	for (unsigned i = 0; i < sizeof(parts) / sizeof(parts[0]); ++i) {
		other.wall_ns = subtract_duration(other.wall_ns, parts[i].wall_ns);
		other.cpu_ns = subtract_duration(other.cpu_ns, parts[i].cpu_ns);
	}

	printf("[PERF_R11] refresh callback_us=%lld refresh_n=%llu index=%llu start_us=%lld end_us=%lld"
	       " invalid=%u areas=%u pixels=%u strips=%u (wall_us/thread_cpu_us)"
	       " total=%lld/%lld join=%lld/%lld draw=%lld/%lld gui_wait=%lld/%lld"
	       " copy=%lld/%lld flush_ready=%lld/%lld tail=%lld/%lld other=%lld/%lld\n",
	       callback_us, snapshot_count, sample->index, perf_trace_us(0, sample->start.wall_ns),
	       perf_trace_us(0, sample->end.wall_ns), render->invalid, sample->area_count, sample->pixels,
	       render->strips, DURATION_US(total), DURATION_US(render->join), DURATION_US(render->draw),
	       DURATION_US(wait), DURATION_US(gui->copy), DURATION_US(gui->ready), DURATION_US(render->tail),
	       DURATION_US(other));
	for (unsigned i = 0; i < sample->area_count; ++i) {
		const struct refresh_area *area = &sample->areas[i];
		unsigned next_strip = i + 1 < sample->area_count ? sample->areas[i + 1].first_strip : render->strips;
		printf("[PERF_R11] area callback_us=%lld index=%llu area=%u x1=%d y1=%d x2=%d y2=%d strips=%u\n",
		       callback_us, sample->index, i, area->bounds.x1, area->bounds.y1, area->bounds.x2,
		       area->bounds.y2, next_strip - area->first_strip);
		unsigned strips = next_strip - area->first_strip;
		bool valid = render->task_calls == 1 && !sample->area_overflow && area->timed_strips == strips;
		perf_trace_stamp draw = valid ? area->draw : missing;
		printf("[PERF_R17] area callback_us=%lld index=%llu area=%u x1=%d y1=%d x2=%d y2=%d"
		       " strips=%u valid=%u (wall_us/thread_cpu_us) draw=%lld/%lld\n",
		       callback_us, sample->index, i, area->bounds.x1, area->bounds.y1, area->bounds.x2,
		       area->bounds.y2, strips, (unsigned)valid, DURATION_US(draw));
	}
	printf("[PERF_R11] gui callback_us=%lld index=%llu wait_start_us=%lld acquired_us=%lld"
	       " copied_strips=%u copied_pixels=%u cleared_bytes=%llu worker_start_us=%lld worker_end_us=%lld"
	       " holds=%u overlap_us=%lld truncated=%u (wall_us/thread_cpu_us) worker_hold=%lld/%lld\n",
	       callback_us, sample->index, perf_trace_us(0, gui->wait_start.wall_ns),
	       perf_trace_us(0, gui->acquired.wall_ns), gui->copied_strips, gui->copied_pixels, gui->cleared_bytes,
	       perf_trace_us(0, gui->worker_start.wall_ns), perf_trace_us(0, gui->worker_end.wall_ns),
	       gui->holds, perf_trace_us(0, gui->overlap_ns), (unsigned)gui->truncated,
	       MONITOR_TRACE_PAIR(gui->worker_start, gui->worker_end));
	report_first_lock(callback_us, sample);
	monitor_button_draw_report(callback, (long long)sample->index);
}
#endif
