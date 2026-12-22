/* Board media and the display clock are stubbed. The monitor's real button
 * factory and clock callback are compiled into monitor_prewarm_fixture.inc. */
#define main touch_suite_main
#define disp_layout_first_flip_us replay_input_flip
#include "test_touch_frames.c"
#undef disp_layout_first_flip_us
#undef main
#include "../src/lv_drivers/lv_port_indev.h"

static int64_t flip_mono;
static int64_t now_us(clockid_t clock)
{
    struct timespec t;
    assert(!clock_gettime(clock, &t));
    return (int64_t)t.tv_sec * 1000000 + t.tv_nsec / 1000;
}

int64_t disp_layout_first_flip_us(clockid_t clock)
{
    if (clock == device_clock) return replay_input_flip(clock);
    assert(clock == CLOCK_MONOTONIC && device_clock == CLOCK_REALTIME);
    return flip_mono;
}

enum { MONITOR_ENTER_MANUAL, MONITOR_ENTER_CALL, HEBREW };
static int way, layout_monitor, other_layout;
static int *page;
#define pLAYOUT(name) (&layout_##name)
static int *current_layout_get(void) { return page; }
static int monitor_enter_way_get(void) { return way; }
typedef struct {int x, y, width, high;} Controls_location;
typedef struct {void (*up)(lv_obj_t *);} btn_data;
#define btn_data_create(down, released, arg) {.up = released}
#define BTN_PRESS_COLOR LV_COLOR_RED
static struct {struct {int index;} language;} settings;
#define user_data_get() (&settings)
struct ak_date {int month, day, hour, minute;};
static void ak_get_localdate(struct ak_date *d) { *d = (struct ak_date){1, 2, 3, 4}; }

static void monitor_hand_btn_up(lv_obj_t *obj) { trace_button_cb(obj, LV_EVENT_RELEASED); }
static void button_event(lv_obj_t *obj, lv_event_t event)
{
    if (event == LV_EVENT_RELEASED)
        ((btn_data *)obj->user_data)->up(obj);
    else
        count_button_event(&monitor_events, event);
}
static void btn_touch_event_listen(lv_obj_t *obj) { lv_obj_set_event_cb(obj, button_event); }
static bool glyph(const lv_font_t *font, lv_font_glyph_dsc_t *d, uint32_t c, uint32_t next)
{
    (void)font; (void)c; (void)next;
    *d = (lv_font_glyph_dsc_t){.adv_w = 4};
    return true;
}
#include "monitor_prewarm_fixture.inc"

extern const unsigned char *get_rom_bin_base(void);
static bool fail_decode, no_descriptor_space, inject_record_tap;
static const unsigned char *pressed_png;
static unsigned pressed_decodes, warm_decodes, other_warm_decodes;
static bool clock_running;
static int64_t first_down, first_up;

static void record_tap(void)
{
    first_down = now_us(device_clock);
    send_contact(first_down, 10, 375, 525);
    first_up = now_us(device_clock);
    send_contact(first_up, 0, 375, 525);
}

unsigned __real_lodepng_decode32(unsigned char **, unsigned *, unsigned *, const unsigned char *, size_t);
unsigned __wrap_lodepng_decode32(unsigned char **pixels, unsigned *width, unsigned *height,
                                const unsigned char *stream, size_t size)
{
    if (stream == pressed_png) {
        ++pressed_decodes;
        if (clock_running) ++warm_decodes;
        if (inject_record_tap) {
            inject_record_tap = false;
            record_tap();        /* Arrives after the non-consuming input check. */
            delay_wall_us(5000);
        }
        if (fail_decode) return 83;
    } else if (clock_running) {
        ++other_warm_decodes;
    }
    return __real_lodepng_decode32(pixels, width, height, stream, size);
}

void __real_lv_mem_monitor(lv_mem_monitor_t *);
void __wrap_lv_mem_monitor(lv_mem_monitor_t *m)
{
    __real_lv_mem_monitor(m);
    if (no_descriptor_space) m->free_biggest_size = sizeof(rom_bin_info) - 1;
}

static void tick(void)
{
    clock_running = true;
    lv_task_set_prio(monitor_time_ptask, LV_TASK_PRIO_MID);
    lv_task_ready(monitor_time_ptask);
    lv_task_handler();
    lv_task_set_prio(monitor_time_ptask, LV_TASK_PRIO_OFF);
    clock_running = false;
}

static void enter_monitor(void)
{
    page = &layout_monitor;
    first_flip_us = flip_mono = -1;
    trace_record(way == MONITOR_ENTER_MANUAL);
    start_monitor_clock(lv_label_create(lv_scr_act(), NULL));
    assert(monitor_time_ptask && monitor_time_ptask->prio == LV_TASK_PRIO_MID);
    monitor_hand_up_btn_create((Controls_location){818,483,87,87});
    lv_obj_t *exit = lv_obj_get_child_form_id(lv_scr_act(), 8);
    assert(exit);
    lv_obj_get_coords(exit, &draw_button_area);
}

static void publish_first_flip(void)
{
    /* Render the unpressed button first. No exit press is used for priming. */
    schedule_refresh(&draw_button_area, 1, NULL);
    lv_task_set_prio(lv_disp_get_default()->refr_task, LV_TASK_PRIO_OFF);
    flip_mono = now_us(CLOCK_MONOTONIC);
    first_flip_us = device_clock == CLOCK_MONOTONIC ? flip_mono : now_us(device_clock);
}

static void run_case(const char *name)
{
    const bool enabled = MEIOU_MONITOR_EXIT_PREWARM && LV_IMG_CACHE_DEF_SIZE;
    bool early = !strcmp(name, "early"), reentry = !strcmp(name, "reentry");
    bool other = !strcmp(name, "other"), queued = !strcmp(name, "queued");
    bool overlap = !strcmp(name, "overlap"), evicted = !strcmp(name, "evicted");
    bool failure = !strcmp(name, "decode-failure"), low = !strcmp(name, "low-memory");
    bool unavailable = !strcmp(name, "cache-unavailable");
    bool changed_mode = !strcmp(name, "changed-mode");
    if (!strcmp(name, "realtime")) device_clock = CLOCK_REALTIME;
    setup();
    LV_FONT_SIZE_20->get_glyph_dsc = glyph;
    LV_FONT_SIZE_20->line_height = 8;
    pressed_png = get_rom_bin_base() + ROM_RES_MONITOR_HOLDUP_FOCUS_PNG;
    lv_disp_t *disp = lv_disp_get_default();
    static lv_color_t buffer[button_width * button_height];
    lv_disp_buf_init(disp->driver.buffer, buffer, NULL, button_width * button_height);
    disp->driver.flush_cb = button_flush;
    lv_obj_reset_style_list(lv_scr_act(), LV_OBJ_PART_MAIN);
    lv_obj_set_style_local_bg_opa(lv_scr_act(), LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_TRANSP);
    lv_disp_set_bg_opa(disp, LV_OPA_COVER);
    lv_disp_set_bg_color(disp, lv_color_hex(0x294971));
    for (lv_task_t *t=lv_task_get_next(NULL), *next; t && t->prio != LV_TASK_PRIO_OFF; t=next) {
        next = lv_task_get_next(t);
        lv_task_set_prio(t, LV_TASK_PRIO_OFF);
    }
    capture_exit = true;
    way = other ? MONITOR_ENTER_CALL : MONITOR_ENTER_MANUAL;
    enter_monitor();
    tick();
    assert(pressed_decodes == 0);
    if (reentry) {
        leave_monitor_clock();
        page = &other_layout;
        assert(!monitor_time_ptask);
#if MEIOU_MONITOR_EXIT_PREWARM && LV_IMG_CACHE_DEF_SIZE
        assert(!pending_exit_icon);
#endif
        lv_obj_clean(lv_scr_act());
        trace_record(false);
        enter_monitor();
        tick();
        publish_first_flip();
        tick();
        assert(warm_decodes == (unsigned)enabled);
        leave_monitor_clock();
        page = &other_layout;
        lv_obj_clean(lv_scr_act());
        trace_record(false);
        enter_monitor();         /* The previously warmed cache entry can still be present. */
        tick();
    }
    publish_first_flip();
    lv_obj_t *record = add_button(monitor_button_cb);
    lv_obj_set_id(record, 3);
    lv_obj_set_pos(record, 333, 483);
    if (!strcmp(name, "nonbutton")) {
        lv_obj_t *background_control = lv_obj_create(lv_scr_act(), NULL);
        lv_obj_set_pos(background_control, 100, 100);
        lv_obj_set_size(background_control, 40, 40);
        lv_obj_set_click(background_control, true);
        lv_obj_set_id(background_control, 77);
        send_contact(now_us(device_clock), 10, 120, 120);
        send_contact(now_us(device_clock), 0, 120, 120);
        dispatch();
    }
    if (queued) {
        first_down = now_us(device_clock);
        send_event(first_down, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
        tick();  /* Bytes queued, then a partial report, then a held button. */
        assert(lv_port_touch_pending() && !pressed_decodes);
        dispatch();
        tick();
        assert(lv_port_touch_pending() && !pressed_decodes);
        send_position(first_down, 375, 525);
        send_event(first_down, EV_SYN, SYN_REPORT, 0);
        dispatch();
        tick();
        assert(lv_port_touch_pending() && !pressed_decodes);
        first_up = now_us(device_clock);
        send_contact(first_up, 0, 375, 525);
        dispatch();
        assert(!lv_port_touch_pending());
    }
    if (unavailable) lv_img_cache_set_size(0);
    if (changed_mode) {
        way = MONITOR_ENTER_CALL;
        tick();
        way = MONITOR_ENTER_MANUAL;
    }
    fail_decode = failure;
    no_descriptor_space = low;
    inject_record_tap = overlap && enabled;
    if (!early) { tick(); tick(); }
    assert(warm_decodes == (unsigned)(enabled && !early && !other && !low && !unavailable && !changed_mode));
    assert(other_warm_decodes == 0);
    fail_decode = no_descriptor_space = false;
    if (unavailable) lv_img_cache_set_size(LV_IMG_CACHE_DEF_SIZE);
    if (evicted) lv_img_cache_invalidate_src(&hang_pressed);
    if (!queued && !early) {
        if (!(overlap && enabled)) record_tap();
        dispatch();
    }
    unsigned before_click = pressed_decodes;
    expect_button_events("before first exit click", &monitor_events, !early, !early, !early);
    int64_t down = now_us(device_clock);
    send_contact(down, 10, 860, 525);
    dispatch();
    schedule_refresh(&draw_button_area, 1, NULL);
    uint32_t pixels = button_pixel_hash();
    int64_t up = now_us(device_clock);
    send_contact(up, 0, 860, 525);
    dispatch();
    unsigned taps = early ? 1 : 2;
    expect_button_events("first direct exit", &monitor_events, taps, taps, taps);
    bool miss = !enabled || early || other || evicted || failure || low || unavailable || changed_mode;
    assert(pressed_decodes - before_click == (unsigned)miss);
    leave_monitor_clock();
    lv_obj_clean(lv_scr_act());
    deferred_refresh_report();
    printf("[WARM_TEST] warm_decodes=%u click_decodes=%u pixels=%08" PRIx32
           " flip=%lld first_down=%lld first_up=%lld\n", warm_decodes, pressed_decodes-before_click,
           pixels, (long long)flip_mono, (long long)(early ? down : first_down), (long long)(early ? up : first_up));
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    run_case(argv[1]);
    return 0;
}
