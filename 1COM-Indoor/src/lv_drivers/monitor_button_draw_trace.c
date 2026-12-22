/* Drill down into the registered exit button's rectangle during an R10 task.
 * Keep observations off the serial console until the standby submission. */
#include "monitor_button_draw_trace.h"

#if PERF_TRACE_VERBOSE
#include "../layout/resource/rom.h"
#include <string.h>
#include <sys/resource.h>

/* This SDK's uClibc exports getrusage but omits the Linux thread selector
 * from sys/resource.h. Its kernel UAPI defines RUSAGE_THREAD as 1. */
#if defined(__linux__) && !defined(RUSAGE_THREAD)
#define RUSAGE_THREAD 1
#endif

enum { OBJECT_LIMIT = 8, IMAGE_LIMIT = 8 };
enum { NORMAL_ICON = 1, PRESSED_ICON = 2 };
enum object_role { OTHER_OBJECT, EXIT_BUTTON, SCREEN, TOP_LAYER, SYSTEM_LAYER, PREVIOUS_SCREEN };

struct object_row {
	uintptr_t address, design;
	lv_area_t bounds;
	unsigned id, state;
	enum object_role role;
	unsigned count[3];
	perf_trace_stamp elapsed[3];
};

struct image_row {
	uintptr_t owner, source;
	struct monitor_image_timing timing;
};

enum header_counter { USER_US, SYSTEM_US, MINOR_FAULTS, MAJOR_FAULTS, VOLUNTARY_SWITCHES,
	INVOLUNTARY_SWITCHES, HEADER_COUNTER_COUNT };
struct header_usage { int64_t value[HEADER_COUNTER_COUNT]; };
struct header_cost {
	perf_trace_stamp elapsed;
	struct header_usage usage;
	unsigned segments;
};
struct header_timing {
	struct header_cost phase[HEADER_PHASE_COUNT], total;
	perf_trace_stamp probe, longest_callback;
	uintptr_t source, last_ok_pc, longest_pc;
	unsigned calls, ok, callbacks, rejects, png, samples, unavailable, regressions;
};

struct button_main_timing {
	uintptr_t owner;
	unsigned calls, core_calls;
	uintptr_t lookup_src;
	unsigned reused_headers;
	perf_trace_stamp total, core, paint_core;
	perf_trace_stamp elapsed[BUTTON_PHASE_COUNT];
	unsigned count[BUTTON_PHASE_COUNT];
	struct header_timing header;
};

/* Lives only on the design callback's stack. A nested refresh gets a new
 * strip, and a nested object gets its own descriptor. Neither can advance
 * this object's clock. Only the accumulated durations survive the callback. */
struct monitor_main_draw {
	struct button_main_timing *timing;
	const void *descriptor;
	enum monitor_button_phase phase;
	perf_trace_stamp last;
	struct monitor_header_query *query;
};

/* The stack cursor is visible only to the owning UI strip. Match both
 * arguments to the enclosing call; cache estimation and decoder open can
 * also ask for the very same source with their own output header. */
struct monitor_header_query {
	struct header_timing *timing;
	const void *src;
	const lv_img_header_t *out;
	const lv_img_decoder_t *decoder;
	uintptr_t callback_pc;
	enum monitor_header_phase phase;
	perf_trace_stamp since, callback_start;
	struct header_usage first, previous;
};

struct button_frame {
	unsigned long long index;
	perf_trace_stamp start, end, draw, whole_objects, mixed_objects;
	unsigned strips, mixed_strips, mixed_skips;
	unsigned object_count, image_count, object_omitted, image_omitted;
	bool has_exit_object;
	unsigned exit_icons;
	struct object_row objects[OBJECT_LIMIT], extra_objects;
	struct image_row images[IMAGE_LIMIT], extra_images;
	struct button_main_timing main;
};

/* A pointer is retained as an identity only; callbacks may have deleted the
 * widget by report time. Snapshot its geometry while dispatching the press. */
static uintptr_t target_address;
static const void *target_pressed_src;
static const lv_disp_t *target_display;
static lv_area_t target_bounds;
static unsigned long long frame_index, matching_frames;
static perf_trace_stamp frame_start;
static struct button_frame frames[2], *working, *selected;

/* Image decoders can also be called independently of LVGL rendering. Only
 * the thread executing the scoped design/strip gets access to these probes. */
static _Thread_local struct monitor_button_strip *active_strip;
static _Thread_local struct monitor_image_scope *active_image;

static void add_elapsed(perf_trace_stamp *sum, perf_trace_stamp elapsed)
{
	monitor_trace_add_duration(sum, (perf_trace_stamp){0, 0}, elapsed);
}

static perf_trace_stamp elapsed_between(perf_trace_stamp from, perf_trace_stamp to)
{
	perf_trace_stamp result = {0, 0};
	monitor_trace_add_duration(&result, from, to);
	return result;
}

static perf_trace_stamp duration_remainder(perf_trace_stamp total, perf_trace_stamp part)
{
	return (perf_trace_stamp){
		part.wall_ns >= 0 && total.wall_ns >= part.wall_ns ? total.wall_ns - part.wall_ns : -1,
		part.cpu_ns >= 0 && total.cpu_ns >= part.cpu_ns ? total.cpu_ns - part.cpu_ns : -1
	};
}

static bool inside_target(const lv_area_t *mask)
{
	return mask->x1 >= target_bounds.x1 && mask->y1 >= target_bounds.y1 &&
	       mask->x2 <= target_bounds.x2 && mask->y2 <= target_bounds.y2;
}

void monitor_button_draw_reset(void)
{
	working = selected = NULL;
	active_image = NULL;
	active_strip = NULL;
	matching_frames = 0;
	target_address = 0;
	target_pressed_src = NULL;
	target_display = NULL;
}

void monitor_button_draw_pattern_target(const lv_obj_t *button, const void *pressed_src)
{
	target_address = (uintptr_t)button;
	target_pressed_src = pressed_src;
	target_bounds = button->coords;
	target_display = lv_obj_get_disp(button);
}

void monitor_button_draw_target(const lv_obj_t *button)
{
	monitor_button_draw_pattern_target(button, NULL);
}

void monitor_button_draw_frame_begin(unsigned long long index, perf_trace_stamp start)
{
	working = NULL;
	frame_index = index;
	frame_start = start;
}

static int64_t measured_wall(const struct button_frame *frame)
{
	/* Mixed strips contribute only callbacks whose actual clip is inside. */
	return monitor_trace_add_ns(frame->draw.wall_ns, 0, frame->mixed_objects.wall_ns);
}

void monitor_button_draw_frame_end(perf_trace_stamp end)
{
	if (!working)
		return;
	working->end = end;
	if (!selected || measured_wall(working) > measured_wall(selected))
		selected = working;
	++matching_frames;
	working = NULL;
}

bool monitor_button_draw_strip_begin(struct monitor_button_strip *strip, const lv_disp_t *display,
				     const lv_area_t *mask)
{
	strip->previous = active_strip;
	strip->previous_image = active_image;
	strip->main = NULL;
	strip->owner = 0; /* An image drawn without a design callback is the display background. */
	strip->whole = strip->images_allowed = false;
	active_strip = strip;
	active_image = NULL;

	/* A synchronous refresh invoked by a design callback is not another R10
	 * task. Suspend image attribution during its own strips. */
	if (strip->previous || !target_address || display != target_display ||
	    !_lv_area_is_on(mask, &target_bounds))
		return false;

	if (!working) {
		working = selected == &frames[0] ? &frames[1] : &frames[0];
		memset(working, 0, sizeof(*working));
		working->index = frame_index;
		working->start = frame_start;
	}
	strip->whole = inside_target(mask);
	strip->images_allowed = strip->whole;
	if (strip->whole)
		++working->strips;
	else
		++working->mixed_strips;
	return true;
}

void monitor_button_draw_strip_end(struct monitor_button_strip *strip, perf_trace_stamp start, perf_trace_stamp end)
{
	if (active_strip != strip)
		return; /* The contact was reset during the callback. */
	if (strip->whole && working)
		monitor_trace_add_duration(&working->draw, start, end);
	active_strip = strip->previous;
	active_image = strip->previous_image;
}

static enum object_role role_of(const lv_obj_t *obj)
{
	if ((uintptr_t)obj == target_address) return EXIT_BUTTON;
	if (obj == target_display->act_scr) return SCREEN;
	if (obj == target_display->top_layer) return TOP_LAYER;
	if (obj == target_display->sys_layer) return SYSTEM_LAYER;
	if (obj == target_display->prev_scr) return PREVIOUS_SCREEN;
	return OTHER_OBJECT;
}

static struct object_row *object_row_for(const lv_obj_t *obj)
{
	const uintptr_t address = (uintptr_t)obj, design = (uintptr_t)obj->design_cb;
	for (unsigned i = 0; i < working->object_count; ++i) {
		struct object_row *row = &working->objects[i];
		if (row->address == address && row->design == design && row->state == obj->state)
			return row;
	}
	/* Other overlapping widgets must leave a slot for the exit itself. */
	unsigned limit = OBJECT_LIMIT - (!working->has_exit_object && address != target_address);
	if (working->object_count >= limit) {
		++working->object_omitted;
		return &working->extra_objects;
	}
	struct object_row *row = &working->objects[working->object_count++];
	row->address = address;
	row->design = design;
	row->state = obj->state;
	row->bounds = obj->coords;
	row->role = role_of(obj);
	if (row->role == EXIT_BUTTON)
		working->has_exit_object = true;
#if LV_USER_DEFINE_OBJ_ID
	row->id = obj->obj_id;
#endif
	return row;
}

void monitor_button_main_phase(struct monitor_main_draw *trace, enum monitor_button_phase next)
{
	if (!trace || !active_strip || active_strip->main != trace)
		return;
	perf_trace_stamp now = perf_trace_now();
	monitor_trace_add_duration(&trace->timing->elapsed[trace->phase], trace->last, now);
	trace->last = now;
	trace->phase = next;
	++trace->timing->count[next];
}

struct monitor_main_draw *monitor_button_main_bind(const lv_obj_t *obj, const void *rect_dsc)
{
	struct monitor_main_draw *trace = active_strip ? active_strip->main : NULL;
	if (!trace || trace->descriptor || trace->timing->owner != (uintptr_t)obj)
		return NULL;
	trace->descriptor = rect_dsc;
	monitor_button_main_phase(trace, BUTTON_DEFAULTS);
	return trace;
}

struct monitor_main_draw *monitor_button_main_lookup(const void *rect_dsc, enum monitor_button_phase expected)
{
	struct monitor_main_draw *trace = active_strip ? active_strip->main : NULL;
	return trace && trace->descriptor == rect_dsc && trace->phase == expected ? trace : NULL;
}

void monitor_button_main_unbind(struct monitor_main_draw *trace)
{
	if (trace) {
		monitor_button_main_phase(trace, BUTTON_DISPATCH);
		trace->descriptor = NULL;
	}
}

lv_design_res_t monitor_button_draw_design(struct monitor_button_strip *strip, lv_obj_t *obj,
					   const lv_area_t *mask, lv_design_mode_t mode)
{
	if (!working || active_strip != strip)
		return obj->design_cb(obj, mask, mode);
	if (!strip->whole && !inside_target(mask)) {
		if (_lv_area_is_on(mask, &target_bounds))
			++working->mixed_skips;
		return obj->design_cb(obj, mask, mode);
	}

	struct object_row *row = object_row_for(obj);
	/* Each call below is one LVGL cover, main or post callback. Traversal of
	 * children occurs between calls. No object memory is read after return. */
	uintptr_t previous_owner = strip->owner;
	bool previous_allowed = strip->images_allowed;
	struct monitor_main_draw *previous_main = strip->main;
	struct monitor_main_draw scope;
	strip->main = NULL;
	strip->owner = (uintptr_t)obj;
	strip->images_allowed = true;
	if (strip->owner == target_address && mode == LV_DESIGN_DRAW_MAIN && !previous_main) {
		scope.timing = &working->main;
		scope.timing->owner = strip->owner;
		scope.descriptor = NULL;
		scope.query = NULL;
		scope.phase = BUTTON_DISPATCH;
		strip->main = &scope;
	}
	perf_trace_stamp start = perf_trace_now();
	if (strip->main) scope.last = start;
	lv_design_res_t result = obj->design_cb(obj, mask, mode);
	perf_trace_stamp end = perf_trace_now();
	if (working && active_strip == strip) {
		perf_trace_stamp elapsed = elapsed_between(start, end);
		add_elapsed(&row->elapsed[mode], elapsed);
		++row->count[mode];
		add_elapsed(strip->whole ? &working->whole_objects : &working->mixed_objects, elapsed);
		if (strip->main == &scope) {
			monitor_trace_add_duration(&scope.timing->elapsed[scope.phase], scope.last, end);
			add_elapsed(&scope.timing->total, elapsed);
			++scope.timing->calls;
		}
		strip->main = previous_main;
		strip->owner = previous_owner;
		strip->images_allowed = previous_allowed;
	}
	return result;
}

static struct monitor_header_query *current_query(void)
{
	return active_strip && active_strip->main ? active_strip->main->query : NULL;
}

#ifdef RUSAGE_THREAD
static int64_t timeval_us(struct timeval t)
{
	if (t.tv_sec < 0 || t.tv_usec < 0 || t.tv_usec >= 1000000 ||
	    (uint64_t)t.tv_sec > (uint64_t)(INT64_MAX - t.tv_usec) / 1000000)
		return -1;
	return (int64_t)t.tv_sec * 1000000 + t.tv_usec;
}
#endif

static struct header_usage read_thread_usage(struct header_timing *timing)
{
	++timing->samples;
#ifdef RUSAGE_THREAD
	int saved_errno = errno;
	struct rusage r;
	int rc = getrusage(RUSAGE_THREAD, &r);
	errno = saved_errno;
	if (rc == 0)
		return (struct header_usage){{timeval_us(r.ru_utime), timeval_us(r.ru_stime),
			r.ru_minflt, r.ru_majflt, r.ru_nvcsw, r.ru_nivcsw}};
#endif
	++timing->unavailable;
	return (struct header_usage){{-1, -1, -1, -1, -1, -1}};
}

static void add_usage(struct header_usage *sum, const struct header_usage *from, const struct header_usage *to)
{
	/* The monotonic delta/overflow checks work in each counter's native unit. */
	for (unsigned i = 0; i < HEADER_COUNTER_COUNT; ++i)
		sum->value[i] = monitor_trace_add_ns(sum->value[i], from->value[i], to->value[i]);
}

static perf_trace_stamp header_checkpoint(struct monitor_header_query *q, enum monitor_header_phase next)
{
	perf_trace_stamp before = perf_trace_now();
	struct header_usage now = read_thread_usage(q->timing);
	struct header_cost *cost = &q->timing->phase[q->phase];
	/* A counter that went backwards cannot serve as the baseline for the
	 * next interval. The whole-call delta for that field is also unknown. */
	for (unsigned i = 0; i < HEADER_COUNTER_COUNT; ++i) {
		if (now.value[i] >= 0 && now.value[i] < q->previous.value[i]) {
			q->first.value[i] = now.value[i] = -1;
			++q->timing->regressions;
		}
	}
	monitor_trace_add_duration(&cost->elapsed, q->since, before);
	add_usage(&cost->usage, &q->previous, &now);
	++cost->segments;
	q->previous = now;
	q->phase = next;
	q->since = perf_trace_now();
	monitor_trace_add_duration(&q->timing->probe, before, q->since);
	return before;
}

void monitor_header_phase(struct monitor_header_query *q, enum monitor_header_phase next)
{
	if (q && q == current_query() && q->phase != next)
		header_checkpoint(q, next);
}

struct monitor_header_query *monitor_header_dispatch(const void *src, const lv_img_header_t *out)
{
	struct monitor_header_query *q = current_query();
	if (!q || q->phase != HEADER_ENTRY || q->src != src || q->out != out)
		return NULL;
	header_checkpoint(q, HEADER_DISPATCH);
	return q;
}

void monitor_header_callback_begin(struct monitor_header_query *q, const lv_img_decoder_t *decoder)
{
	if (!q || q != current_query()) return;
	header_checkpoint(q, HEADER_CALLBACK);
	q->decoder = decoder;
	q->callback_pc = (uintptr_t)decoder->info_cb;
	q->callback_start = q->since;
	++q->timing->callbacks;
}

void monitor_header_callback_end(struct monitor_header_query *q, lv_res_t result)
{
	if (!q || q != current_query()) return;
	enum monitor_header_phase next = result == LV_RES_OK ? HEADER_RETURN : HEADER_DISPATCH;
	perf_trace_stamp end = q->phase == next ? perf_trace_now() : header_checkpoint(q, next);
	perf_trace_stamp elapsed = elapsed_between(q->callback_start, end);
	if (elapsed.wall_ns >= 0 && (!q->timing->longest_pc || elapsed.wall_ns > q->timing->longest_callback.wall_ns)) {
		q->timing->longest_pc = q->callback_pc;
		q->timing->longest_callback = elapsed;
	}
	if (result == LV_RES_OK)
		q->timing->last_ok_pc = q->callback_pc;
	else
		++q->timing->rejects;
	q->decoder = NULL;
}

struct monitor_header_query *monitor_header_png(const lv_img_decoder_t *decoder, const void *src,
					       const lv_img_header_t *out, lv_img_decoder_info_f_t callback)
{
	struct monitor_header_query *q = current_query();
	if (!q || q->phase != HEADER_CALLBACK || q->decoder != decoder || q->callback_pc != (uintptr_t)callback ||
	    q->src != src || q->out != out)
		return NULL;
	header_checkpoint(q, HEADER_DESCRIPTOR);
	++q->timing->png;
	return q;
}

void monitor_button_pattern_cache_result(struct monitor_main_draw *trace, const void *src, bool reused)
{
	if (!trace || !active_strip || active_strip->main != trace || trace->phase != BUTTON_PATTERN_LOOKUP)
		return;
	trace->timing->lookup_src = (uintptr_t)src;
	if (reused) {
		++trace->timing->reused_headers;
		monitor_button_main_phase(trace, BUTTON_PATTERN_PREPARE);
	}
}

lv_res_t monitor_button_pattern_info(struct monitor_main_draw *trace, const void *src, lv_img_header_t *out)
{
	if (!trace || !active_strip || active_strip->main != trace || trace->query)
		return lv_img_decoder_get_info(src, out);
	monitor_button_main_phase(trace, BUTTON_PATTERN_HEADER);
	if (src != target_pressed_src || !src) {
		lv_res_t result = lv_img_decoder_get_info(src, out);
		monitor_button_main_phase(trace, BUTTON_PATTERN_PREPARE);
		return result;
	}

	perf_trace_stamp start = trace->last; /* Same parent endpoints as R13. */
	struct header_timing *t = &trace->timing->header;
	struct monitor_header_query q = {.timing = t, .src = src, .out = out, .phase = HEADER_ENTRY};
	trace->query = &q;
	t->source = (uintptr_t)src;
	q.first = q.previous = read_thread_usage(t);
	q.since = perf_trace_now();
	monitor_trace_add_duration(&t->probe, start, q.since);
	lv_res_t result = lv_img_decoder_get_info(src, out);
	/* A decoder may synchronously cancel this contact. Never publish into a
	 * discarded frame. The owner itself stays on the stack until we return. */
	bool completed = current_query() == &q;
	if (completed) {
		header_checkpoint(&q, HEADER_RETURN);
		add_usage(&t->total.usage, &q.first, &q.previous);
		++t->calls;
		if (result == LV_RES_OK) ++t->ok;
	}
	trace->query = NULL;
	monitor_button_main_phase(trace, BUTTON_PATTERN_PREPARE);
	if (completed) {
		monitor_trace_add_duration(&t->probe, q.since, trace->last);
		monitor_trace_add_duration(&t->total.elapsed, start, trace->last);
	}
	return result;
}

struct monitor_image_scope *monitor_button_image_scope_current(void)
{
	return active_image;
}

struct monitor_image_timing *monitor_button_image_current(void)
{
	return active_image ? active_image->timing : NULL;
}

bool monitor_button_image_begin(struct monitor_image_scope *scope, const void *src)
{
	scope->previous = active_image;
	scope->timing = NULL;
	if (!active_strip || !active_strip->images_allowed || !working) {
		active_image = NULL;
		return false;
	}
	memset(&scope->sample, 0, sizeof(scope->sample));
	scope->timing = &scope->sample;
	scope->src = src;
	scope->decoder = NULL;
	scope->cache_seen = scope->decoder_error = false;
	scope->start = perf_trace_now();
	active_image = scope;
	return true;
}

void monitor_button_image_resource(struct monitor_image_timing *timing, unsigned type, unsigned long offset,
				   unsigned long size, unsigned width, unsigned height)
{
	timing->has_resource = true;
	timing->resource_type = type;
	timing->offset = offset;
	timing->size = size;
	timing->width = width;
	timing->height = height;
}

static unsigned exit_icon(const struct monitor_image_timing *t)
{
	if (!t->has_resource || t->resource_type != 0) return 0;
	if (t->offset == ROM_RES_MONITOR_HOLDUP_FOCUS_PNG) return PRESSED_ICON;
	if (t->offset == ROM_RES_MONITOR_HOLDUP_UNFOCUS_PNG) return NORMAL_ICON;
	return 0;
}

static struct image_row *image_row_for(const struct monitor_image_scope *scope)
{
	const struct monitor_image_timing *sample = scope->timing;
	const uintptr_t source = (uintptr_t)scope->src;
	for (unsigned i = 0; i < working->image_count; ++i) {
		struct image_row *row = &working->images[i];
		const struct monitor_image_timing *t = &row->timing;
		if (row->owner == active_strip->owner && row->source == source &&
		    t->has_resource == sample->has_resource && t->resource_type == sample->resource_type &&
		    t->offset == sample->offset && t->size == sample->size &&
		    t->width == sample->width && t->height == sample->height)
			return row;
	}
	/* Reserve one detail for each actual exit icon even when background or
	 * overlapping images are drawn first. Overflow retains all other totals. */
	unsigned icon = active_strip->owner == target_address ? exit_icon(sample) : 0;
	unsigned icons = working->exit_icons | icon;
	unsigned limit = IMAGE_LIMIT - !(icons & NORMAL_ICON) - !(icons & PRESSED_ICON);
	if (working->image_count >= limit) {
		++working->image_omitted;
		return &working->extra_images;
	}
	struct image_row *row = &working->images[working->image_count++];
	working->exit_icons = icons;
	row->owner = active_strip->owner;
	row->source = source;
	if (sample->has_resource)
		monitor_button_image_resource(&row->timing, sample->resource_type, sample->offset, sample->size,
					     sample->width, sample->height);
	return row;
}

void monitor_button_image_end(struct monitor_image_scope *scope, bool success)
{
	if (!scope->timing) {
		if (active_strip)
			active_image = scope->previous;
		return;
	}
	if (active_image != scope || !active_strip || !working)
		return;

	perf_trace_stamp elapsed = elapsed_between(scope->start, perf_trace_now());
	/* R12 already captured both ends. Charge only outer image cores, once,
	 * including errors. Nested decoder draws are inside their parent's time. */
	struct monitor_main_draw *drawing = active_strip->main;
	if (drawing && !scope->previous && drawing->timing->owner == active_strip->owner) {
		add_elapsed(&drawing->timing->core, elapsed);
		++drawing->timing->core_calls;
		if (drawing->phase == BUTTON_PATTERN_PAINT)
			add_elapsed(&drawing->timing->paint_core, elapsed);
	}
	struct monitor_image_timing *dst = &image_row_for(scope)->timing;
	const struct monitor_image_timing *src = scope->timing;
	++dst->calls;
	if (!success || scope->decoder_error) ++dst->failures;
	dst->hits += src->hits;
	dst->misses += src->misses;
	dst->bypasses += src->bypasses;
	dst->decode_n += src->decode_n;
	dst->convert_n += src->convert_n;
	dst->map_n += src->map_n;
	dst->blend_n += src->blend_n;
	add_elapsed(&dst->total, elapsed);
	add_elapsed(&dst->cache, src->cache);
	add_elapsed(&dst->decode, src->decode);
	add_elapsed(&dst->convert, src->convert);
	add_elapsed(&dst->map, src->map);
	add_elapsed(&dst->blend, src->blend);
	add_elapsed(&dst->children, src->children);

	active_image = scope->previous;
	if (active_image)
		add_elapsed(&active_image->timing->children, elapsed);
}

#define US(stamp) perf_trace_us(0, (stamp).wall_ns), perf_trace_us(0, (stamp).cpu_ns)

static const char *asset_name(const struct monitor_image_timing *t)
{
	if (!t->has_resource) return "unknown";
	if (t->resource_type == 1) return "raw";
	if (t->resource_type != 0) return "unknown";
	if (exit_icon(t) == PRESSED_ICON) return "exit_pressed";
	if (exit_icon(t) == NORMAL_ICON) return "exit_normal";
	return "rom";
}

static void report_object(long long cb, unsigned long long index, const struct object_row *obj, bool overflow)
{
	static const char *const roles[] = {"object", "exit", "screen", "top", "system", "previous"};
	printf("[PERF_R12] object callback_us=%lld index=%llu obj=0x%lx id=%u role=%s design_pc=0x%lx state=0x%x"
	       " x1=%d y1=%d x2=%d y2=%d cover_n=%u main_n=%u post_n=%u (wall_us/thread_cpu_us)"
	       " cover=%lld/%lld main=%lld/%lld post=%lld/%lld\n",
	       cb, index, (unsigned long)obj->address, obj->id, overflow ? "overflow" : roles[obj->role],
	       (unsigned long)obj->design, obj->state, obj->bounds.x1, obj->bounds.y1, obj->bounds.x2, obj->bounds.y2,
	       obj->count[LV_DESIGN_COVER_CHK], obj->count[LV_DESIGN_DRAW_MAIN], obj->count[LV_DESIGN_DRAW_POST],
	       US(obj->elapsed[LV_DESIGN_COVER_CHK]), US(obj->elapsed[LV_DESIGN_DRAW_MAIN]),
	       US(obj->elapsed[LV_DESIGN_DRAW_POST]));
}

static void report_image(long long cb, unsigned long long index, const struct image_row *image, bool overflow)
{
	const struct monitor_image_timing *t = &image->timing;
	perf_trace_stamp self = duration_remainder(t->total, t->children);
	printf("[PERF_R12] image callback_us=%lld index=%llu owner=0x%lx src=0x%lx asset=%s res_type=%d offset=0x%lx"
	       " size=%lu width=%u height=%u calls=%u hits=%u misses=%u bypasses=%u failures=%u"
	       " decode_n=%u convert_n=%u map_n=%u blend_n=%u (wall_us/thread_cpu_us) total=%lld/%lld self=%lld/%lld"
	       " cache=%lld/%lld decode=%lld/%lld convert=%lld/%lld map=%lld/%lld blend=%lld/%lld\n",
	       cb, index, (unsigned long)image->owner, (unsigned long)image->source, overflow ? "overflow" : asset_name(t),
	       t->has_resource ? (int)t->resource_type : -1, t->offset, t->size, t->width, t->height,
	       t->calls, t->hits, t->misses, t->bypasses, t->failures,
	       t->decode_n, t->convert_n, t->map_n, t->blend_n, US(t->total), US(self), US(t->cache), US(t->decode),
	       US(t->convert), US(t->map), US(t->blend));
}

static perf_trace_stamp sum_phases(const struct button_main_timing *t, unsigned first, unsigned last)
{
	perf_trace_stamp total = {0, 0};
	for (unsigned i = first; i <= last; ++i)
		add_elapsed(&total, t->elapsed[i]);
	return total;
}

#define HEADER_USAGE_FORMAT " utime_us=%lld stime_us=%lld minflt=%lld majflt=%lld nvcsw=%lld nivcsw=%lld"
#define HEADER_USAGE_VALUES(u) (long long)(u).value[USER_US], (long long)(u).value[SYSTEM_US], \
	(long long)(u).value[MINOR_FAULTS], (long long)(u).value[MAJOR_FAULTS], \
	(long long)(u).value[VOLUNTARY_SWITCHES], (long long)(u).value[INVOLUNTARY_SWITCHES]

static void report_header(const char *key, const struct header_timing *t, unsigned header_n)
{
	if (!t->calls) return;
	static const char *const names[HEADER_PHASE_COUNT] = {
		"entry", "dispatch", "callback", "descriptor", "signature", "ihdr", "validate", "return"
	};
	perf_trace_stamp longest = t->longest_pc ? t->longest_callback : (perf_trace_stamp){-1, -1};
	printf("[PERF_R15] header %s src=0x%lx asset=exit_pressed calls=%u r13_header_n=%u ok=%u"
	       " callbacks=%u rejects=%u png=%u last_ok_pc=0x%lx longest_pc=0x%lx samples=%u unavailable=%u regressions=%u"
	       " (wall_us/thread_cpu_us) total=%lld/%lld probe=%lld/%lld longest_cb_incl_probe=%lld/%lld"
	       HEADER_USAGE_FORMAT "\n", key, (unsigned long)t->source, t->calls, header_n, t->ok,
	       t->callbacks, t->rejects, t->png, (unsigned long)t->last_ok_pc, (unsigned long)t->longest_pc,
	       t->samples, t->unavailable, t->regressions, US(t->total.elapsed), US(t->probe), US(longest),
	       HEADER_USAGE_VALUES(t->total.usage));
	for (unsigned i = 0; i < HEADER_PHASE_COUNT; ++i) {
		const struct header_cost *s = &t->phase[i];
		if (s->segments)
			printf("[PERF_R15] phase %s src=0x%lx phase=%s segments=%u (wall_us/thread_cpu_us)"
			       " elapsed=%lld/%lld" HEADER_USAGE_FORMAT "\n", key, (unsigned long)t->source,
			       names[i], s->segments, US(s->elapsed), HEADER_USAGE_VALUES(s->usage));
	}
}

static void report_main(long long cb, unsigned long long index, const struct button_main_timing *t)
{
	if (!t->calls) return;
	const perf_trace_stamp *p = t->elapsed;
	perf_trace_stamp style = sum_phases(t, BUTTON_STYLE_BASE, BUTTON_STYLE_SCALE);
	perf_trace_stamp rect = sum_phases(t, BUTTON_RECT_OTHER, BUTTON_OUTLINE);
	perf_trace_stamp pattern = sum_phases(t, BUTTON_PATTERN_PREPARE, BUTTON_PATTERN_CLEANUP);
	perf_trace_stamp header = sum_phases(t, BUTTON_PATTERN_LOOKUP, BUTTON_PATTERN_HEADER);
	unsigned header_n = t->reused_headers + t->count[BUTTON_PATTERN_HEADER];
	perf_trace_stamp outside_core = duration_remainder(t->total, t->core);
	perf_trace_stamp paint_other = duration_remainder(p[BUTTON_PATTERN_PAINT], t->paint_core);
	char key[112];
	snprintf(key, sizeof(key), "callback_us=%lld index=%llu owner=0x%lx",
		 cb, index, (unsigned long)t->owner);
	printf("[PERF_R13] main %s main_n=%u base_n=%u core_n=%u (wall_us/thread_cpu_us)"
	       " total=%lld/%lld dispatch=%lld/%lld defaults=%lld/%lld border_post=%lld/%lld style=%lld/%lld"
	       " coords=%lld/%lld rect=%lld/%lld corner=%lld/%lld core=%lld/%lld outside_core=%lld/%lld\n",
	       key, t->calls, t->count[BUTTON_DEFAULTS], t->core_calls, US(t->total), US(p[BUTTON_DISPATCH]),
	       US(p[BUTTON_DEFAULTS]), US(p[BUTTON_BORDER_POST]), US(style), US(p[BUTTON_COORDS]), US(rect),
	       US(p[BUTTON_CORNER]), US(t->core), US(outside_core));
	printf("[PERF_R13] style %s (wall_us/thread_cpu_us) total=%lld/%lld base=%lld/%lld bg=%lld/%lld"
	       " border=%lld/%lld outline=%lld/%lld pattern=%lld/%lld shadow=%lld/%lld value=%lld/%lld scale=%lld/%lld\n",
	       key, US(style), US(p[BUTTON_STYLE_BASE]), US(p[BUTTON_STYLE_BG]), US(p[BUTTON_STYLE_BORDER]),
	       US(p[BUTTON_STYLE_OUTLINE]), US(p[BUTTON_STYLE_PATTERN]), US(p[BUTTON_STYLE_SHADOW]),
	       US(p[BUTTON_STYLE_VALUE]), US(p[BUTTON_STYLE_SCALE]));
	printf("[PERF_R13] rect %s (wall_us/thread_cpu_us) total=%lld/%lld other=%lld/%lld shadow=%lld/%lld"
	       " bg=%lld/%lld pattern=%lld/%lld border=%lld/%lld value=%lld/%lld outline=%lld/%lld\n",
	       key, US(rect), US(p[BUTTON_RECT_OTHER]), US(p[BUTTON_SHADOW]), US(p[BUTTON_BACKGROUND]),
	       US(pattern), US(p[BUTTON_BORDER]), US(p[BUTTON_VALUE]), US(p[BUTTON_OUTLINE]));
	printf("[PERF_R13] pattern %s header_n=%u paint_n=%u (wall_us/thread_cpu_us) total=%lld/%lld"
	       " prepare=%lld/%lld header=%lld/%lld paint=%lld/%lld cleanup=%lld/%lld core=%lld/%lld paint_other=%lld/%lld\n",
	       key, header_n, t->count[BUTTON_PATTERN_PAINT],
	       US(pattern), US(p[BUTTON_PATTERN_PREPARE]), US(header), US(p[BUTTON_PATTERN_PAINT]),
	       US(p[BUTTON_PATTERN_CLEANUP]), US(t->paint_core), US(paint_other));
	if (t->lookup_src)
		printf("[PERF_R16] header %s src=0x%lx asset=exit_pressed reused=%u fallback=%u"
		       " (wall_us/thread_cpu_us) lookup=%lld/%lld\n",
		       key, (unsigned long)t->lookup_src, t->reused_headers,
		       t->count[BUTTON_PATTERN_LOOKUP] - t->reused_headers, US(p[BUTTON_PATTERN_LOOKUP]));
	report_header(key, &t->header, header_n);
}

static struct {
	struct button_frame frame;
	lv_area_t bounds;
	unsigned long long count;
	bool valid;
} draw_snapshot;

void monitor_button_draw_snapshot(void)
{
	draw_snapshot.valid = selected != NULL;
	if (selected) {
		draw_snapshot.frame = *selected;
		draw_snapshot.bounds = target_bounds;
		draw_snapshot.count = matching_frames;
	}
}

void monitor_button_draw_report(perf_trace_stamp callback, long long r11_index)
{
	long long cb = perf_trace_us(0, callback.wall_ns);
	const struct button_frame *frame = draw_snapshot.valid ? &draw_snapshot.frame : NULL;
	if (!frame) {
		printf("[PERF_R12] rect callback_us=%lld refresh_n=0 index=-1 r11_index=%lld\n", cb, r11_index);
		return;
	}
	perf_trace_stamp other = duration_remainder(frame->draw, frame->whole_objects);
	printf("[PERF_R12] rect callback_us=%lld refresh_n=%llu index=%llu r11_index=%lld start_us=%lld end_us=%lld"
	       " x1=%d y1=%d x2=%d y2=%d strips=%u mixed_strips=%u mixed_skips=%u"
	       " objects=%u images=%u object_omitted=%u image_omitted=%u (wall_us/thread_cpu_us)"
	       " draw=%lld/%lld full_obj=%lld/%lld other=%lld/%lld mixed_obj=%lld/%lld\n",
	       cb, draw_snapshot.count, frame->index, r11_index, perf_trace_us(0, frame->start.wall_ns),
	       perf_trace_us(0, frame->end.wall_ns), draw_snapshot.bounds.x1, draw_snapshot.bounds.y1, draw_snapshot.bounds.x2, draw_snapshot.bounds.y2,
	       frame->strips, frame->mixed_strips, frame->mixed_skips, frame->object_count, frame->image_count,
	       frame->object_omitted, frame->image_omitted, US(frame->draw), US(frame->whole_objects), US(other),
	       US(frame->mixed_objects));
	for (unsigned i = 0; i < frame->object_count; ++i)
		report_object(cb, frame->index, &frame->objects[i], false);
	if (frame->object_omitted)
		report_object(cb, frame->index, &frame->extra_objects, true);
	for (unsigned i = 0; i < frame->image_count; ++i)
		report_image(cb, frame->index, &frame->images[i], false);
	if (frame->image_omitted)
		report_image(cb, frame->index, &frame->extra_images, true);
	report_main(cb, frame->index, &frame->main);
}
#endif
