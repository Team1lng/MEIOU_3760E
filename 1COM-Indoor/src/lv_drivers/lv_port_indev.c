/**
 * @file lv_port_indev_templ.c
 *
 */

 /*Copy this file as "lv_port_indev.c" and set this value to "1" to enable content*/
#if 1

/*********************
 *      INCLUDES
 *********************/
#include "lv_port_indev.h"
#include "lv_port_disp.h"
#include "../include/api/monitor_exit_trace.h"
#if PERF_TRACE_VERBOSE
#include "monitor_button_draw_trace.h"
#endif


#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include <fcntl.h>
#include <linux/input.h>
#include <limits.h>
#include <poll.h>
#include <sys/ioctl.h>

#ifndef PERF_TRACE_TYPE_LOG
#define PERF_TRACE_TYPE_LOG 0
#endif
/* Keep synchronous touch-path output opt-in; PERF summaries stay enabled. */
#ifndef PERF_TRACE_TOUCH_LOG
#define PERF_TRACE_TOUCH_LOG 0
#endif


/*********************
 *      DEFINES
 *********************/

/**********************
 *      TYPEDEFS
 **********************/

/**********************
 *  STATIC PROTOTYPES
 **********************/

static void touchpad_init(void);
static bool touchpad_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data);
#if 0
static bool touchpad_is_pressed(void);
static void touchpad_get_xy(lv_coord_t * x, lv_coord_t * y);

static void mouse_init(void);
static bool mouse_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data);
static bool mouse_is_pressed(void);
static void mouse_get_xy(lv_coord_t * x, lv_coord_t * y);

static void keypad_init(void);
static bool keypad_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data);
static uint32_t keypad_get_key(void);

static void encoder_init(void);
static bool encoder_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data);
static void encoder_handler(void);

static void button_init(void);
static bool button_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data);
static int8_t button_get_pressed_id(void);
static bool button_is_pressed(uint8_t id);
#endif
/**********************
 *  STATIC VARIABLES
 **********************/
lv_indev_t * indev_touchpad;
lv_indev_t * indev_mouse;
lv_indev_t * indev_keypad;
lv_indev_t * indev_encoder;
lv_indev_t * indev_button;

//static int32_t encoder_diff;
//static lv_indev_state_t encoder_state;

/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/
static int evdev_fd = -1;
static clockid_t evdev_clock = CLOCK_REALTIME;
static int evdev_key_val;
static lv_indev_state_t keypad_state;

struct touch_frame {
    int x, y;
    lv_indev_state_t state;
    int64_t down_us;
};
/* Only SYN_REPORT publishes pending to current. LVGL may poll between events. */
static struct touch_frame pending, current;
/* GSLX680 allocates slots 0..10. The ICN controller uses fewer. */
enum { TOUCH_SLOTS = 11, REPORTS_PER_TASK = 16 };
/* reports counts frames already consumed in the current LVGL read loop.
 * An empty first poll ends that loop unless the same press resumes it. */
static unsigned reports, recheck_report;
static struct { int x, y; } slot_point[TOUCH_SLOTS];
static int evdev_slot, pointer_slot;
static int64_t contact_page_us = -1;
static bool delivered_press;
static bool partial_frame;
static enum { TOUCH_SYNCED, TOUCH_SKIP_REPORT, TOUCH_WAIT_UP } touch_sync;

bool lv_port_touch_pending(void)
{
    if (partial_frame || touch_sync != TOUCH_SYNCED || current.state == LV_INDEV_STATE_PR)
        return true;
    struct pollfd fd = {.fd = evdev_fd, .events = POLLIN};
    return poll(&fd, 1, 0) != 0;   /* On an error, defer optional work too. */
}

#if PERF_TRACE_VERBOSE
static unsigned int pending_abs48;

enum touch_trace_source { TRACE_ABS48, TRACE_BTN_TOUCH, TRACE_BTN_MOUSE };
struct touch_trace_sample {
    unsigned parts, report;
    enum touch_trace_source source;
    clockid_t clock;
    bool down, poll_again;
    int poll_rc;
    short poll_revents;
    int64_t event_us;
    perf_trace_stamp read_start, edge_read, read_end, state_applied, returned, delivery, lvgl;
    perf_trace_stamp read, type_log, touch_log, diag_log, poll, read_return;
    perf_trace_stamp frame_read, state_apply, point_map, input_dispatch, press_callback;
    perf_trace_stamp dispatch_start;
    perf_trace_stamp r20_lvgl[MONITOR_TOUCH_PHASE_COUNT];
    perf_trace_stamp r20_button[MONITOR_TOUCH_BUTTON_PHASE_COUNT];
    bool r20_post_press_read_captured;
#if PERF_TRACE_EXIT_PHASE_USAGE
    struct monitor_usage_cost ops_usage;
    perf_trace_stamp ops_outer_start, ops_start_at, ops_start_ready;
    perf_trace_stamp ops_end_at, ops_cost_return, ops_return_observed, ops_outer_end;
    bool ops_usage_captured;
#endif
};

static enum { TRACE_NO_EDGE, TRACE_EDGE, TRACE_INVALID } trace_frame_status;
static bool trace_deliver, trace_frozen;
static const lv_obj_t *trace_down_obj, *trace_releasing_obj;
static struct touch_trace_sample trace_frame, trace_down, frozen_down, frozen_up;
/* Start of each read segment, independent of synchronous touch-path output. */
static perf_trace_stamp touch_poll_start = {-1, -1};
static perf_trace_stamp button_phase_start[MONITOR_TOUCH_BUTTON_PHASE_COUNT];
static bool button_phase_started[MONITOR_TOUCH_BUTTON_PHASE_COUNT];
#if PERF_TRACE_EXIT_PHASE_USAGE
static struct monitor_usage_point ops_usage_start;
#endif

/* One UI-thread timeline, clipped at the R9 press dispatch and release read.
 * Task, input and event hooks hand the same interval to exactly one owner. */
enum span_kind { SPAN_PRESS, SPAN_INPUT, SPAN_READ, SPAN_MOVE, SPAN_STEADY, SPAN_EMPTY,
                 SPAN_PARTIAL, SPAN_TASK, SPAN_GAP, SPAN_KIND_COUNT };
enum { FIRST_SPANS = 24 };
struct touch_span {
    enum span_kind kind;
    uintptr_t pc;
    lv_point_t point;
    unsigned long long index;
    perf_trace_stamp begin, end;
};
static const lv_point_t no_point = {-1, -1};
static const lv_obj_t *exit_button;
#if PERF_TRACE_PRESS_USAGE
static struct monitor_usage_point press_signal[2], press_focus[2];
#elif PERF_TRACE_EXIT_HANDOFF_USAGE
static struct monitor_usage_point exit_touch[2];
#endif
static const void *exit_pressed_src;
static lv_design_cb_t control_design;
/* The UI thread retains these measurements across this manual monitor visit.
 * R9 already samples the event and LVGL dispatch for each matched tap. */
static int prewarm_ready;
static int64_t prewarm_flip_us;
static perf_trace_stamp prewarm_start, prewarm_end;
struct control_timing {
    bool captured;
    int id;
    clockid_t clock;
    int64_t down_event, up_event, down_dispatch, up_dispatch;
};
static struct control_timing first_control;

void monitor_touch_trace_prewarm(int64_t flip_us, perf_trace_stamp start, perf_trace_stamp end, bool ready)
{
    prewarm_flip_us = flip_us;
    prewarm_start = start;
    prewarm_end = end;
    prewarm_ready = ready;
#if PERF_TRACE_EXIT_HANDOFF_USAGE || PERF_TRACE_EXIT_PHASE_USAGE
    /* Resolve the thread-counter call during the existing idle warm-up.
     * This sample is never an endpoint of a real contact. */
    if (exit_button && !trace_frozen) {
        struct monitor_usage_point warm;
        monitor_usage_capture(&warm, perf_trace_now());
    }
#endif
}
static const lv_task_t *exit_display_task;
static bool exit_refresh_window;
struct touch_recheck_trace {
    bool attempted, hit, same_task;
    int rc;
    short revents;
    perf_trace_stamp start, end;
};
struct touch_window {
    enum { WINDOW_IDLE, WINDOW_OPEN, WINDOW_ENDED } state;
    enum span_kind sample_kind;
    lv_point_t sample_point;
    perf_trace_stamp press_return;
    struct touch_recheck_trace recheck;
    struct touch_span current, detail[FIRST_SPANS + 1];
    perf_trace_stamp total[SPAN_KIND_COUNT];
    unsigned long long count[SPAN_KIND_COUNT], spans;
    int64_t longest_overflow_ns;
};
static struct touch_window window;

void monitor_touch_trace_exit_pattern(lv_obj_t *button, const void *pressed_src)
{
    lv_disp_t *display = button && monitor_exit_trace_recording() ? lv_obj_get_disp(button) : NULL;
    exit_button = display ? button : NULL;
    exit_pressed_src = display ? pressed_src : NULL;
    control_design = display ? lv_obj_get_design_cb(button) : NULL;
    exit_display_task = display ? display->refr_task : NULL;
    monitor_refresh_watch_workers(exit_display_task != NULL);
}

void monitor_touch_trace_exit_button(lv_obj_t *button)
{
    monitor_touch_trace_exit_pattern(button, NULL);
}

static void window_begin(perf_trace_stamp press)
{
    exit_refresh_window = exit_button && trace_down_obj == exit_button;
    if (exit_refresh_window) {
        window.recheck = (struct touch_recheck_trace){
            .same_task = true, .start = {-1, -1}, .end = {-1, -1},
        };
        monitor_refresh_trace_reset();
        monitor_button_draw_pattern_target(trace_down_obj, exit_pressed_src);
    }
    window.state = WINDOW_OPEN;
    window.spans = 0;
    window.press_return = (perf_trace_stamp){-1, -1};
    window.current = (struct touch_span){.kind = SPAN_PRESS, .begin = press, .point = no_point};
    for (unsigned i = 0; i < SPAN_KIND_COUNT; ++i) {
        window.total[i] = (perf_trace_stamp){0, 0};
        window.count[i] = 0;
    }
}

static void window_close_span(perf_trace_stamp end)
{
    struct touch_span *span = &window.current;
    span->end = end;
    span->index = window.spans++;
    ++window.count[span->kind];
    monitor_trace_add_duration(&window.total[span->kind], span->begin, end);
    if (span->index < FIRST_SPANS) {
        window.detail[span->index] = *span;
    } else {
        /* Keep all totals and the slowest later interval even on a long hold. */
        int64_t elapsed = monitor_trace_add_ns(0, span->begin.wall_ns, end.wall_ns);
        if (span->index == FIRST_SPANS || elapsed > window.longest_overflow_ns) {
            window.longest_overflow_ns = elapsed;
            window.detail[FIRST_SPANS] = *span;
        }
    }
}

static void window_next(enum span_kind kind, uintptr_t pc, lv_point_t point, perf_trace_stamp now)
{
    window_close_span(now);
    window.current = (struct touch_span){.kind = kind, .pc = pc, .point = point, .begin = now};
}

void monitor_touch_trace_task(const lv_task_t *task)
{
    if (window.state != WINDOW_OPEN)
        return;
    perf_trace_stamp now = perf_trace_now();
    if (!task) {
        if (exit_refresh_window && window.current.kind == SPAN_TASK &&
            window.current.pc == (uintptr_t)_lv_disp_refr_task)
            monitor_refresh_trace_end(now);
        window_next(SPAN_GAP, 0, no_point, now);
    } else if (task->task_cb == _lv_indev_read_task && task->user_data == indev_touchpad) {
        window_next(SPAN_INPUT, 0, no_point, now);
    } else {
        window_next(SPAN_TASK, (uintptr_t)task->task_cb, no_point, now);
        if (exit_refresh_window && task == exit_display_task && task->task_cb == _lv_disp_refr_task)
            monitor_refresh_trace_begin(window.spans, now);
    }
}

void monitor_touch_trace_press_return(const lv_indev_t *indev)
{
    if (window.state == WINDOW_OPEN && indev == indev_touchpad && window.current.kind == SPAN_PRESS) {
        window.press_return = perf_trace_now();
        if (trace_deliver && trace_frame.down) {
            monitor_trace_add_duration(&trace_frame.press_callback, trace_frame.lvgl, window.press_return);
            trace_down.press_callback = trace_frame.press_callback;
        }
        window_next(SPAN_INPUT, 0, no_point, window.press_return);
    }
}

void monitor_touch_trace_sample_done(const lv_indev_t *indev)
{
    if (indev == indev_touchpad && trace_deliver && trace_frame.dispatch_start.wall_ns >= 0) {
        monitor_trace_add_duration(&trace_frame.input_dispatch, trace_frame.dispatch_start, perf_trace_now());
        if (trace_frame.down)
            trace_down = trace_frame;
        /* Only the original release may finish the frozen dispatch. Another
         * tap can arrive before the UI polls the first standby submission. */
        else if (trace_frozen && trace_frame.event_us == frozen_up.event_us &&
                 trace_frame.edge_read.wall_ns == frozen_up.edge_read.wall_ns)
            frozen_up = trace_frame;
    }
    if (window.state == WINDOW_OPEN && indev == indev_touchpad && window.current.kind != SPAN_INPUT)
        window_next(SPAN_INPUT, 0, no_point, perf_trace_now());
}

static void trace_discard_contact(void)
{
    trace_frame_status = partial_frame ? TRACE_INVALID : TRACE_NO_EDGE;
    trace_deliver = false;
    trace_down_obj = trace_releasing_obj = NULL;
    if (!trace_frozen) {
        window.state = WINDOW_IDLE;
        exit_refresh_window = false;
        monitor_refresh_trace_reset();
    }
}

void monitor_touch_trace_reset(void)
{
    trace_frozen = false;
#if PERF_TRACE_EXIT_HANDOFF_USAGE
    exit_touch[0].present = exit_touch[1].present = false;
#endif
    prewarm_ready = -1;
    prewarm_flip_us = -1;
    prewarm_start = prewarm_end = (perf_trace_stamp){-1, -1};
    first_control.captured = false;
    exit_button = NULL;
    exit_pressed_src = NULL;
    control_design = NULL;
    exit_display_task = NULL;
    monitor_refresh_watch_workers(false);
    trace_discard_contact();
}

static void trace_edge(const struct input_event *ev, bool down)
{
    if (trace_frame_status != TRACE_NO_EDGE) {
        /* Multiple edges in one report cannot all have been delivered. */
        trace_frame_status = TRACE_INVALID;
        trace_down_obj = NULL;
        if (!trace_frozen) {
            window.state = WINDOW_IDLE;
            exit_refresh_window = false;
            monitor_refresh_trace_reset();
        }
        return;
    }
    trace_frame_status = TRACE_EDGE;
    trace_frame = (struct touch_trace_sample){
        .source = ev->type == EV_ABS ? TRACE_ABS48 :
                  ev->code == BTN_TOUCH ? TRACE_BTN_TOUCH : TRACE_BTN_MOUSE,
        .clock = evdev_clock,
        .down = down,
        .event_us = (int64_t)ev->time.tv_sec * 1000000 + ev->time.tv_usec,
        .edge_read = perf_trace_now(),
    };
    if (!down && window.state == WINDOW_OPEN) {
        window_close_span(trace_frame.edge_read);
        window.state = WINDOW_ENDED;
    }
}

static void trace_read_segment(void)
{
    if (trace_frame_status != TRACE_EDGE)
        return;
    trace_frame.read_end = perf_trace_now();
    if (trace_frame.parts++ == 0)
        trace_frame.read_start = touch_poll_start;
    monitor_trace_add_duration(&trace_frame.read, touch_poll_start, trace_frame.read_end);
}

/* LVGL calls these hooks only for the actual input dispatch. Object identity
 * and the synchronously executing release bind the callback to this contact. */
void monitor_touch_trace_delivered(const lv_indev_t *indev)
{
    if (indev != indev_touchpad)
        return;
    if (trace_deliver) {
        trace_frame.delivery = perf_trace_now();
        trace_frame.dispatch_start = trace_frame.delivery;
    }
    if (window.state == WINDOW_OPEN)
        window_next(window.sample_kind, 0, window.sample_point, perf_trace_now());
}

void monitor_touch_trace_event(const lv_indev_t *indev, const lv_obj_t *obj, bool down)
{
    if (indev != indev_touchpad || !trace_deliver || trace_frame.down != down)
        return;
    if (down) {
        trace_frame.lvgl = perf_trace_now();
        trace_down = trace_frame;
        trace_down_obj = obj;
        for (unsigned i = 0; i < MONITOR_TOUCH_BUTTON_PHASE_COUNT; ++i) {
            button_phase_start[i] = (perf_trace_stamp){-1, -1};
            button_phase_started[i] = false;
        }
        if (!trace_frozen)
            window_begin(trace_frame.lvgl);
    } else if (trace_down_obj == obj) {
        trace_frame.lvgl = perf_trace_now();
        trace_releasing_obj = obj;
        if (!trace_frozen && control_design && !first_control.captured && obj && obj->design_cb == control_design) {
            first_control.captured = true;
#if LV_USER_DEFINE_OBJ_ID
            first_control.id = (int)obj->obj_id;
#else
            first_control.id = -1;
#endif
            first_control.clock = trace_frame.clock;
            first_control.down_event = trace_down.event_us;
            first_control.up_event = trace_frame.event_us;
            first_control.down_dispatch = perf_trace_us(0, trace_down.lvgl.wall_ns);
            first_control.up_dispatch = perf_trace_us(0, trace_frame.lvgl.wall_ns);
        }
    }
}

bool monitor_touch_trace_press_active(const lv_indev_t *indev)
{
    return indev == indev_touchpad && trace_deliver && trace_frame.down &&
           trace_frame.dispatch_start.wall_ns >= 0;
}

void monitor_touch_trace_phase_record(const lv_indev_t *indev,
                                     enum monitor_touch_trace_phase phase,
                                     perf_trace_stamp start, perf_trace_stamp end)
{
    if (!monitor_touch_trace_press_active(indev) || phase >= MONITOR_TOUCH_PHASE_COUNT)
        return;
    monitor_trace_add_duration(&trace_frame.r20_lvgl[phase], start, end);
    if (trace_down_obj)
        trace_down.r20_lvgl[phase] = trace_frame.r20_lvgl[phase];
}

#if PERF_TRACE_PRESS_USAGE
void monitor_touch_trace_usage(const lv_indev_t *indev, const lv_obj_t *obj,
                               enum monitor_touch_trace_phase phase, bool begin, perf_trace_stamp at)
{
    if (!exit_button || obj != exit_button || trace_frozen || !monitor_touch_trace_press_active(indev))
        return;
    struct monitor_usage_point *pair;
    if (phase == MONITOR_TOUCH_PHASE_PRESS_SIGNAL)
        pair = press_signal;
    else if (phase == MONITOR_TOUCH_PHASE_PRESS_FOCUS)
        pair = press_focus;
    else
        return;
    monitor_usage_capture(&pair[begin ? 0 : 1], at);
}
#elif PERF_TRACE_EXIT_HANDOFF_USAGE
void monitor_touch_trace_signal_begin(const lv_indev_t *indev, const lv_obj_t *obj, perf_trace_stamp at)
{
    if (exit_button && obj == exit_button && !trace_frozen && monitor_touch_trace_press_active(indev))
        monitor_usage_capture(&exit_touch[0], at);
}
#endif

void monitor_touch_trace_button_phase(const lv_obj_t *obj,
                                      enum monitor_touch_trace_button_phase phase,
                                      bool begin)
{
    if (!obj || !trace_deliver || !trace_frame.down || trace_down_obj != obj ||
        phase >= MONITOR_TOUCH_BUTTON_PHASE_COUNT)
        return;
    if (begin) {
        button_phase_start[phase] = perf_trace_now();
        button_phase_started[phase] = true;
#if PERF_TRACE_EXIT_PHASE_USAGE
        if (phase == MONITOR_TOUCH_BUTTON_OPS_DOWN) {
            ops_usage_start.present = false;
            if (obj == exit_button && !trace_frozen) {
                trace_frame.ops_outer_start = button_phase_start[phase];
                monitor_usage_capture(&ops_usage_start, perf_trace_now());
                trace_frame.ops_start_at = ops_usage_start.at;
                trace_frame.ops_start_ready = ops_usage_start.ready;
                trace_frame.ops_usage_captured = true;
            }
        }
#endif
        return;
    }
    if (!button_phase_started[phase])
        return;
#if PERF_TRACE_EXIT_PHASE_USAGE
    if (phase == MONITOR_TOUCH_BUTTON_OPS_DOWN && ops_usage_start.present) {
        trace_frame.ops_end_at = perf_trace_now();
        trace_frame.ops_cost_return = monitor_usage_cost_end(
            &trace_frame.ops_usage, &ops_usage_start, trace_frame.ops_end_at);
        trace_frame.ops_return_observed = perf_trace_now();
        trace_down.ops_usage = trace_frame.ops_usage;
        ops_usage_start.present = false;
    }
#endif
    perf_trace_stamp phase_end = perf_trace_now();
    monitor_trace_add_duration(&trace_frame.r20_button[phase], button_phase_start[phase], phase_end);
#if PERF_TRACE_EXIT_PHASE_USAGE
    if (phase == MONITOR_TOUCH_BUTTON_OPS_DOWN && trace_frame.ops_usage_captured) {
        trace_frame.ops_outer_end = phase_end;
        trace_down.ops_usage = trace_frame.ops_usage;
    }
#endif
    trace_down.r20_button[phase] = trace_frame.r20_button[phase];
    button_phase_started[phase] = false;
}

void monitor_touch_trace_cancel(const lv_indev_t *indev)
{
    if (indev == indev_touchpad)
        trace_discard_contact();
}

void monitor_touch_trace_freeze(const void *obj)
{
    if (obj && obj == trace_releasing_obj && !trace_frozen) {
#if PERF_TRACE_EXIT_HANDOFF_USAGE
        if (exit_refresh_window && obj == exit_button && exit_touch[0].present)
            monitor_usage_capture(&exit_touch[1], perf_trace_now());
#endif
        frozen_down = trace_down;
        frozen_up = trace_frame;
        trace_frozen = true;
        if (exit_refresh_window)
            monitor_refresh_watch_workers(false);
    }
}

#define TRACE_STAMP_US(stamp) perf_trace_us(0, (stamp).wall_ns)
#define TRACE_DURATION(stamp) TRACE_STAMP_US(stamp), perf_trace_us(0, (stamp).cpu_ns)

/* Serial reporting can overlap a new visit. Keep only copied values here. */
static struct {
    bool frozen, exit_window;
    struct touch_trace_sample down, up;
    struct touch_window window;
    struct control_timing control;
    int ready;
    int64_t flip_us;
    perf_trace_stamp start, end;
#if PERF_TRACE_PRESS_USAGE
    struct monitor_usage_point signal[2], focus[2];
#elif PERF_TRACE_EXIT_HANDOFF_USAGE
    struct monitor_usage_point touch[2];
#endif
} touch_report;

long long monitor_touch_snapshot(void)
{
    touch_report.frozen = trace_frozen;
    if (!trace_frozen)
        return -1;
    trace_frozen = false;
    touch_report.down = frozen_down;
    touch_report.up = frozen_up;
    touch_report.window = window;
    touch_report.exit_window = exit_refresh_window;
    if (exit_refresh_window) {
        touch_report.control = first_control;
        touch_report.ready = prewarm_ready;
        touch_report.flip_us = prewarm_flip_us;
        touch_report.start = prewarm_start;
        touch_report.end = prewarm_end;
#if PERF_TRACE_PRESS_USAGE
        memcpy(touch_report.signal, press_signal, sizeof(press_signal));
        memcpy(touch_report.focus, press_focus, sizeof(press_focus));
#elif PERF_TRACE_EXIT_HANDOFF_USAGE
        memcpy(touch_report.touch, exit_touch, sizeof(exit_touch));
#endif
        if (window.state == WINDOW_ENDED)
            monitor_refresh_snapshot();
    }
    return frozen_up.clock == CLOCK_MONOTONIC ? frozen_up.event_us : -1;
}

static void trace_report_edge(const struct touch_trace_sample *sample, perf_trace_stamp callback)
{
    static const char *const sources[] = {"abs48", "btn_touch", "btn_mouse"};
    bool monotonic = sample->clock == CLOCK_MONOTONIC;
    int64_t event_ns = monotonic && sample->event_us >= 0 && sample->event_us <= INT64_MAX / 1000
                       ? sample->event_us * 1000 : -1;
    long long to_callback_wall = -1, to_callback_cpu = -1;
    if (!sample->down) {
        to_callback_wall = perf_trace_us(sample->lvgl.wall_ns, callback.wall_ns);
        to_callback_cpu = perf_trace_us(sample->lvgl.cpu_ns, callback.cpu_ns);
    }
    printf("[PERF_R9] touch edge=%s source=%s clock=%s event_us=%lld callback_us=%lld"
           " read_start_us=%lld edge_read_us=%lld read_end_us=%lld delivery_us=%lld lvgl_us=%lld"
           " kernel_to_read_us=%lld kernel_to_callback_us=%lld parts=%u poll_rc=%d poll_revents=%u poll_again=%d"
           " (wall_us/thread_cpu_us) read=%lld/%lld apply_state=%lld/%lld"
           " type_log=%lld/%lld touch_log=%lld/%lld diag_log=%lld/%lld"
           " poll=%lld/%lld return=%lld/%lld return_to_lvgl=%lld/%lld lvgl=%lld/%lld to_callback=%lld/%lld\n",
           sample->down ? "down" : "up", sources[sample->source], monotonic ? "monotonic" : "realtime",
           (long long)sample->event_us, TRACE_STAMP_US(callback), TRACE_STAMP_US(sample->read_start),
           TRACE_STAMP_US(sample->edge_read), TRACE_STAMP_US(sample->read_end), TRACE_STAMP_US(sample->delivery),
           TRACE_STAMP_US(sample->lvgl), perf_trace_us(event_ns, sample->edge_read.wall_ns),
           perf_trace_us(event_ns, callback.wall_ns), sample->parts, sample->poll_rc,
           (unsigned)(unsigned short)sample->poll_revents, (int)sample->poll_again, TRACE_DURATION(sample->read),
           MONITOR_TRACE_PAIR(sample->read_end, sample->state_applied), TRACE_DURATION(sample->type_log),
           TRACE_DURATION(sample->touch_log), TRACE_DURATION(sample->diag_log),
           TRACE_DURATION(sample->poll), TRACE_DURATION(sample->read_return),
           MONITOR_TRACE_PAIR(sample->returned, sample->delivery), MONITOR_TRACE_PAIR(sample->delivery, sample->lvgl),
           to_callback_wall, to_callback_cpu);
    printf("[PERF_R19] phases callback_us=%lld edge=%s (wall_us/thread_cpu_us) frame_read=%lld/%lld state_apply=%lld/%lld"
           " point_map=%lld/%lld input_dispatch=%lld/%lld press_callback=%lld/%lld\n",
           TRACE_STAMP_US(callback), sample->down ? "down" : "up",
           TRACE_DURATION(sample->frame_read), TRACE_DURATION(sample->state_apply),
           TRACE_DURATION(sample->point_map), TRACE_DURATION(sample->input_dispatch),
           TRACE_DURATION(sample->press_callback));
    if (sample->down) {
        printf("[PERF_R20] LVGL press path (wall_us/thread_cpu_us; press_proc contains nested phases):"
               " search_to_signal=%lld/%lld signal_cb=%lld/%lld press_proc=%lld/%lld focus=%lld/%lld"
               " pressing_events=%lld/%lld press_return_to_next_read=%lld/%lld\n",
               TRACE_DURATION(sample->r20_lvgl[MONITOR_TOUCH_PHASE_PRESS_SEARCH]),
               TRACE_DURATION(sample->r20_lvgl[MONITOR_TOUCH_PHASE_PRESS_SIGNAL]),
               TRACE_DURATION(sample->r20_lvgl[MONITOR_TOUCH_PHASE_PRESS_PROC]),
               TRACE_DURATION(sample->r20_lvgl[MONITOR_TOUCH_PHASE_PRESS_FOCUS]),
               TRACE_DURATION(sample->r20_lvgl[MONITOR_TOUCH_PHASE_PRESSING_EVENTS]),
               TRACE_DURATION(sample->r20_lvgl[MONITOR_TOUCH_PHASE_POST_PRESS_READ]));
        printf("[PERF_R20] LV_EVENT_PRESSED handler (wall_us/thread_cpu_us): total=%lld/%lld tone=%lld/%lld"
               " ops_down=%lld/%lld standby_timer=%lld/%lld\n",
               TRACE_DURATION(sample->r20_button[MONITOR_TOUCH_BUTTON_HANDLER]),
               TRACE_DURATION(sample->r20_button[MONITOR_TOUCH_BUTTON_TONE]),
               TRACE_DURATION(sample->r20_button[MONITOR_TOUCH_BUTTON_OPS_DOWN]),
               TRACE_DURATION(sample->r20_button[MONITOR_TOUCH_BUTTON_STANDBY_TIMER]));
#if PERF_TRACE_EXIT_PHASE_USAGE
        if (sample->ops_usage_captured) printf("[PERF_R32] ops_down callback_us=%lld wrapper_start_us=%lld start_at_us=%lld start_ready_us=%lld"
               " end_at_us=%lld cost_return_us=%lld return_observed_us=%lld wrapper_end_us=%lld"
               " (wall_us/thread_cpu_us) wrapper_to_start=%lld/%lld start_probe=%lld/%lld"
               " end_capture_and_account=%lld/%lld return_gap=%lld/%lld post_cost=%lld/%lld\n",
               TRACE_STAMP_US(callback), TRACE_STAMP_US(sample->ops_outer_start),
               TRACE_STAMP_US(sample->ops_start_at), TRACE_STAMP_US(sample->ops_start_ready),
               TRACE_STAMP_US(sample->ops_end_at), TRACE_STAMP_US(sample->ops_cost_return),
               TRACE_STAMP_US(sample->ops_return_observed), TRACE_STAMP_US(sample->ops_outer_end),
               MONITOR_TRACE_PAIR(sample->ops_outer_start, sample->ops_start_at),
               MONITOR_TRACE_PAIR(sample->ops_start_at, sample->ops_start_ready),
               MONITOR_TRACE_PAIR(sample->ops_end_at, sample->ops_cost_return),
               MONITOR_TRACE_PAIR(sample->ops_cost_return, sample->ops_return_observed),
               MONITOR_TRACE_PAIR(sample->ops_cost_return, sample->ops_outer_end));
        monitor_usage_cost_report(TRACE_STAMP_US(callback), "ops_down", &sample->ops_usage);
#endif
    }
}

static void window_report(perf_trace_stamp callback)
{
    static const char *const names[SPAN_KIND_COUNT] = {
        "press", "input", "read", "move", "steady", "empty", "partial", "task", "gap"
    };
    const struct touch_window *w = &touch_report.window;
    const unsigned kept = w->spans <= FIRST_SPANS ? (unsigned)w->spans : FIRST_SPANS + 1;
    const long long callback_us = TRACE_STAMP_US(callback);
    printf("[PERF_R10] window callback_us=%lld start_us=%lld press_return_us=%lld end_us=%lld"
           " (wall_us/thread_cpu_us) total=%lld/%lld press=%lld/%lld input=%lld/%lld read=%lld/%lld"
           " move=%lld/%lld steady=%lld/%lld empty=%lld/%lld partial=%lld/%lld task=%lld/%lld gap=%lld/%lld"
           " spans=%llu omitted=%llu move_n=%llu steady_n=%llu empty_n=%llu partial_n=%llu task_n=%llu\n",
           callback_us, TRACE_STAMP_US(touch_report.down.lvgl), TRACE_STAMP_US(w->press_return),
           TRACE_STAMP_US(touch_report.up.edge_read), MONITOR_TRACE_PAIR(touch_report.down.lvgl, touch_report.up.edge_read),
           TRACE_DURATION(w->total[SPAN_PRESS]), TRACE_DURATION(w->total[SPAN_INPUT]),
           TRACE_DURATION(w->total[SPAN_READ]), TRACE_DURATION(w->total[SPAN_MOVE]),
           TRACE_DURATION(w->total[SPAN_STEADY]), TRACE_DURATION(w->total[SPAN_EMPTY]),
           TRACE_DURATION(w->total[SPAN_PARTIAL]), TRACE_DURATION(w->total[SPAN_TASK]),
           TRACE_DURATION(w->total[SPAN_GAP]), w->spans, w->spans - kept,
           w->count[SPAN_MOVE], w->count[SPAN_STEADY], w->count[SPAN_EMPTY],
           w->count[SPAN_PARTIAL], w->count[SPAN_TASK]);
    for (unsigned i = 0; i < kept; ++i) {
        const struct touch_span *span = &w->detail[i];
        printf("[PERF_R10] span callback_us=%lld index=%llu kind=%s start_us=%lld end_us=%lld"
               " elapsed=%lld/%lld pc=0x%lx x=%d y=%d\n",
               callback_us, span->index, names[span->kind], TRACE_STAMP_US(span->begin), TRACE_STAMP_US(span->end),
               MONITOR_TRACE_PAIR(span->begin, span->end), (unsigned long)span->pc, span->point.x, span->point.y);
    }
}

static long long control_delay_us(int64_t event, int64_t dispatch)
{
    return touch_report.control.clock == CLOCK_MONOTONIC && event >= 0 && dispatch >= event
        ? (long long)(dispatch - event) : -1;
}

static void report_prewarm(perf_trace_stamp callback)
{
    long long cb = perf_trace_us(0, callback.wall_ns);
    printf("[PERF_R14] exit_prewarm callback_us=%lld ready=%d monitor_flip_us=%lld start_us=%lld end_us=%lld"
           " (wall_us/thread_cpu_us) warm=%lld/%lld\n", cb, touch_report.ready, (long long)touch_report.flip_us,
           TRACE_STAMP_US(touch_report.start), TRACE_STAMP_US(touch_report.end), MONITOR_TRACE_PAIR(touch_report.start, touch_report.end));
    if (touch_report.control.captured)
        printf("[PERF_R14] first_control callback_us=%lld id=%d clock=%s down_event_us=%lld up_event_us=%lld"
               " down_dispatch_us=%lld up_dispatch_us=%lld down_delay_us=%lld up_delay_us=%lld\n",
               cb, touch_report.control.id, touch_report.control.clock == CLOCK_MONOTONIC ? "monotonic" : "realtime",
               (long long)touch_report.control.down_event, (long long)touch_report.control.up_event,
               (long long)touch_report.control.down_dispatch, (long long)touch_report.control.up_dispatch,
               control_delay_us(touch_report.control.down_event, touch_report.control.down_dispatch),
               control_delay_us(touch_report.control.up_event, touch_report.control.up_dispatch));
}

#if PERF_TRACE_EXIT_MEMORY
int64_t monitor_touch_frozen_down_us(void)
{
    return trace_frozen && exit_refresh_window && frozen_down.clock == CLOCK_MONOTONIC
           ? frozen_down.event_us : -1;
}
#endif

void monitor_touch_trace_report(perf_trace_stamp callback)
{
    if (!touch_report.frozen)
        return;
    int saved_errno = errno;
    trace_report_edge(&touch_report.down, callback);
    trace_report_edge(&touch_report.up, callback);
#if PERF_TRACE_EXIT_USAGE
    if (touch_report.exit_window) {
        monitor_usage_report(TRACE_STAMP_US(callback), "ui", "signal_cb", &touch_report.signal[0], &touch_report.signal[1]);
        monitor_usage_report(TRACE_STAMP_US(callback), "ui", "signal_to_focus", &touch_report.signal[1], &touch_report.focus[0]);
        monitor_usage_report(TRACE_STAMP_US(callback), "ui", "focus", &touch_report.focus[0], &touch_report.focus[1]);
    }
#elif PERF_TRACE_EXIT_PHASE_USAGE && !PERF_TRACE_EXIT_HANDOFF_USAGE
    if (touch_report.exit_window) {
        monitor_exit_usage_pair_report(TRACE_STAMP_US(callback), "signal_cb",
            &touch_report.signal[0], &touch_report.signal[1]);
        monitor_exit_usage_pair_report(TRACE_STAMP_US(callback), "signal_to_focus",
            &touch_report.signal[1], &touch_report.focus[0]);
        monitor_exit_usage_pair_report(TRACE_STAMP_US(callback), "focus",
            &touch_report.focus[0], &touch_report.focus[1]);
    }
#elif PERF_TRACE_EXIT_HANDOFF_USAGE
    if (touch_report.exit_window)
        monitor_usage_report(TRACE_STAMP_US(callback), "ui", "press_to_freeze", &touch_report.touch[0], &touch_report.touch[1]);
#endif
    if (touch_report.window.state == WINDOW_ENDED) {
        window_report(callback);
        if (touch_report.exit_window) {
            const struct touch_recheck_trace *check = &touch_report.window.recheck;
            printf("[PERF_R18] recheck callback_us=%lld press_report=%u attempted=%d hit=%d"
                   " poll_rc=%d poll_revents=%u start_us=%lld end_us=%lld up_same_task=%d\n",
                   TRACE_STAMP_US(callback), touch_report.down.report, (int)check->attempted, (int)check->hit,
                   check->rc, (unsigned)(unsigned short)check->revents, TRACE_STAMP_US(check->start),
                   TRACE_STAMP_US(check->end), (int)check->same_task);
            monitor_refresh_trace_report(callback);
            report_prewarm(callback);
        }
    }
    errno = saved_errno;
}
#endif



void lv_port_indev_init(void)
{
    /* Here you will find example implementation of input devices supported by LittelvGL:
     *  - Touchpad
     *  - Mouse (with cursor support)
     *  - Keypad (supports GUI usage only with key)
     *  - Encoder (supports GUI usage only with: left, right, push)
     *  - Button (external buttons to press points on the screen)
     *
     *  The `..._read()` function are only examples.
     *  You should shape them according to your hardware
     */

    lv_indev_drv_t indev_drv;

    /*------------------
     * Touchpad
     * -----------------*/

    /*Initialize your touchpad if you have*/
    touchpad_init();

    /*Register a touchpad input device*/
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = touchpad_read;
    indev_touchpad = lv_indev_drv_register(&indev_drv);

#if 0
    /*------------------
     * Mouse
     * -----------------*/

    /*Initialize your touchpad if you have*/
    mouse_init();

    /*Register a mouse input device*/
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_POINTER;
    indev_drv.read_cb = mouse_read;
    indev_mouse = lv_indev_drv_register(&indev_drv);

    /*Set cursor. For simplicity set a HOME symbol now.*/
    lv_obj_t * mouse_cursor = lv_img_create(lv_disp_get_scr_act(NULL), NULL);
    lv_img_set_src(mouse_cursor, LV_SYMBOL_HOME);
    lv_indev_set_cursor(indev_mouse, mouse_cursor);

    /*------------------
     * Keypad
     * -----------------*/

    /*Initialize your keypad or keyboard if you have*/
    keypad_init();

    /*Register a keypad input device*/
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_KEYPAD;
    indev_drv.read_cb = keypad_read;
    indev_keypad = lv_indev_drv_register(&indev_drv);

    /* Later you should create group(s) with `lv_group_t * group = lv_group_create()`,
     * add objects to the group with `lv_group_add_obj(group, obj)`
     * and assign this input device to group to navigate in it:
     * `lv_indev_set_group(indev_keypad, group);` */

    /*------------------
     * Encoder
     * -----------------*/

    /*Initialize your encoder if you have*/
    encoder_init();

    /*Register a encoder input device*/
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_ENCODER;
    indev_drv.read_cb = encoder_read;
    indev_encoder = lv_indev_drv_register(&indev_drv);

    /* Later you should create group(s) with `lv_group_t * group = lv_group_create()`,
     * add objects to the group with `lv_group_add_obj(group, obj)`
     * and assign this input device to group to navigate in it:
     * `lv_indev_set_group(indev_encoder, group);` */

    /*------------------
     * Button
     * -----------------*/

    /*Initialize your button if you have*/
    button_init();

    /*Register a button input device*/
    lv_indev_drv_init(&indev_drv);
    indev_drv.type = LV_INDEV_TYPE_BUTTON;
    indev_drv.read_cb = button_read;
    indev_button = lv_indev_drv_register(&indev_drv);

    /*Assign buttons to points on the screen*/
    static const lv_point_t btn_points[2] = {
            {10, 10},   /*Button 0 -> x:10; y:10*/
            {40, 100},  /*Button 1 -> x:40; y:100*/
    };
    lv_indev_set_button_points(indev_button, btn_points);
#endif
}

/**********************
 *   STATIC FUNCTIONS
 **********************/

/*------------------
 * Touchpad
 * -----------------*/
#define EVDEV_NAME  "/dev/input/event0"

/* Unchanged MT axes are omitted by evdev, including across contacts on
 * different slots. Seed the cache on open and rebuild it after an overrun. */
static bool read_slot_positions(void)
{
    struct input_absinfo slot;
    int x[1 + TOUCH_SLOTS] = {ABS_MT_POSITION_X};
    int y[1 + TOUCH_SLOTS] = {ABS_MT_POSITION_Y};
    if (ioctl(evdev_fd, EVIOCGABS(ABS_MT_SLOT), &slot) < 0 ||
        slot.maximum >= TOUCH_SLOTS || slot.value < 0 || slot.value > slot.maximum)
        return false;
    evdev_slot = slot.value;
    if (ioctl(evdev_fd, EVIOCGMTSLOTS(sizeof(x)), x) < 0 ||
        ioctl(evdev_fd, EVIOCGMTSLOTS(sizeof(y)), y) < 0)
        return false;
    for (int i = 0; i <= slot.maximum; ++i) {
        slot_point[i].x = x[i + 1];
        slot_point[i].y = y[i + 1];
    }
    return true;
}

/*Initialize your touchpad*/
static void touchpad_init(void)
{
    /*Your code comes here*/
    evdev_fd = open(EVDEV_NAME, O_RDWR | O_NOCTTY | O_NDELAY);
    if(evdev_fd == -1) {
        perror("unable open evdev interface:");
        return;
    }

    fcntl(evdev_fd, F_SETFL, O_ASYNC | O_NONBLOCK);

    int clock_id = CLOCK_MONOTONIC;
    if (ioctl(evdev_fd, EVIOCSCLOCKID, &clock_id) == 0)
        evdev_clock = CLOCK_MONOTONIC;
    read_slot_positions();
    pointer_slot = evdev_slot;
}

static ssize_t read_event(struct input_event *event)
{
    ssize_t bytes;
    do {
        bytes = read(evdev_fd, event, sizeof(*event));
    } while (bytes < 0 && errno == EINTR);
    return bytes;
}

static bool read_keypad(lv_indev_data_t *data)
{
    struct input_event ev;
    while (read_event(&ev) == sizeof(ev)) {
        if (ev.type != EV_KEY)
            continue;
        if (ev.code == BTN_MOUSE || ev.code == BTN_TOUCH) {
            if (ev.value == 0 || ev.value == 1)
                keypad_state = ev.value ? LV_INDEV_STATE_PR : LV_INDEV_STATE_REL;
            continue;
        }
        keypad_state = ev.value ? LV_INDEV_STATE_PR : LV_INDEV_STATE_REL;
        switch (ev.code) {
        case KEY_BACKSPACE: evdev_key_val = LV_KEY_BACKSPACE; break;
        case KEY_ENTER:     evdev_key_val = LV_KEY_ENTER; break;
        case KEY_UP:        evdev_key_val = LV_KEY_UP; break;
        case KEY_LEFT:      evdev_key_val = LV_KEY_PREV; break;
        case KEY_RIGHT:     evdev_key_val = LV_KEY_NEXT; break;
        case KEY_DOWN:      evdev_key_val = LV_KEY_DOWN; break;
        default:            evdev_key_val = 0; break;
        }
        break;
    }
    data->key = evdev_key_val;
    data->state = keypad_state;
    return false;
}

static void touch_button(const struct input_event *ev)
{
#if PERF_TRACE_VERBOSE
    const bool down = ev->value != 0;
    if (down != (pending.state == LV_INDEV_STATE_PR) && touch_sync == TOUCH_SYNCED &&
        monitor_exit_trace_recording())
        trace_edge(ev, down);
#endif
    if (ev->value == 0) {
        pending.state = LV_INDEV_STATE_REL;
        if (touch_sync == TOUCH_WAIT_UP)
            touch_sync = TOUCH_SYNCED;
    } else {
        if (pending.state == LV_INDEV_STATE_REL)
            pending.down_us = (int64_t)ev->time.tv_sec * 1000000 + ev->time.tv_usec;
        pending.state = LV_INDEV_STATE_PR;
    }
}

static void collect_pointer_event(const struct input_event *ev)
{
    if (ev->type == EV_ABS) {
        if (ev->code == ABS_MT_SLOT) {
            evdev_slot = ev->value;
            return;
        }
        if (ev->code >= ABS_MT_TOUCH_MAJOR && (evdev_slot < 0 || evdev_slot >= TOUCH_SLOTS))
            return;
        switch (ev->code) {
        case ABS_X:
            pending.x = ev->value;
            break;
        case ABS_Y:
            pending.y = ev->value;
            break;
        case ABS_MT_POSITION_X:
            slot_point[evdev_slot].x = ev->value;
            if (evdev_slot == pointer_slot)
                pending.x = ev->value;
            break;
        case ABS_MT_POSITION_Y:
            slot_point[evdev_slot].y = ev->value;
            if (evdev_slot == pointer_slot)
                pending.y = ev->value;
            break;
        case ABS_MT_TOUCH_MAJOR:
            if (ev->value && pending.state == LV_INDEV_STATE_REL) {
                pointer_slot = evdev_slot;
                pending.x = slot_point[evdev_slot].x;
                pending.y = slot_point[evdev_slot].y;
            }
            if (evdev_slot == pointer_slot)
                touch_button(ev);
#if PERF_TRACE_VERBOSE
            bool measure_type_log = PERF_TRACE_TYPE_LOG && trace_frame_status == TRACE_EDGE;
            perf_trace_stamp type_start;
            if (measure_type_log)
                type_start = perf_trace_now();
#endif
#if PERF_TRACE_TYPE_LOG
            printf("type:%d,code:%d,value:%d \n", ev->type, ev->code, ev->value);
#endif
#if PERF_TRACE_VERBOSE
            if (measure_type_log)
                monitor_trace_add_duration(&trace_frame.type_log, type_start, perf_trace_now());
            ++pending_abs48;
#endif
            break;
        }
    } else if (ev->type == EV_REL) {
        if (ev->code == REL_X)
            pending.x += ev->value;
        else if (ev->code == REL_Y)
            pending.y += ev->value;
    } else if (ev->type == EV_KEY && (ev->code == BTN_MOUSE || ev->code == BTN_TOUCH)
               && (ev->value == 0 || ev->value == 1)) {
        touch_button(ev);
    }
}

#define WORD_BITS (sizeof(unsigned long) * CHAR_BIT)
static bool has_bit(const unsigned long *bits, unsigned code)
{
    return (bits[code / WORD_BITS] & (1UL << (code % WORD_BITS))) != 0;
}

static void recover_touch_state(void)
{
    pending = current;
    pending.state = LV_INDEV_STATE_REL;
    touch_sync = TOUCH_WAIT_UP;
    unsigned long axes[(ABS_CNT + WORD_BITS - 1) / WORD_BITS] = {0};
    if (ioctl(evdev_fd, EVIOCGBIT(EV_ABS, sizeof(axes)), axes) < 0)
        return;
    if (has_bit(axes, ABS_MT_TOUCH_MAJOR)) {
        /* GSL retains a positive tracking ID on release; pressure is authoritative.
         * Type-A pressure has no kernel slot snapshot: wait for the next clean up. */
        int pressure[1 + TOUCH_SLOTS] = {ABS_MT_TOUCH_MAJOR};
        if (!has_bit(axes, ABS_MT_SLOT) || !read_slot_positions() ||
            ioctl(evdev_fd, EVIOCGMTSLOTS(sizeof(pressure)), pressure) < 0)
            return;
        for (int i = 0; i < TOUCH_SLOTS; ++i) {
            if (pressure[i + 1] > 0) {
                pointer_slot = i;
                pending.state = LV_INDEV_STATE_PR;
                return;
            }
        }
    } else {
        unsigned long keys[(KEY_CNT + WORD_BITS - 1) / WORD_BITS] = {0};
        if (ioctl(evdev_fd, EVIOCGBIT(EV_KEY, sizeof(keys)), keys) < 0 ||
            !(has_bit(keys, BTN_TOUCH) || has_bit(keys, BTN_MOUSE)) ||
            ioctl(evdev_fd, EVIOCGKEY(sizeof(keys)), keys) < 0)
            return;
        struct input_absinfo pos;
        if (has_bit(axes, ABS_X) && ioctl(evdev_fd, EVIOCGABS(ABS_X), &pos) == 0)
            pending.x = pos.value;
        if (has_bit(axes, ABS_Y) && ioctl(evdev_fd, EVIOCGABS(ABS_Y), &pos) == 0)
            pending.y = pos.value;
        if (has_bit(keys, BTN_TOUCH) || has_bit(keys, BTN_MOUSE)) {
            pending.state = LV_INDEV_STATE_PR;
            return;
        }
    }
    touch_sync = TOUCH_SYNCED;
}

static bool read_touch_frame(bool *empty)
{
    struct input_event ev;
    ssize_t bytes;
#if PERF_TRACE_VERBOSE
    bool advanced = false;
#endif
    while ((bytes = read_event(&ev)) == sizeof(ev)) {
#if PERF_TRACE_VERBOSE
        advanced = true;
#endif
        if (ev.type == EV_SYN && ev.code == SYN_DROPPED) {
            /* Discard through SYN_REPORT, then query the state of the device. */
            pending = current;
            contact_page_us = -1;
            touch_sync = TOUCH_SKIP_REPORT;
#if PERF_TRACE_VERBOSE
            pending_abs48 = 0;
            trace_discard_contact();
#endif
        } else if (ev.type == EV_SYN && ev.code == SYN_REPORT) {
            if (touch_sync == TOUCH_SKIP_REPORT)
                recover_touch_state();
            partial_frame = false;
#if PERF_TRACE_VERBOSE
            trace_read_segment();
#endif
            return true;
        } else if (touch_sync != TOUCH_SKIP_REPORT) {
            collect_pointer_event(&ev);
        }
        partial_frame = true;
    }
    *empty = bytes < 0 && (errno == EAGAIN || errno == EWOULDBLOCK);
    if (!*empty) {
        contact_page_us = -1;
        pending = current;
        touch_sync = TOUCH_WAIT_UP;
        partial_frame = false;
#if PERF_TRACE_VERBOSE
        pending_abs48 = 0;
        trace_discard_contact();
#endif
    }
#if PERF_TRACE_VERBOSE
    else if (advanced) {
        trace_read_segment();
    }
#endif
    return false;
}

static void cancel_touch(void)
{
    /* LVGL clears act_obj on deletion. wait_release alone would leave a
     * surviving button visually pressed and skip its normal PRESS_LOST event. */
    lv_obj_t *obj = indev_touchpad->proc.types.pointer.act_obj;
    if (obj && lv_signal_send(obj, LV_SIGNAL_PRESS_LOST, indev_touchpad) == LV_RES_OK &&
        indev_touchpad->proc.types.pointer.act_obj == obj)
        lv_event_send(obj, LV_EVENT_PRESS_LOST, NULL);
    lv_indev_wait_release(indev_touchpad);
}

static void touchpad_point(lv_indev_drv_t *drv, lv_point_t *point)
{
#if EVDEV_SWAP_AXES
    int x = current.y, y = current.x;
#else
    int x = current.x, y = current.y;
#endif
    int width = lv_disp_get_hor_res(drv->disp);
    int height = lv_disp_get_ver_res(drv->disp);
#if EVDEV_CALIBRATE
    x = _lv_map(x, EVDEV_HOR_MIN, EVDEV_HOR_MAX, 0, width);
    y = _lv_map(y, EVDEV_VER_MIN, EVDEV_VER_MAX, 0, height);
#endif
    point->x = LV_MATH_MAX(0, LV_MATH_MIN(x, width - 1));
    point->y = LV_MATH_MAX(0, LV_MATH_MIN(y, height - 1));
}

bool lv_port_touch_recheck(const lv_indev_t *indev)
{
    if (indev != indev_touchpad || !recheck_report || recheck_report >= REPORTS_PER_TASK)
        return false;

    struct pollfd fd = {.fd = evdev_fd, .events = POLLIN};
    int saved_errno = errno;
#if PERF_TRACE_VERBOSE
    perf_trace_stamp start = perf_trace_now();
#endif
    int rc = poll(&fd, 1, 0);
    errno = saved_errno;
    bool ready = rc == 1 && (fd.revents & POLLIN) && !(fd.revents & (POLLERR | POLLHUP | POLLNVAL));
    if (ready)
        reports = recheck_report;  /* Resume with the original budget, including the press. */
#if PERF_TRACE_VERBOSE
    if (exit_refresh_window && window.state == WINDOW_OPEN) {
        window.recheck.start = start;
        window.recheck.end = perf_trace_now();
        window.recheck.attempted = true;
        window.recheck.hit = ready;
        window.recheck.rc = rc;
        window.recheck.revents = fd.revents;
    }
#endif
    return ready;
}

/* Return one complete evdev report per LVGL sample. The remaining reports
 * stay on the fd, including while LVGL runs a button's release callback. */
static bool touchpad_read(lv_indev_drv_t *drv, lv_indev_data_t *data)
{
    if (drv->type == LV_INDEV_TYPE_KEYPAD)
        return read_keypad(data);
    if (drv->type != LV_INDEV_TYPE_POINTER)
        return false;

#if PERF_TRACE_VERBOSE
#if PERF_TRACE_TOUCH_LOG
    const int64_t last_poll_ns = touch_poll_start.wall_ns;
#endif
    touch_poll_start = perf_trace_now();
    if (window.press_return.wall_ns >= 0 && !trace_frame.r20_post_press_read_captured &&
        monitor_touch_trace_press_active(indev_touchpad)) {
        monitor_touch_trace_phase_record(indev_touchpad, MONITOR_TOUCH_PHASE_POST_PRESS_READ,
                                         window.press_return, touch_poll_start);
        trace_frame.r20_post_press_read_captured = true;
        trace_down.r20_post_press_read_captured = true;
    }
    if (window.state == WINDOW_OPEN) {
        if (!reports)
            window.recheck.same_task = false;
        window_next(SPAN_READ, 0, no_point, touch_poll_start);
    }
    trace_deliver = false;
#endif
    int64_t before_read = evdev_clock == CLOCK_REALTIME ? disp_layout_first_flip_us(evdev_clock) : -1;
    bool empty = false;
#if PERF_TRACE_VERBOSE
    perf_trace_stamp frame_read_start = perf_trace_now();
#endif
    bool complete = read_touch_frame(&empty);
#if PERF_TRACE_VERBOSE
    if (trace_frame_status == TRACE_EDGE)
        monitor_trace_add_duration(&trace_frame.frame_read, frame_read_start, perf_trace_now());
#endif
    int64_t page_us = disp_layout_first_flip_us(evdev_clock);
#if PERF_TRACE_VERBOSE
    perf_trace_stamp state_apply_start = perf_trace_now();
#endif
    static int64_t drained_realtime_page = -1;
    if (complete) {
        if (pending.state == LV_INDEV_STATE_PR && current.state == LV_INDEV_STATE_REL) {
            /* A press belongs to the page visible when it started, even if its
             * motion and release reach the UI after a navigation. */
            bool fresh = pending.down_us >= page_us ||
                         (evdev_clock == CLOCK_REALTIME && drained_realtime_page == page_us);
            contact_page_us = fresh && touch_sync == TOUCH_SYNCED ? page_us : -1;
        }
        current = pending;
    }
    bool own_contact = page_us >= 0 && contact_page_us == page_us;
    if (!own_contact && delivered_press)
        cancel_touch();
    data->state = own_contact ? current.state : LV_INDEV_STATE_REL;
    bool new_press = complete && !delivered_press && data->state == LV_INDEV_STATE_PR;
#if PERF_TRACE_VERBOSE
    if (delivered_press != (data->state == LV_INDEV_STATE_PR)) {
        trace_deliver = complete && own_contact && trace_frame_status == TRACE_EDGE &&
                        trace_frame.down == (data->state == LV_INDEV_STATE_PR);
        if (trace_deliver && !trace_frozen && exit_button && prewarm_flip_us < 0 && evdev_clock == CLOCK_MONOTONIC && page_us > 0)
            prewarm_flip_us = page_us;
        if (data->state == LV_INDEV_STATE_PR || !trace_deliver)
            trace_down_obj = NULL;
#if PERF_TRACE_PRESS_USAGE
        /* A cancelled or incomplete press must not supply either endpoint
         * of a subsequent exit. Keep the accepted press until first flip. */
        if (trace_deliver && trace_frame.down && !trace_frozen) {
            press_signal[0].present = press_signal[1].present = false;
            press_focus[0].present = press_focus[1].present = false;
        }
#elif PERF_TRACE_EXIT_HANDOFF_USAGE
        if (trace_deliver && trace_frame.down && !trace_frozen)
            exit_touch[0].present = exit_touch[1].present = false;
#endif
    }
    if (complete)
        trace_frame_status = TRACE_NO_EDGE;
#endif
    delivered_press = data->state == LV_INDEV_STATE_PR;
#if PERF_TRACE_VERBOSE
    if (trace_deliver)
        monitor_trace_add_duration(&trace_frame.state_apply, state_apply_start, perf_trace_now());
    perf_trace_stamp point_map_start = perf_trace_now();
#endif
    touchpad_point(drv, &data->point);
#if PERF_TRACE_VERBOSE
    if (trace_deliver)
        monitor_trace_add_duration(&trace_frame.point_map, point_map_start, perf_trace_now());
    if (trace_deliver)
        trace_frame.state_applied = perf_trace_now();
#endif

    static int32_t last_x = -1, last_y = -1;
    static int last_state = -1;
#if PERF_TRACE_VERBOSE
    if (window.state == WINDOW_OPEN) {
        if (!complete)
            window.sample_kind = partial_frame ? SPAN_PARTIAL : SPAN_EMPTY;
        else if (data->point.x != last_x || data->point.y != last_y)
            window.sample_kind = SPAN_MOVE;
        else
            window.sample_kind = SPAN_STEADY;
        window.sample_point = data->point;
    }
#endif
    if (data->point.x != last_x || data->point.y != last_y || (int)data->state != last_state) {
#if PERF_TRACE_TOUCH_LOG
#if PERF_TRACE_VERBOSE
        perf_trace_stamp touch_log_start;
        if (trace_deliver)
            touch_log_start = perf_trace_now();
#endif
        printf("[T] st=%d x=%d y=%d\n", (int)data->state, (int)data->point.x, (int)data->point.y);
#if PERF_TRACE_VERBOSE
        if (trace_deliver)
            monitor_trace_add_duration(&trace_frame.touch_log, touch_log_start, perf_trace_now());
#endif
#endif
        last_x = data->point.x;
        last_y = data->point.y;
        last_state = (int)data->state;
    }
#if PERF_TRACE_VERBOSE
    if (complete && pending_abs48) {
#if PERF_TRACE_TOUCH_LOG
        const perf_trace_stamp ready = perf_trace_now();
        printf("[PERF_DIAG] touch read abs48=%u st=%d x=%d y=%d poll_gap_us=%lld read_us=%lld mono_us=%lld\n",
               pending_abs48, (int)data->state, (int)data->point.x, (int)data->point.y,
               perf_trace_us(last_poll_ns, touch_poll_start.wall_ns), perf_trace_us(touch_poll_start.wall_ns, ready.wall_ns),
               perf_trace_us(0, ready.wall_ns));
        if (trace_deliver)
            monitor_trace_add_duration(&trace_frame.diag_log, ready, perf_trace_now());
#endif
        pending_abs48 = 0;
    }
    perf_trace_stamp poll_end = {-1, -1};
#endif
    bool more = false;
    if (complete) {
        struct pollfd fd = {.fd = evdev_fd, .events = POLLIN};
#if PERF_TRACE_VERBOSE
        perf_trace_stamp poll_begin;
        if (trace_deliver)
            poll_begin = perf_trace_now();
#endif
        int rc = poll(&fd, 1, 0);
#if PERF_TRACE_VERBOSE
        if (trace_deliver) {
            poll_end = perf_trace_now();
            monitor_trace_add_duration(&trace_frame.poll, poll_begin, poll_end);
            trace_frame.poll_rc = rc;
            trace_frame.poll_revents = fd.revents;
        }
#endif
        more = rc == 1 && (fd.revents & POLLIN);
        empty = rc == 0;
    }
    /* Legacy evdev uses wall time. Once its queue is empty on this page,
     * a subsequent wall-clock adjustment must not disable new contacts. */
    if (evdev_clock == CLOCK_REALTIME && before_read == page_us && empty && !partial_frame)
        drained_realtime_page = page_us;
    /* LVGL calls back synchronously while we return true. Leave long bursts
     * on the kernel queue for the next read task so rendering gets a turn. */
    unsigned report = reports + 1;
    bool again = more && report < REPORTS_PER_TASK;
    reports = again ? report : 0;
    recheck_report = new_press && empty ? report : 0;
#if PERF_TRACE_VERBOSE
    if (trace_deliver) {
        trace_frame.report = report;
        trace_frame.poll_again = again;
        trace_frame.returned = perf_trace_now();
        monitor_trace_add_duration(&trace_frame.read_return, poll_end, trace_frame.returned);
    }
#endif
    return again;
}
#if 0
/*Return true is the touchpad is pressed*/
static bool touchpad_is_pressed(void)
{
    /*Your code comes here*/

    return false;
}

/*Get the x and y coordinates if the touchpad is pressed*/
static void touchpad_get_xy(lv_coord_t * x, lv_coord_t * y)
{
    /*Your code comes here*/

    (*x) = 0;
    (*y) = 0;
}

/*------------------
 * Mouse
 * -----------------*/

/* Initialize your mouse */
static void mouse_init(void)
{
    /*Your code comes here*/
}

/* Will be called by the library to read the mouse */
static bool mouse_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data)
{
    /*Get the current x and y coordinates*/
    mouse_get_xy(&data->point.x, &data->point.y);

    /*Get whether the mouse button is pressed or released*/
    if(mouse_is_pressed()) {
        data->state = LV_INDEV_STATE_PR;
    } else {
        data->state = LV_INDEV_STATE_REL;
    }

    /*Return `false` because we are not buffering and no more data to read*/
    return false;
}

/*Return true is the mouse button is pressed*/
static bool mouse_is_pressed(void)
{
    /*Your code comes here*/

    return false;
}

/*Get the x and y coordinates if the mouse is pressed*/
static void mouse_get_xy(lv_coord_t * x, lv_coord_t * y)
{
    /*Your code comes here*/

    (*x) = 0;
    (*y) = 0;
}

/*------------------
 * Keypad
 * -----------------*/

/* Initialize your keypad */
static void keypad_init(void)
{
    /*Your code comes here*/
}

/* Will be called by the library to read the mouse */
static bool keypad_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data)
{
    static uint32_t last_key = 0;

    /*Get the current x and y coordinates*/
    mouse_get_xy(&data->point.x, &data->point.y);

    /*Get whether the a key is pressed and save the pressed key*/
    uint32_t act_key = keypad_get_key();
    if(act_key != 0) {
        data->state = LV_INDEV_STATE_PR;

        /*Translate the keys to LVGL control characters according to your key definitions*/
        switch(act_key) {
        case 1:
            act_key = LV_KEY_NEXT;
            break;
        case 2:
            act_key = LV_KEY_PREV;
            break;
        case 3:
            act_key = LV_KEY_LEFT;
            break;
        case 4:
            act_key = LV_KEY_RIGHT;
            break;
        case 5:
            act_key = LV_KEY_ENTER;
            break;
        }

        last_key = act_key;
    } else {
        data->state = LV_INDEV_STATE_REL;
    }

    data->key = last_key;

    /*Return `false` because we are not buffering and no more data to read*/
    return false;
}

/*Get the currently being pressed key.  0 if no key is pressed*/
static uint32_t keypad_get_key(void)
{
    /*Your code comes here*/

    return 0;
}

/*------------------
 * Encoder
 * -----------------*/

/* Initialize your keypad */
static void encoder_init(void)
{
    /*Your code comes here*/
}

/* Will be called by the library to read the encoder */
static bool encoder_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data)
{

    data->enc_diff = encoder_diff;
    data->state = encoder_state;

    /*Return `false` because we are not buffering and no more data to read*/
    return false;
}

/*Call this function in an interrupt to process encoder events (turn, press)*/
static void encoder_handler(void)
{
    /*Your code comes here*/

    encoder_diff += 0;
    encoder_state = LV_INDEV_STATE_REL;
}

/*------------------
 * Button
 * -----------------*/

/* Initialize your buttons */
static void button_init(void)
{
    /*Your code comes here*/
}

/* Will be called by the library to read the button */
static bool button_read(lv_indev_drv_t * indev_drv, lv_indev_data_t * data)
{

    static uint8_t last_btn = 0;

    /*Get the pressed button's ID*/
    int8_t btn_act = button_get_pressed_id();

    if(btn_act >= 0) {
        data->state = LV_INDEV_STATE_PR;
        last_btn = btn_act;
    } else {
        data->state = LV_INDEV_STATE_REL;
    }

    /*Save the last pressed button's ID*/
    data->btn_id = last_btn;

    /*Return `false` because we are not buffering and no more data to read*/
    return false;
}

/*Get ID  (0, 1, 2 ..) of the pressed button*/
static int8_t button_get_pressed_id(void)
{
    uint8_t i;

    /*Check to buttons see which is being pressed (assume there are 2 buttons)*/
    for(i = 0; i < 2; i++) {
        /*Return the pressed button's ID*/
        if(button_is_pressed(i)) {
            return i;
        }
    }

    /*No button pressed*/
    return -1;
}

/*Test if `id` button is pressed or not*/
static bool button_is_pressed(uint8_t id)
{

    /*Your code comes here*/

    return false;
}
#endif

#else /* Enable this file at the top */

/* This dummy typedef exists purely to silence -Wpedantic. */
typedef int keep_pedantic_happy;
#endif
