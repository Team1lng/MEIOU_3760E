#ifndef MEIOU_MONITOR_BUTTON_DRAW_TRACE_H
#define MEIOU_MONITOR_BUTTON_DRAW_TRACE_H

#if PERF_TRACE_VERBOSE
#include "../include/api/monitor_exit_trace.h"
#include "../lvgl/src/lv_core/lv_obj.h"
#include "../lvgl/src/lv_draw/lv_img_decoder.h"

/* Durations are accumulated in ns on the calling thread. Cache time includes
 * decode and conversion. Map time includes the actual pixel blends. */
struct monitor_image_timing {
	perf_trace_stamp total, cache, decode, convert, map, blend, children;
	unsigned calls, failures, hits, misses, bypasses, decode_n, convert_n, map_n, blend_n;
	bool has_resource;
	unsigned resource_type, width, height;
	unsigned long offset, size;
};

struct monitor_image_scope {
	struct monitor_image_timing *timing;
	struct monitor_image_scope *previous;
	const void *src, *decoder;
	bool decoder_error, cache_seen;
	perf_trace_stamp start;
	struct monitor_image_timing sample;
};

/* One mutually exclusive phase is running on the UI thread. The groups
 * below are contiguous so the reporter can also give their parent totals. */
enum monitor_button_phase {
	BUTTON_DISPATCH, BUTTON_DEFAULTS, BUTTON_BORDER_POST,
	BUTTON_STYLE_BASE, BUTTON_STYLE_BG, BUTTON_STYLE_BORDER, BUTTON_STYLE_OUTLINE,
	BUTTON_STYLE_PATTERN, BUTTON_STYLE_SHADOW, BUTTON_STYLE_VALUE, BUTTON_STYLE_SCALE,
	BUTTON_COORDS,
	BUTTON_RECT_OTHER, BUTTON_SHADOW, BUTTON_BACKGROUND,
	BUTTON_PATTERN_PREPARE, BUTTON_PATTERN_LOOKUP, BUTTON_PATTERN_HEADER, BUTTON_PATTERN_PAINT, BUTTON_PATTERN_CLEANUP,
	BUTTON_BORDER, BUTTON_VALUE, BUTTON_OUTLINE,
	BUTTON_CORNER, BUTTON_PHASE_COUNT
};

struct monitor_main_draw;
struct monitor_button_strip {
	struct monitor_button_strip *previous;
	struct monitor_image_scope *previous_image;
	struct monitor_main_draw *main;
	uintptr_t owner;
	bool whole, images_allowed;
};

struct monitor_main_draw *monitor_button_main_bind(const lv_obj_t *obj, const void *rect_dsc);
struct monitor_main_draw *monitor_button_main_lookup(const void *rect_dsc, enum monitor_button_phase expected);
void monitor_button_main_unbind(struct monitor_main_draw *trace);
void monitor_button_main_phase(struct monitor_main_draw *trace, enum monitor_button_phase next);
#define MONITOR_BUTTON_PHASE(trace, next) do { if (trace) monitor_button_main_phase(trace, next); } while (0)

void monitor_button_draw_reset(void);
void monitor_button_draw_target(const lv_obj_t *button);
void monitor_button_draw_pattern_target(const lv_obj_t *button, const void *pressed_src);
void monitor_button_draw_frame_begin(unsigned long long index, perf_trace_stamp start);
void monitor_button_draw_frame_end(perf_trace_stamp end);
void monitor_button_draw_snapshot(void);
void monitor_button_draw_report(perf_trace_stamp callback, long long r11_index);

bool monitor_button_draw_strip_begin(struct monitor_button_strip *strip, const lv_disp_t *display,
				     const lv_area_t *mask);
void monitor_button_draw_strip_end(struct monitor_button_strip *strip, perf_trace_stamp start, perf_trace_stamp end);
lv_design_res_t monitor_button_draw_design(struct monitor_button_strip *strip, lv_obj_t *obj,
					   const lv_area_t *mask, lv_design_mode_t mode);

bool monitor_button_image_begin(struct monitor_image_scope *scope, const void *src);
void monitor_button_image_end(struct monitor_image_scope *scope, bool success);
struct monitor_image_scope *monitor_button_image_scope_current(void);
struct monitor_image_timing *monitor_button_image_current(void);
void monitor_button_image_resource(struct monitor_image_timing *timing, unsigned type, unsigned long offset,
				   unsigned long size, unsigned width, unsigned height);

enum monitor_header_phase {
	HEADER_ENTRY, HEADER_DISPATCH, HEADER_CALLBACK, HEADER_DESCRIPTOR,
	HEADER_SIGNATURE, HEADER_IHDR, HEADER_VALIDATE, HEADER_RETURN, HEADER_PHASE_COUNT
};
struct monitor_header_query;
void monitor_button_pattern_cache_result(struct monitor_main_draw *trace, const void *src, bool reused);
lv_res_t monitor_button_pattern_info(struct monitor_main_draw *trace, const void *src, lv_img_header_t *out);
struct monitor_header_query *monitor_header_dispatch(const void *src, const lv_img_header_t *out);
void monitor_header_callback_begin(struct monitor_header_query *q, const lv_img_decoder_t *decoder);
void monitor_header_callback_end(struct monitor_header_query *q, lv_res_t result);
struct monitor_header_query *monitor_header_png(const lv_img_decoder_t *decoder, const void *src,
					       const lv_img_header_t *out, lv_img_decoder_info_f_t callback);
void monitor_header_phase(struct monitor_header_query *q, enum monitor_header_phase next);
#define MONITOR_HEADER_PHASE(q, next) do { if (q) monitor_header_phase(q, next); } while (0)
#else
#define MONITOR_BUTTON_PHASE(trace, next) ((void)0)
#define MONITOR_HEADER_PHASE(q, next) ((void)0)
#endif
#endif
