#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <inttypes.h>
#include <linux/input.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <time.h>
#include <unistd.h>

#include "../src/lv_drivers/lv_port_indev.h"
#include "../src/include/api/monitor_exit_trace.h"
#include "../src/layout/resource/rom.h"

typedef struct {
    lv_indev_state_t state;
    int x;
    int y;
} pointer_sample;

static int evdev_pipe[2];
static lv_indev_t *touch;
static int64_t first_flip_us;
static clockid_t device_clock = CLOCK_MONOTONIC;
static bool clock_requested;
static bool has_mt_slots = true;
static bool pressure_only;
static int current_slot = 1;
enum { GSL_SLOTS = 11 }; /* The driver allocates slots 0..10 and uses 1..10. */
static int slot_major[GSL_SLOTS], slot_x[GSL_SLOTS], slot_y[GSL_SLOTS];
static bool btn_touch_down, btn_mouse_down;
static int abs_x, abs_y;
static bool flip_after_empty_read;

static void delay_wall_us(unsigned us)
{
    struct timespec delay = {.tv_sec = us / 1000000, .tv_nsec = (us % 1000000) * 1000};
    while (nanosleep(&delay, &delay) < 0)
        assert(errno == EINTR);
}

#if PERF_TRACE_VERBOSE
static bool trace_recording;
static perf_trace_stamp trace_callback;

bool monitor_exit_trace_recording(void)
{
    return trace_recording;
}

void monitor_frame_trace_render_start(struct _disp_drv_t *drv)
{
    (void)drv;
}

void monitor_refresh_watch_workers(bool enable)
{
    (void)enable;
}

static void delay_trace_call(void)
{
    delay_wall_us(2000);
}

static int trace_vprintf(const char *format, va_list args)
{
    if (trace_recording &&
        (strncmp(format, "type:", sizeof("type:") - 1) == 0 ||
         strncmp(format, "[T]", sizeof("[T]") - 1) == 0 ||
         strncmp(format, "[PERF_DIAG] touch read", sizeof("[PERF_DIAG] touch read") - 1) == 0)) {
        /* Simulate synchronous serial output on these existing call sites. */
        delay_trace_call();
    }
    return vprintf(format, args);
}

int __wrap_printf(const char *format, ...)
{
    va_list args;
    va_start(args, format);
    int result = trace_vprintf(format, args);
    va_end(args);
    return result;
}

int __wrap___printf_chk(int flag, const char *format, ...)
{
    (void)flag;
    va_list args;
    va_start(args, format);
    int result = trace_vprintf(format, args);
    va_end(args);
    return result;
}
#endif

int __real_open(const char *path, int flags, ...);
ssize_t __real_read(int fd, void *buffer, size_t size);
ssize_t __real___read_chk(int fd, void *buffer, size_t size, size_t buffer_size);
static void send_contact(int64_t timestamp_us, int major, int x, int y);

int __wrap_open(const char *path, int flags, ...)
{
    if (strcmp(path, "/dev/input/event0") == 0) {
        return evdev_pipe[0];
    }
    if (flags & O_CREAT) {
        va_list args;
        va_start(args, flags);
        mode_t mode = va_arg(args, mode_t);
        va_end(args);
        return __real_open(path, flags, mode);
    }
    return __real_open(path, flags);
}

int64_t disp_layout_first_flip_us(clockid_t clock_id)
{
    assert(clock_id == device_clock);
#if PERF_TRACE_VERBOSE
    if (trace_recording)
        delay_trace_call();
#endif
    return first_flip_us;
}

static ssize_t after_evdev_read(int fd, ssize_t bytes)
{
    if (fd == evdev_pipe[0] && bytes < 0 && errno == EAGAIN && flip_after_empty_read) {
        /* Preempt this empty read: the old-page tap queues, then standby flips. */
        flip_after_empty_read = false;
        send_contact(1040000, 10, 855, 522);
        send_contact(1060000, 0, 856, 523);
        first_flip_us = 1100000;
        errno = EAGAIN;
    }
    return bytes;
}

ssize_t __wrap_read(int fd, void *buffer, size_t size)
{
    return after_evdev_read(fd, __real_read(fd, buffer, size));
}

/* GCC can emit glibc's fortified read when the sanitizer build is enabled. */
ssize_t __wrap___read_chk(int fd, void *buffer, size_t size, size_t buffer_size)
{
    return after_evdev_read(fd, __real___read_chk(fd, buffer, size, buffer_size));
}

static void set_bitmap_bit(unsigned char *bitmap, size_t size, unsigned code)
{
    if (code / 8 < size)
        bitmap[code / 8] |= 1u << (code % 8);
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    assert(fd == evdev_pipe[0]);
    va_list args;
    va_start(args, request);
    void *arg = va_arg(args, void *);
    va_end(args);
    const size_t size = _IOC_SIZE(request);
    const unsigned nr = _IOC_NR(request);
    if (request == EVIOCSCLOCKID) {
        assert(*(int *)arg == CLOCK_MONOTONIC);
        clock_requested = true;
        if (device_clock == CLOCK_MONOTONIC)
            return 0;
    } else if (request == EVIOCGABS(ABS_MT_SLOT) && has_mt_slots) {
        *(struct input_absinfo *)arg = (struct input_absinfo){
            .value = current_slot, .maximum = GSL_SLOTS - 1,
        };
        return 0;
    } else if (!has_mt_slots && (request == EVIOCGABS(ABS_X) || request == EVIOCGABS(ABS_Y))) {
        *(struct input_absinfo *)arg = request == EVIOCGABS(ABS_X)
            ? (struct input_absinfo){.value = abs_x, .maximum = 1023}
            : (struct input_absinfo){.value = abs_y, .maximum = 599};
        return 0;
    } else if (nr == _IOC_NR(EVIOCGMTSLOTS(0)) && has_mt_slots && size >= sizeof(int)) {
        int *values = arg;
        const int *axis = NULL;
        switch (values[0]) {
        case ABS_MT_TOUCH_MAJOR: axis = slot_major; break;
        case ABS_MT_POSITION_X:  axis = slot_x; break;
        case ABS_MT_POSITION_Y:  axis = slot_y; break;
        }
        if (axis) {
            size_t available = size - sizeof(*values);
            memcpy(values + 1, axis, available < sizeof(slot_major) ? available : sizeof(slot_major));
            return 0;
        }
    } else if (nr == _IOC_NR(EVIOCGBIT(0, 0))) {
        memset(arg, 0, size);
        set_bitmap_bit(arg, size, EV_SYN);
        set_bitmap_bit(arg, size, EV_KEY);
        set_bitmap_bit(arg, size, EV_ABS);
        return (int)size;
    } else if (nr == _IOC_NR(EVIOCGKEY(0))) {
        memset(arg, 0, size);
        if (btn_touch_down) set_bitmap_bit(arg, size, BTN_TOUCH);
        if (btn_mouse_down) set_bitmap_bit(arg, size, BTN_MOUSE);
        return (int)size;
    } else if (nr == _IOC_NR(EVIOCGBIT(EV_KEY, 0))) {
        memset(arg, 0, size);
        if (!pressure_only) {
            set_bitmap_bit(arg, size, BTN_TOUCH);
            if (!has_mt_slots) set_bitmap_bit(arg, size, BTN_MOUSE);
        }
        return (int)size;
    } else if (nr == _IOC_NR(EVIOCGBIT(EV_ABS, 0))) {
        memset(arg, 0, size);
        if (has_mt_slots || pressure_only) {
            if (has_mt_slots) {
                set_bitmap_bit(arg, size, ABS_MT_SLOT);
                set_bitmap_bit(arg, size, ABS_MT_TRACKING_ID);
            }
            set_bitmap_bit(arg, size, ABS_MT_TOUCH_MAJOR);
            set_bitmap_bit(arg, size, ABS_MT_POSITION_X);
            set_bitmap_bit(arg, size, ABS_MT_POSITION_Y);
        } else {
            set_bitmap_bit(arg, size, ABS_X);
            set_bitmap_bit(arg, size, ABS_Y);
        }
        return (int)size;
    }
    errno = ENOTTY;
    return -1;
}

/* Embedded fonts are not used by the touch and image rendering fixtures. */
bool lv_freetype_init(uint16_t max_faces, uint16_t max_sizes, uint32_t max_bytes)
{
    (void)max_faces;
    (void)max_sizes;
    (void)max_bytes;
    return true;
}

bool lv_ft_font_init(lv_font_t **font, int size)
{
    static lv_font_t placeholder;
    (void)size;
    *font = &placeholder;
    return true;
}

static void setup(void)
{
    assert(pipe(evdev_pipe) == 0);
    assert(fcntl(evdev_pipe[0], F_SETFL, O_NONBLOCK) == 0);
    lv_init();

    enum { host_width = 1024, host_height = 600 };
    static lv_color_t pixels[host_width];
    static lv_disp_buf_t buffer;
    lv_disp_buf_init(&buffer, pixels, NULL, host_width);
    lv_disp_drv_t display;
    lv_disp_drv_init(&display);
    display.hor_res = host_width;
    display.ver_res = host_height;
    display.buffer = &buffer;
    assert(lv_disp_drv_register(&display) != NULL);

    lv_port_indev_init();
    assert(clock_requested);
    touch = lv_indev_get_next(NULL);
    assert(touch && touch->driver.type == LV_INDEV_TYPE_POINTER);
}

static void send_event(int64_t timestamp_us, unsigned short type, unsigned short code, int value)
{
    /* State ioctls reflect hardware at query time, including reports still queued. */
    if (type == EV_ABS && code == ABS_MT_SLOT) {
        assert(value >= 0 && value < GSL_SLOTS);
        current_slot = value;
    } else if (type == EV_ABS && code == ABS_MT_TOUCH_MAJOR) {
        slot_major[current_slot] = value;
    } else if (type == EV_ABS && code == ABS_MT_POSITION_X) {
        slot_x[current_slot] = value;
    } else if (type == EV_ABS && code == ABS_MT_POSITION_Y) {
        slot_y[current_slot] = value;
    } else if (type == EV_ABS && code == ABS_X) {
        abs_x = value;
    } else if (type == EV_ABS && code == ABS_Y) {
        abs_y = value;
    } else if (type == EV_KEY && code == BTN_TOUCH) {
        btn_touch_down = value != 0;
    } else if (type == EV_KEY && code == BTN_MOUSE) {
        btn_mouse_down = value != 0;
    }
    const struct input_event event = {
        .time = {.tv_sec = timestamp_us / 1000000, .tv_usec = timestamp_us % 1000000},
        .type = type,
        .code = code,
        .value = value,
    };
    assert(write(evdev_pipe[1], &event, sizeof(event)) == sizeof(event));
}

static void send_position(int64_t timestamp_us, int x, int y)
{
    send_event(timestamp_us, EV_ABS, ABS_MT_POSITION_X, x);
    send_event(timestamp_us, EV_ABS, ABS_MT_POSITION_Y, y);
}

static void send_contact(int64_t timestamp_us, int major, int x, int y)
{
    send_event(timestamp_us, EV_ABS, ABS_MT_TOUCH_MAJOR, major);
    send_position(timestamp_us, x, y);
    send_event(timestamp_us, EV_SYN, SYN_MT_REPORT, 0);
    send_event(timestamp_us, EV_SYN, SYN_REPORT, 0);
}

static bool matches(const lv_indev_data_t *actual, const pointer_sample *expected)
{
    return actual->state == expected->state &&
           actual->point.x == expected->x && actual->point.y == expected->y;
}

static void expect_poll(const char *name, const pointer_sample samples[], size_t count)
{
    size_t next = 0;
    for (unsigned reads = 0; reads < 64; ++reads) {
        lv_indev_data_t actual;
        bool more = _lv_indev_read(touch, &actual);
        if (next < count && matches(&actual, &samples[next])) {
            ++next;
        } else if (next == 0 || !matches(&actual, &samples[next - 1])) {
            fprintf(stderr, "%s: unexpected sample %zu, state=%d at (%d, %d)\n",
                    name, next + 1, (int)actual.state, actual.point.x, actual.point.y);
            exit(EXIT_FAILURE);
        }
        if (!more) {
            if (next != count) {
                fprintf(stderr, "%s: LVGL received %zu of %zu expected samples\n",
                        name, next, count);
                exit(EXIT_FAILURE);
            }
            return;
        }
    }
    fprintf(stderr, "%s: LVGL input poll did not drain\n", name);
    exit(EXIT_FAILURE);
}

static void queued_tap(void)
{
    send_contact(1000000, 10, 855, 522);
    send_contact(1020000, 0, 856, 523);
    expect_poll("queued tap", (pointer_sample[]){
        {LV_INDEV_STATE_PR, 855, 522}, {LV_INDEV_STATE_REL, 856, 523},
    }, 2);
}

static void board_batches(void)
{
    send_contact(1000000, 10, 855, 522);
    expect_poll("first board poll", (pointer_sample[]){{LV_INDEV_STATE_PR, 855, 522}}, 1);

    send_contact(1020000, 0, 856, 523);
    send_contact(1040000, 10, 873, 510);
    expect_poll("second board poll", (pointer_sample[]){
        {LV_INDEV_STATE_REL, 856, 523}, {LV_INDEV_STATE_PR, 873, 510},
    }, 2);

    send_contact(1060000, 0, 874, 511);
    expect_poll("last board poll", (pointer_sample[]){{LV_INDEV_STATE_REL, 874, 511}}, 1);
}

static void partial_frame(void)
{
    send_event(1000000, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
    send_position(1000000, 855, 522);
    send_event(1000000, EV_SYN, SYN_MT_REPORT, 0);
    expect_poll("uncommitted press", (pointer_sample[]){{LV_INDEV_STATE_REL, 0, 0}}, 1);

    send_event(1000000, EV_SYN, SYN_REPORT, 0);
    expect_poll("completed press", (pointer_sample[]){{LV_INDEV_STATE_PR, 855, 522}}, 1);

    send_event(1020000, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
    send_position(1020000, 856, 523);
    expect_poll("uncommitted release", (pointer_sample[]){{LV_INDEV_STATE_PR, 855, 522}}, 1);

    send_event(1020000, EV_SYN, SYN_REPORT, 0);
    expect_poll("completed release", (pointer_sample[]){{LV_INDEV_STATE_REL, 856, 523}}, 1);
}

static void held_drag(void)
{
    send_contact(1000000, 10, 855, 522);
    expect_poll("drag press", (pointer_sample[]){{LV_INDEV_STATE_PR, 855, 522}}, 1);
    expect_poll("drag held", (pointer_sample[]){{LV_INDEV_STATE_PR, 855, 522}}, 1);

    send_position(1020000, 873, 510);
    send_event(1020000, EV_SYN, SYN_REPORT, 0);
    expect_poll("drag move", (pointer_sample[]){{LV_INDEV_STATE_PR, 873, 510}}, 1);

    send_contact(1040000, 0, 876, 513);
    expect_poll("drag end", (pointer_sample[]){{LV_INDEV_STATE_REL, 876, 513}}, 1);
    expect_poll("idle after drag", (pointer_sample[]){{LV_INDEV_STATE_REL, 876, 513}}, 1);
}

static void gsl_slot_deltas(void)
{
    /* GSLX680 uses type-B slots. Linux omits a slot or axis if unchanged. */
    send_event(1000000, EV_ABS, ABS_MT_SLOT, 3);
    send_event(1000000, EV_ABS, ABS_MT_TRACKING_ID, 3);
    send_event(1000000, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
    send_position(1000000, 855, 522);
    send_event(1000000, EV_SYN, SYN_REPORT, 0);
    send_event(1020000, EV_ABS, ABS_MT_POSITION_X, 873);
    send_event(1020000, EV_SYN, SYN_REPORT, 0);
    send_event(1040000, EV_ABS, ABS_MT_POSITION_Y, 510);
    send_event(1040000, EV_SYN, SYN_REPORT, 0);
    send_event(1060000, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
    send_position(1060000, 874, 511);
    send_event(1060000, EV_SYN, SYN_REPORT, 0);
    expect_poll("first GSL slot contact", (pointer_sample[]){
        {LV_INDEV_STATE_PR, 855, 522}, {LV_INDEV_STATE_PR, 873, 522},
        {LV_INDEV_STATE_PR, 873, 510}, {LV_INDEV_STATE_REL, 874, 511},
    }, 4);

    /* The slot retains its positive tracking ID and Y across a lift. */
    send_event(1080000, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
    send_event(1080000, EV_ABS, ABS_MT_POSITION_X, 860);
    send_event(1080000, EV_SYN, SYN_REPORT, 0);
    send_event(1100000, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
    send_position(1100000, 861, 512);
    send_event(1100000, EV_SYN, SYN_REPORT, 0);
    expect_poll("second GSL slot contact", (pointer_sample[]){
        {LV_INDEV_STATE_PR, 860, 511}, {LV_INDEV_STATE_REL, 861, 512},
    }, 2);
}

static void gsl_separate_slots(void)
{
    send_event(1000000, EV_ABS, ABS_MT_SLOT, 2);
    send_position(1000000, 300, 180);
    send_event(1000000, EV_ABS, ABS_MT_SLOT, 1);
    send_event(1000000, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
    send_position(1000000, 855, 522);
    send_event(1000000, EV_SYN, SYN_REPORT, 0);

    send_event(1020000, EV_ABS, ABS_MT_POSITION_X, 865);
    send_event(1020000, EV_ABS, ABS_MT_SLOT, 2);
    send_position(1020000, 411, 197); /* Inactive slot trails the active point. */
    send_event(1020000, EV_SYN, SYN_REPORT, 0);
    send_event(1040000, EV_ABS, ABS_MT_SLOT, 1);
    send_event(1040000, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
    send_position(1040000, 866, 523);
    send_event(1040000, EV_ABS, ABS_MT_SLOT, 2);
    send_event(1040000, EV_ABS, ABS_MT_POSITION_Y, 198);
    send_event(1040000, EV_SYN, SYN_REPORT, 0);

    send_event(1060000, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
    send_event(1060000, EV_ABS, ABS_MT_POSITION_X, 885); /* Slot 2 kept Y=198. */
    send_event(1060000, EV_SYN, SYN_REPORT, 0);
    send_event(1080000, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
    send_event(1080000, EV_SYN, SYN_REPORT, 0);
    expect_poll("independent GSL slots", (pointer_sample[]){
        {LV_INDEV_STATE_PR, 855, 522}, {LV_INDEV_STATE_PR, 865, 522},
        {LV_INDEV_STATE_REL, 866, 523}, {LV_INDEV_STATE_PR, 885, 198},
        {LV_INDEV_STATE_REL, 885, 198},
    }, 5);
}

static void key_buttons(void)
{
    send_event(1000000, EV_KEY, BTN_TOUCH, 1);
    send_event(1000000, EV_ABS, ABS_X, -10);
    send_event(1000000, EV_ABS, ABS_Y, 650);
    send_event(1000000, EV_SYN, SYN_REPORT, 0);
    send_event(1020000, EV_KEY, BTN_TOUCH, 0);
    send_event(1020000, EV_SYN, SYN_REPORT, 0);
    expect_poll("BTN_TOUCH with clamping", (pointer_sample[]){
        {LV_INDEV_STATE_PR, 0, 599}, {LV_INDEV_STATE_REL, 0, 599},
    }, 2);

    send_event(1040000, EV_KEY, BTN_MOUSE, 1);
    send_event(1040000, EV_ABS, ABS_X, 1300);
    send_event(1040000, EV_ABS, ABS_Y, -5);
    send_event(1040000, EV_SYN, SYN_REPORT, 0);
    send_event(1060000, EV_KEY, BTN_MOUSE, 0);
    send_event(1060000, EV_SYN, SYN_REPORT, 0);
    expect_poll("BTN_MOUSE with clamping", (pointer_sample[]){
        {LV_INDEV_STATE_PR, 1023, 0}, {LV_INDEV_STATE_REL, 1023, 0},
    }, 2);
}

typedef struct {
    unsigned pressed;
    unsigned clicked;
    unsigned released;
    lv_point_t press_point;
    lv_point_t release_point;
} button_events;

static button_events monitor_events;
static button_events standby_events;
static bool leave_monitor;

static void count_button_event(button_events *events, lv_event_t event)
{
    if (event == LV_EVENT_PRESSED) {
        ++events->pressed;
        lv_indev_get_point(touch, &events->press_point);
    } else if (event == LV_EVENT_CLICKED) {
        ++events->clicked;
    } else if (event == LV_EVENT_RELEASED) {
        ++events->released;
        lv_indev_get_point(touch, &events->release_point);
    }
}

static lv_obj_t *add_button(lv_event_cb_t callback)
{
    lv_obj_t *button = lv_btn_create(lv_scr_act(), NULL);
    assert(button != NULL);
    lv_obj_set_pos(button, 818, 483);
    lv_obj_set_size(button, 87, 87);
    lv_obj_set_click(button, true);
    lv_obj_set_event_cb(button, callback);
    return button;
}

static void standby_button_cb(lv_obj_t *button, lv_event_t event)
{
    (void)button;
    count_button_event(&standby_events, event);
}

static void monitor_button_cb(lv_obj_t *button, lv_event_t event)
{
    (void)button;
    count_button_event(&monitor_events, event);
    if (leave_monitor && event == LV_EVENT_RELEASED) {
        first_flip_us = -1;
        lv_obj_clean(lv_scr_act());
        add_button(standby_button_cb);
    }
}

static void dispatch(void)
{
    _lv_indev_read_task(touch->driver.read_task);
}

static void expect_button_events(const char *name, const button_events *events,
                                 unsigned pressed, unsigned clicked, unsigned released)
{
    if (events->pressed != pressed || events->clicked != clicked || events->released != released) {
        fprintf(stderr, "%s: expected %u press/%u click/%u release, got %u/%u/%u\n",
                name, pressed, clicked, released,
                events->pressed, events->clicked, events->released);
        exit(EXIT_FAILURE);
    }
}

static void double_tap(void)
{
    add_button(monitor_button_cb);
    send_contact(1000000, 10, 855, 522);
    send_contact(1020000, 0, 855, 522);
    send_contact(1040000, 10, 855, 522);
    send_contact(1060000, 0, 855, 522);
    dispatch();
    expect_button_events("same-page double tap", &monitor_events, 2, 2, 2);
}

static void pressure_report(int64_t time_us, int pressure)
{
    /* FT5446U sends both axes before pressure, without a slot or BTN_TOUCH. */
    send_position(time_us, 855, 522);
    send_event(time_us, EV_ABS, ABS_MT_TOUCH_MAJOR, pressure);
    send_event(time_us, EV_SYN, SYN_REPORT, 0);
}

static void pressure_only_overrun(void)
{
    add_button(monitor_button_cb);
    pressure_report(1000000, 10);
    pressure_report(1020000, 0);
    dispatch();
    expect_button_events("ordinary pressure-only tap", &monitor_events, 1, 1, 1);
    pressure_report(1040000, 10);
    dispatch();
    send_event(1060000, EV_SYN, SYN_DROPPED, 0);
    pressure_report(1060000, 0);
    pressure_report(1080000, 10);
    pressure_report(1100000, 0);
    dispatch();
    expect_button_events("unrecoverable contact cancelled", &monitor_events, 2, 1, 1);
    pressure_report(1120000, 10);
    pressure_report(1140000, 0);
    dispatch();
    expect_button_events("pressure-only tap after clean up", &monitor_events, 3, 2, 2);
}

static void bounded_burst(void)
{
    add_button(monitor_button_cb);
    send_event(1000000, EV_ABS, ABS_MT_POSITION_Y, 522);
    for (int report = 0; report < 30; ++report) {
        int64_t timestamp_us = 1000000 + report * 1000;
        send_event(timestamp_us, EV_ABS, ABS_MT_TOUCH_MAJOR, report % 2 ? 0 : 10);
        send_event(timestamp_us, EV_ABS, ABS_MT_POSITION_X, 840 + report);
        send_event(timestamp_us, EV_SYN, SYN_REPORT, 0);
    }
    dispatch();
    expect_button_events("first 16 reports", &monitor_events, 8, 8, 8);
    assert(monitor_events.release_point.x == 855);
    dispatch();
    expect_button_events("remaining 14 reports", &monitor_events, 15, 15, 15);
    assert(monitor_events.release_point.x == 869);
    dispatch();
    expect_button_events("idle after burst", &monitor_events, 15, 15, 15);
}

static void dropped_frame(void)
{
    add_button(monitor_button_cb);
    send_contact(1000000, 10, 855, 522);
    dispatch();
    expect_button_events("press before SYN_DROPPED", &monitor_events, 1, 0, 0);

    send_event(1020000, EV_SYN, SYN_DROPPED, 0);
    send_contact(1020000, 0, 855, 522);
    send_contact(1040000, 10, 856, 523);
    dispatch();
    expect_button_events("held contact after SYN_DROPPED", &monitor_events, 1, 0, 0);

    send_contact(1060000, 0, 856, 523);
    send_contact(1080000, 10, 860, 530);
    send_contact(1100000, 0, 861, 531);
    dispatch();
    expect_button_events("fresh tap after SYN_DROPPED", &monitor_events, 2, 1, 1);
    assert(monitor_events.press_point.x == 860 && monitor_events.press_point.y == 530);
    assert(monitor_events.release_point.x == 861 && monitor_events.release_point.y == 531);
}

static void dropped_release(void)
{
    lv_obj_t *button = add_button(monitor_button_cb);
    send_event(1000000, EV_ABS, ABS_MT_SLOT, 3);
    send_contact(1000000, 10, 855, 522);
    dispatch();
    expect_button_events("press before overrun", &monitor_events, 1, 0, 0);
    assert(lv_obj_get_state(button, LV_BTN_PART_MAIN) & LV_STATE_PRESSED);

    send_event(1020000, EV_SYN, SYN_DROPPED, 0);
    send_contact(1020000, 0, 856, 523);
    dispatch();
    expect_button_events("lost release cannot click", &monitor_events, 1, 0, 0);
    bool stayed_pressed = lv_obj_get_state(button, LV_BTN_PART_MAIN) & LV_STATE_PRESSED;
    if (stayed_pressed)
        fprintf(stderr, "button still has LV_STATE_PRESSED after SYN_DROPPED\n");

    /* Y=523 only occurred in the lost report and is recovered from the slot. */
    send_event(1100000, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
    send_event(1100000, EV_ABS, ABS_MT_POSITION_X, 860);
    send_event(1100000, EV_SYN, SYN_REPORT, 0);
    send_contact(1120000, 0, 861, 524);
    dispatch();
    expect_button_events("first new tap after lost release", &monitor_events, 2, 1, 1);
    assert(monitor_events.press_point.x == 860 && monitor_events.press_point.y == 523);
    assert(!stayed_pressed);
}

static void dropped_key_release(void)
{
    lv_obj_t *button = add_button(monitor_button_cb);
    send_event(1000000, EV_KEY, BTN_TOUCH, 1);
    send_event(1000000, EV_ABS, ABS_X, 855);
    send_event(1000000, EV_ABS, ABS_Y, 522);
    send_event(1000000, EV_SYN, SYN_REPORT, 0);
    dispatch();
    expect_button_events("key press before overrun", &monitor_events, 1, 0, 0);

    send_event(1020000, EV_SYN, SYN_DROPPED, 0);
    send_event(1020000, EV_KEY, BTN_TOUCH, 0);
    send_event(1020000, EV_ABS, ABS_Y, 528);
    send_event(1020000, EV_SYN, SYN_REPORT, 0);
    dispatch();
    expect_button_events("lost key release cannot click", &monitor_events, 1, 0, 0);
    assert(!(lv_obj_get_state(button, LV_BTN_PART_MAIN) & LV_STATE_PRESSED));
    send_event(1100000, EV_KEY, BTN_TOUCH, 1);
    send_event(1100000, EV_SYN, SYN_REPORT, 0);
    send_event(1120000, EV_KEY, BTN_TOUCH, 0);
    send_event(1120000, EV_SYN, SYN_REPORT, 0);
    dispatch();
    expect_button_events("first new tap on key device", &monitor_events, 2, 1, 1);
    assert(monitor_events.press_point.x == 855 && monitor_events.press_point.y == 528);
}

static void begin_monitor_exit(void)
{
    leave_monitor = true;
    add_button(monitor_button_cb);
    send_contact(1000000, 10, 855, 522);
    dispatch();
    expect_button_events("monitor press", &monitor_events, 1, 0, 0);
    send_contact(1020000, 0, 856, 523);
}

static void expect_standby_tap(void)
{
    expect_button_events("fresh standby tap", &standby_events, 1, 1, 1);
    assert(standby_events.press_point.x == 860 && standby_events.press_point.y == 530);
    assert(standby_events.release_point.x == 861 && standby_events.release_point.y == 531);
}

static void contact_across_flip(void)
{
    begin_monitor_exit();
    send_contact(1040000, 10, 873, 510);
    dispatch();
    expect_button_events("monitor release", &monitor_events, 1, 1, 1);
    expect_button_events("standby before first flip", &standby_events, 0, 0, 0);

    first_flip_us = 1060000;
    send_contact(1080000, 10, 874, 511);
    send_contact(1100000, 0, 875, 512);
    dispatch();
    expect_button_events("standby after held contact releases", &standby_events, 0, 0, 0);

    send_contact(1120000, 10, 860, 530);
    send_contact(1140000, 0, 861, 531);
    dispatch();
    expect_standby_tap();
}

static void late_delivery_across_flip(void)
{
    begin_monitor_exit();
    dispatch();
    expect_button_events("monitor release", &monitor_events, 1, 1, 1);

    send_contact(1040000, 10, 864, 509);
    send_contact(1060000, 0, 864, 509);
    send_contact(1080000, 10, 870, 516);
    first_flip_us = 1100000;
    send_contact(1120000, 10, 871, 517);
    send_contact(1140000, 0, 871, 517);

    send_contact(1160000, 10, 860, 530);
    send_contact(1180000, 0, 861, 531);
    dispatch();
    expect_standby_tap();
}

static void realtime_empty_read_flip(void)
{
    begin_monitor_exit();
    dispatch();
    expect_button_events("monitor released", &monitor_events, 1, 1, 1);
    flip_after_empty_read = true;
    dispatch();
    assert(!flip_after_empty_read);
    dispatch();
    expect_button_events("old tap queued before flip", &standby_events, 0, 0, 0);

    /* An empty queue observed on standby must also tolerate setting the RTC back. */
    dispatch();
    send_contact(800000, 10, 860, 530);
    send_contact(820000, 0, 861, 531);
    dispatch();
    expect_standby_tap();
}

static bool capture_exit, capture_wrong_object;

static void trace_button_cb(lv_obj_t *button, lv_event_t event)
{
    count_button_event(&monitor_events, event);
    if (event == LV_EVENT_RELEASED && capture_exit) {
#if PERF_TRACE_VERBOSE
        trace_callback = perf_trace_now();
        monitor_touch_trace_freeze(capture_wrong_object ? lv_scr_act() : button);
#else
        (void)button;
#endif
    }
}

static void trace_record(bool recording)
{
#if PERF_TRACE_VERBOSE
    trace_recording = recording;
    monitor_touch_trace_reset();
#else
    (void)recording;
#endif
}

static void trace_report(void)
{
#if PERF_TRACE_VERBOSE
    monitor_touch_trace_report(trace_callback);
#endif
}

static void trace_exit(void)
{
    add_button(trace_button_cb);
    trace_record(true);
    send_contact(1000000, 10, 850, 520);
    send_contact(1020000, 0, 850, 520);
    dispatch();
    expect_button_events("earlier unrelated tap", &monitor_events, 1, 1, 1);

    /* The down edge arrives in one read and becomes visible in the next. */
    send_event(1040000, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
    send_position(1040000, 855, 522);
    dispatch();
    dispatch();
    expect_button_events("no early press from partial frame", &monitor_events, 1, 1, 1);
    capture_exit = true;
    send_event(1040000, EV_SYN, SYN_REPORT, 0);
    send_contact(1060000, 0, 856, 523);
    dispatch();
    expect_button_events("queued release after split press", &monitor_events, 2, 2, 2);

    /* Subsequent reads cannot replace the exit while it waits for the flip. */
    capture_exit = false;
    send_contact(1080000, 10, 859, 525);
    send_contact(1100000, 0, 859, 525);
    dispatch();
    expect_button_events("later unrelated tap", &monitor_events, 3, 3, 3);
    trace_report();
    trace_report();
}

static void trace_key_exit(void)
{
    first_flip_us = 1699999999990000LL;
    add_button(trace_button_cb);
    trace_record(true);
    capture_exit = true;
    send_event(1700000000000000LL, EV_KEY, BTN_TOUCH, 1);
    send_event(1700000000000000LL, EV_ABS, ABS_X, 855);
    send_event(1700000000000000LL, EV_ABS, ABS_Y, 522);
    send_event(1700000000000000LL, EV_SYN, SYN_REPORT, 0);
    send_event(1700000000020000LL, EV_KEY, BTN_TOUCH, 0);
    send_event(1700000000020000LL, EV_SYN, SYN_REPORT, 0);
    dispatch();
    expect_button_events("legacy-clock BTN_TOUCH exit", &monitor_events, 1, 1, 1);
    trace_report();
}

static void trace_unpaired(void)
{
    lv_obj_t *button = add_button(trace_button_cb);
    trace_record(true);
    send_contact(1000000, 10, 855, 522);
    send_contact(1020000, 0, 855, 522);
    dispatch();
    expect_button_events("earlier complete tap", &monitor_events, 1, 1, 1);

    capture_exit = true;
    /* Even the same object can receive a release without real LVGL input. */
    lv_event_send(button, LV_EVENT_RELEASED, NULL);
    trace_report();

    send_contact(1040000, 10, 855, 522);
    dispatch();
    send_event(1060000, EV_SYN, SYN_DROPPED, 0);
    send_contact(1060000, 0, 855, 522);
    dispatch();
    expect_button_events("overrun cancels active gesture", &monitor_events, 2, 1, 2);
    lv_event_send(button, LV_EVENT_RELEASED, NULL);
    trace_report();

    /* A page reset invalidates the down even if LVGL keeps the same object. */
    send_contact(1080000, 10, 855, 522);
    dispatch();
    trace_record(true);
    send_contact(1100000, 0, 855, 522);
    dispatch();
    expect_button_events("release after new page reset", &monitor_events, 3, 2, 4);
    trace_report();

    /* LVGL never saw the intervening up/down in this report. */
    send_contact(1120000, 10, 855, 522);
    dispatch();
    send_event(1140000, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
    send_event(1140000, EV_ABS, ABS_MT_TOUCH_MAJOR, 10);
    send_event(1140000, EV_SYN, SYN_REPORT, 0);
    send_contact(1160000, 0, 855, 522);
    dispatch();
    expect_button_events("release after collapsed physical edges", &monitor_events, 4, 3, 5);
    trace_report();

    capture_wrong_object = true;
    send_contact(1180000, 10, 855, 522);
    send_contact(1200000, 0, 855, 522);
    dispatch();
    expect_button_events("release callback for a different object", &monitor_events, 5, 4, 6);
    trace_report();
}

enum {
    TRACE_TASK_PERIOD = 1000000,
    TRACE_OVERFLOW_RUNS = 16,
};

static unsigned trace_task_runs, trace_deleting_task_runs, trace_long_presses;

static void spend_thread_cpu_us(unsigned us)
{
    const int64_t start = perf_trace_now().cpu_ns;
    assert(start >= 0);
    while (perf_trace_now().cpu_ns - start < (int64_t)us * 1000) {
    }
}

static void held_trace_button_cb(lv_obj_t *button, lv_event_t event)
{
    trace_button_cb(button, event);
    if (event == LV_EVENT_PRESSED)
        spend_thread_cpu_us(3000);
    else if (event == LV_EVENT_PRESSING)
        spend_thread_cpu_us(2000);
    else if (event == LV_EVENT_LONG_PRESSED)
        ++trace_long_presses;
}

static void trace_held_task(lv_task_t *task)
{
    (void)task;
    ++trace_task_runs;
    spend_thread_cpu_us(3000);
}

static void trace_task_never_due(lv_task_t *task)
{
    (void)task;
    assert(false);
}

static void trace_deleting_task(lv_task_t *task)
{
    ++trace_deleting_task_runs;
    delay_wall_us(80000);
    spend_thread_cpu_us(16000);
    lv_task_del(task);
    /* Let the allocator reuse the deleted task's storage before the callback returns. */
    assert(lv_task_create(trace_task_never_due, TRACE_TASK_PERIOD, LV_TASK_PRIO_MID, NULL));
}

static lv_obj_t *start_trace_replay(lv_event_cb_t button_cb, bool recording)
{
    lv_obj_t *button = add_button(button_cb);
    /* Only run the input driver and the tasks installed by this fixture. */
    for (lv_task_t *task = lv_task_get_next(NULL), *next;
         task && task->prio != LV_TASK_PRIO_OFF; task = next) {
        next = lv_task_get_next(task);
        if (task != touch->driver.read_task)
            lv_task_set_prio(task, LV_TASK_PRIO_OFF);
    }
    assert(lv_task_create(trace_task_never_due, TRACE_TASK_PERIOD, LV_TASK_PRIO_MID, NULL));
    trace_record(recording);
    capture_exit = true;
    return button;
}

static void dispatch_scheduled(void)
{
    lv_task_ready(touch->driver.read_task);
    lv_task_handler();
}

static void report_trace_task_addresses(void)
{
    printf("[R10_TEST] held_pc=0x%" PRIxPTR " deleting_pc=0x%" PRIxPTR " never_due_pc=0x%" PRIxPTR "\n",
           (uintptr_t)trace_held_task, (uintptr_t)trace_deleting_task, (uintptr_t)trace_task_never_due);
}

static void replay_held_contact(bool recording)
{
    start_trace_replay(held_trace_button_cb, recording);
    lv_task_t *task = lv_task_create(trace_held_task, TRACE_TASK_PERIOD, LV_TASK_PRIO_MID, NULL);
    assert(task);

    send_contact(1000000, 10, 855, 522);
    dispatch_scheduled();
    delay_wall_us(10000);

    send_position(1020000, 858, 521);
    send_event(1020000, EV_SYN, SYN_REPORT, 0);
    lv_task_ready(task);
    dispatch_scheduled();
    send_contact(1040000, 10, 858, 521);
    dispatch_scheduled();
    dispatch_scheduled();

    /* Only a partial frame was available to the input task. */
    send_event(1060000, EV_ABS, ABS_MT_POSITION_X, 859);
    dispatch_scheduled();
    send_event(1080000, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
    send_position(1080000, 860, 523);
    dispatch_scheduled();
    expect_button_events("up edge before the release frame completes", &monitor_events, 1, 0, 0);
    delay_wall_us(12000);
    send_event(1080000, EV_SYN, SYN_REPORT, 0);
    dispatch_scheduled();

    expect_button_events("scheduled move and release", &monitor_events, 1, 1, 1);
    assert(monitor_events.release_point.x == 860 && monitor_events.release_point.y == 523);
    assert(trace_task_runs == 1);
    trace_report();
    trace_report();
    report_trace_task_addresses();
}

static void trace_held(void)
{
    replay_held_contact(true);
}

static void trace_disabled(void)
{
    replay_held_contact(false);
}

static void trace_overflow(void)
{
    start_trace_replay(held_trace_button_cb, true);
    lv_task_t *task = lv_task_create(trace_held_task, TRACE_TASK_PERIOD, LV_TASK_PRIO_MID, NULL);
    lv_task_t *deleting_task = lv_task_create(trace_deleting_task, TRACE_TASK_PERIOD, LV_TASK_PRIO_MID, NULL);
    assert(task && deleting_task);

    send_contact(1000000, 10, 855, 522);
    dispatch_scheduled();
    lv_tick_inc(touch->driver.long_press_time + 1);
    for (unsigned i = 0; i < TRACE_OVERFLOW_RUNS; ++i) {
        lv_task_ready(task);
        dispatch_scheduled();
    }

    /* Motion and a partial report occur only after the retained prefix. */
    send_position(1500000, 858, 521);
    send_event(1500000, EV_SYN, SYN_REPORT, 0);
    dispatch_scheduled();
    lv_task_ready(deleting_task);
    lv_task_handler();
    send_event(1520000, EV_ABS, ABS_MT_POSITION_X, 859);
    dispatch_scheduled();
    dispatch_scheduled(); /* No new bytes arrive while a partial report is pending. */
    send_contact(1540000, 0, 860, 523);
    dispatch_scheduled();

    expect_button_events("scheduled long press and release", &monitor_events, 1, 1, 1);
    assert(trace_long_presses == 1);
    assert(trace_task_runs == TRACE_OVERFLOW_RUNS && trace_deleting_task_runs == 1);
    trace_report();
    report_trace_task_addresses();
}

static void trace_cancelled(void)
{
    start_trace_replay(trace_button_cb, true);
    send_contact(1000000, 10, 855, 522);
    dispatch_scheduled();
    send_contact(1020000, 0, 855, 522);
    dispatch_scheduled();
    expect_button_events("release before cancelling frozen trace", &monitor_events, 1, 1, 1);
    trace_record(false);
    trace_report();
}

static unsigned flushed_pixels, flushed_strips, draw_cpu_us, tail_sleep_us;
static lv_design_cb_t screen_design;
static bool expect_untraced_refresh;

static void host_flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *pixels)
{
    assert(pixels);
#if PERF_TRACE_VERBOSE
    if (expect_untraced_refresh)
        assert(monitor_refresh_render_sample() == NULL);
#endif
    flushed_pixels += lv_area_get_size(area);
    ++flushed_strips;
    lv_disp_flush_ready(drv);
}

static lv_design_res_t host_screen_design(lv_obj_t *screen, const lv_area_t *area,
                                         lv_design_mode_t mode)
{
    if (mode == LV_DESIGN_DRAW_MAIN && draw_cpu_us)
        spend_thread_cpu_us(draw_cpu_us);
    return screen_design(screen, area, mode);
}

static void host_monitor(lv_disp_drv_t *drv, uint32_t elapsed, uint32_t pixels)
{
    (void)drv;
    (void)elapsed;
    assert(flushed_pixels == pixels);
    if (tail_sleep_us)
        delay_wall_us(tail_sleep_us);
}

static lv_obj_t *start_refresh_replay(void)
{
    lv_obj_t *button = start_trace_replay(trace_button_cb, true);
    lv_obj_set_pos(button, 24, 20);
    lv_obj_set_size(button, 40, 40);
#if PERF_TRACE_VERBOSE
    monitor_touch_trace_exit_button(button);
#endif
    lv_disp_t *disp = lv_disp_get_default();
    disp->driver.flush_cb = host_flush;
    disp->driver.monitor_cb = host_monitor;
    screen_design = lv_obj_get_design_cb(lv_scr_act());
    lv_obj_set_design_cb(lv_scr_act(), host_screen_design);
    /* Replace startup invalidations and explicitly schedule each refresh. */
    _lv_inv_area(disp, NULL);
    lv_task_reset(disp->refr_task);
    return button;
}

static void schedule_refresh(const lv_area_t *areas, unsigned count, lv_task_t *runner)
{
    lv_disp_t *disp = lv_disp_get_default();
    _lv_inv_area(disp, NULL);
    for (unsigned i = 0; i < count; ++i)
        _lv_inv_area(disp, &areas[i]);
    flushed_pixels = flushed_strips = 0;
    lv_task_set_prio(disp->refr_task, LV_REFR_TASK_PRIO);
    lv_task_reset(disp->refr_task);
    lv_task_ready(runner ? runner : disp->refr_task);
    lv_task_handler();
    assert((count == 0) == (flushed_strips == 0));
}

static const lv_area_t small_area = {2, 3, 6, 7};

static void direct_refresh_task(lv_task_t *task)
{
    lv_refr_now(task->user_data);
}

static void fixture_contact(int64_t time_us, int major, int x)
{
    send_contact(time_us, major, x, 30);
    dispatch_scheduled();
}

static void deferred_refresh_report(void)
{
    printf("[R11_TEST] refresh_pc=0x%" PRIxPTR " area_limit=%u\n",
           (uintptr_t)_lv_disp_refr_task, (unsigned)LV_INV_BUF_SIZE);
    puts("[R11_TEST] report begin");
    trace_report();
    puts("[R11_TEST] report end");
    trace_report(); /* A frozen contact is reported once. */
}

static void trace_refresh(void)
{
    start_refresh_replay();
    fixture_contact(1000000, 10, 40);
    expect_button_events("R11 exit pressed", &monitor_events, 1, 0, 0);

    /* The first refresh uses more CPU. The middle one has the longest wall time. */
    draw_cpu_us = 16000;
    schedule_refresh(&small_area, 1, NULL);
    draw_cpu_us = 1000;
    tail_sleep_us = 60000;
    const lv_area_t areas[] = {{-5, 19, 47, 46}, {36, 19, 63, 46}, {110, 8, 125, 13}};
    schedule_refresh(areas, 3, NULL);
    assert(flushed_pixels == 64 * 28 + 16 * 6 && flushed_strips == 3);
    draw_cpu_us = tail_sleep_us = 0;
    schedule_refresh(&small_area, 1, NULL);
    trace_report();

    /* Read the physical up edge, then force a refresh before LVGL gets SYN_REPORT. */
    expect_untraced_refresh = true;
    send_event(1020000, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
    dispatch_scheduled();
    expect_button_events("R11 physical up before release dispatch", &monitor_events, 1, 0, 0);
    schedule_refresh(&small_area, 1, NULL);
    send_event(1020000, EV_SYN, SYN_REPORT, 0);
    dispatch_scheduled();
    expect_button_events("R11 exit released", &monitor_events, 1, 1, 1);
    schedule_refresh(&small_area, 1, NULL);
    deferred_refresh_report();
}

static void trace_refresh_none(void)
{
    lv_obj_t *button = start_refresh_replay();
    const lv_area_t button_area = button->coords;
    lv_task_t *runner = lv_task_create(direct_refresh_task, TRACE_TASK_PERIOD, LV_TASK_PRIO_MID,
                                       lv_disp_get_default());
    assert(runner);
    /* A second real display has the same refresh task callback address. */
    static lv_color_t pixels[8 * 8];
    static lv_disp_buf_t buffer;
    lv_disp_buf_init(&buffer, pixels, NULL, 8 * 8);
    lv_disp_drv_t other_driver = lv_disp_get_default()->driver;
    other_driver.hor_res = other_driver.ver_res = 8;
    other_driver.buffer = &buffer;
    lv_disp_t *other = lv_disp_drv_register(&other_driver);
    assert(other);
    lv_task_reset(other->refr_task);

    expect_untraced_refresh = true;
    schedule_refresh(&button_area, 1, NULL); /* Before the down edge. */
    fixture_contact(1000000, 10, 40);
    /* The renderer runs, but this R10 task belongs to a different callback. */
    schedule_refresh(&button_area, 1, runner);
    flushed_pixels = flushed_strips = 0;
    lv_task_ready(other->refr_task);
    lv_task_handler();
    assert(flushed_pixels == 8 * 8 && flushed_strips == 1);
    fixture_contact(1020000, 0, 40);
    expect_button_events("exit with no scheduled display refresh", &monitor_events, 1, 1, 1);
    schedule_refresh(&button_area, 1, NULL); /* After freeze. */
    deferred_refresh_report();
}

static void trace_refresh_empty(void)
{
    start_refresh_replay();
    fixture_contact(1000000, 10, 40);
    schedule_refresh(NULL, 0, NULL);
    fixture_contact(1020000, 0, 40);
    expect_button_events("exit with one empty refresh callback", &monitor_events, 1, 1, 1);
    deferred_refresh_report();
}

static void trace_refresh_capacity(void)
{
    start_refresh_replay();
    fixture_contact(1000000, 10, 40);
    lv_area_t points[LV_INV_BUF_SIZE];
    for (unsigned i = 0; i < LV_INV_BUF_SIZE; ++i) {
        lv_coord_t x = 2 * (i % 64), y = 2 * (i / 64);
        lv_area_set(&points[i], x, y, x, y);
    }
    schedule_refresh(points, LV_INV_BUF_SIZE, NULL);
    assert(flushed_strips == LV_INV_BUF_SIZE && flushed_pixels == LV_INV_BUF_SIZE);
    fixture_contact(1020000, 0, 40);
    expect_button_events("exit with a full invalidation buffer", &monitor_events, 1, 1, 1);
    deferred_refresh_report();
}

static void trace_refresh_unrelated(void)
{
    start_refresh_replay();
    lv_obj_t *other = add_button(trace_button_cb);
    lv_obj_set_pos(other, 140, 20);
    /* Even a paired R9/R10 freeze for another object must leave R11 idle. */
    expect_untraced_refresh = true;
    fixture_contact(1000000, 10, 150);
    schedule_refresh(&small_area, 1, NULL);
    fixture_contact(1020000, 0, 150);
    expect_button_events("unregistered object", &monitor_events, 1, 1, 1);
    deferred_refresh_report();
}

static void trace_refresh_cancelled(void)
{
    lv_obj_t *button = start_refresh_replay();
    const lv_area_t button_area = button->coords;
    fixture_contact(1000000, 10, 40);
    schedule_refresh(&button_area, 1, NULL);
    send_event(1020000, EV_SYN, SYN_DROPPED, 0);
    fixture_contact(1020000, 0, 40);
    lv_event_send(button, LV_EVENT_RELEASED, NULL);
    trace_report();

    fixture_contact(1040000, 10, 40);
    schedule_refresh(&button_area, 1, NULL);
    trace_record(true); /* Simulate a page change while the exit is held. */
    fixture_contact(1060000, 0, 40);
    trace_report();

    /* A new paired touch on the same address after reset is unregistered. */
    expect_untraced_refresh = true;
    fixture_contact(1080000, 10, 40);
    schedule_refresh(&button_area, 1, NULL);
    fixture_contact(1100000, 0, 40);
    deferred_refresh_report();

    trace_record(false);
#if PERF_TRACE_VERBOSE
    monitor_touch_trace_exit_button(button);
#endif
    fixture_contact(1120000, 10, 40);
    schedule_refresh(&button_area, 1, NULL);
    fixture_contact(1140000, 0, 40);
    trace_report();
}

/* The real hang-up button uses these two ROM descriptors as a transparent
 * button's centered patterns. Capture pixels at the display flush boundary. */
static const rom_bin_info hang_normal = rom_bin_info_get(ROM_RES_MONITOR_HOLDUP_UNFOCUS_PNG);
static const rom_bin_info hang_pressed = rom_bin_info_get(ROM_RES_MONITOR_HOLDUP_FOCUS_PNG);
static const rom_bin_info other_icon = rom_bin_info_get(ROM_RES_MONITOR_BRIGHTNESS_ADD_FOCUS_PNG);
static const rom_bin_info backdrop = rom_bin_info_get(ROM_RES_MONITOR_CAMERA1_FOCUS_PNG);
enum { button_width = ROM_RES_MONITOR_HOLDUP_FOCUS_PNG_CX, button_height = ROM_RES_MONITOR_HOLDUP_FOCUS_PNG_CY };
static lv_area_t draw_button_area;
static lv_color_t button_pixels[button_height][button_width];
static lv_obj_t *overlapping_icon, *outside_icon;
static lv_design_cb_t icon_design;
static unsigned overlap_calls, outside_calls;

static void button_flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *pixels)
{
    lv_area_t clip;
    if (_lv_area_intersect(&clip, area, &draw_button_area)) {
        for (int y = clip.y1; y <= clip.y2; ++y) {
            memcpy(&button_pixels[y - draw_button_area.y1][clip.x1 - draw_button_area.x1],
                   pixels + (y - area->y1) * lv_area_get_width(area) + clip.x1 - area->x1,
                   lv_area_get_width(&clip) * sizeof(*pixels));
        }
    }
    host_flush(drv, area, pixels);
}

static uint32_t button_pixel_hash(void)
{
    uint32_t hash = 2166136261u;
    const unsigned char *data = (const unsigned char *)button_pixels;
    for (size_t i = 0; i < sizeof(button_pixels); ++i)
        hash = (hash ^ data[i]) * 16777619u;
    return hash;
}

static lv_design_res_t count_icon_design(lv_obj_t *obj, const lv_area_t *clip, lv_design_mode_t mode)
{
    if (mode == LV_DESIGN_DRAW_MAIN) {
        if (obj == overlapping_icon) {
            ++overlap_calls;
            spend_thread_cpu_us(1200);
            delay_wall_us(2000);
        } else {
            assert(obj == outside_icon);
            ++outside_calls;
        }
    }
    return icon_design(obj, clip, mode);
}

static lv_obj_t *draw_test_object(lv_obj_t *parent, unsigned id, int x, int y, int width, int height)
{
    lv_obj_t *obj = lv_obj_create(parent, NULL);
    assert(obj);
    lv_obj_reset_style_list(obj, LV_OBJ_PART_MAIN);
    lv_obj_set_click(obj, false);
    lv_obj_set_id(obj, id);
    lv_obj_set_pos(obj, x, y);
    lv_obj_set_size(obj, width, height);
    return obj;
}

static lv_obj_t *make_button_scene(bool multiple_strips, bool keep_theme)
{
    lv_obj_t *button = start_refresh_replay();
    lv_disp_t *disp = lv_disp_get_default();
    static lv_color_t buffer[button_width * button_height];
    lv_disp_buf_init(disp->driver.buffer, buffer, NULL, multiple_strips ? 1024 : button_width * button_height);
    disp->driver.flush_cb = button_flush;
    lv_obj_t *screen = lv_scr_act();
    lv_obj_reset_style_list(screen, LV_OBJ_PART_MAIN);
    lv_obj_set_style_local_bg_opa(screen, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_TRANSP);
    lv_disp_set_bg_opa(disp, LV_OPA_COVER);
    lv_disp_set_bg_color(disp, lv_color_hex(0x294971));

    lv_obj_t *parent = draw_test_object(screen, 41, 814, 479, button_width + 8, button_height + 8);
    lv_obj_set_parent(button, parent);
    if (!keep_theme) lv_obj_reset_style_list(button, LV_OBJ_PART_MAIN);
    lv_obj_set_id(button, 8);
    lv_obj_set_pos(button, 4, 4);
    lv_obj_set_size(button, button_width, button_height);
    lv_obj_get_coords(button, &draw_button_area);
#if PERF_TRACE_VERBOSE
    monitor_touch_trace_exit_pattern(button, &hang_pressed);
#endif
    lv_obj_set_style_local_bg_opa(button, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_TRANSP);
    lv_obj_set_style_local_bg_opa(button, LV_OBJ_PART_MAIN, LV_STATE_PRESSED, LV_OPA_TRANSP);
    lv_obj_set_style_local_pattern_image(button, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, &hang_normal);
    lv_obj_set_style_local_pattern_image(button, LV_OBJ_PART_MAIN, LV_STATE_PRESSED, &hang_pressed);
    lv_obj_set_style_local_pattern_align(button, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, LV_ALIGN_CENTER);

    overlapping_icon = draw_test_object(parent, 42, 10, 9, 30, 30);
    lv_obj_set_style_local_pattern_image(overlapping_icon, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, &other_icon);
    outside_icon = draw_test_object(screen, 43, 100, 40, 30, 30);
    lv_obj_set_style_local_pattern_image(outside_icon, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, &hang_normal);
    icon_design = lv_obj_get_design_cb(overlapping_icon);
    assert(icon_design == lv_obj_get_design_cb(outside_icon));
    lv_obj_set_design_cb(overlapping_icon, count_icon_design);
    lv_obj_set_design_cb(outside_icon, count_icon_design);
    printf("[R12_TEST] button=%p parent=%p overlap=%p outside=%p screen=%p top=%p system=%p\n",
           (void *)button, (void *)parent, (void *)overlapping_icon, (void *)outside_icon,
           (void *)screen, (void *)lv_layer_top(), (void *)lv_layer_sys());
    printf("[R12_TEST] pressed_src=%p normal_src=%p icon_src=%p backdrop_src=%p\n",
           (const void *)&hang_pressed, (const void *)&hang_normal, (const void *)&other_icon,
           (const void *)&backdrop);
    return button;
}

static lv_obj_t *start_button_scene(bool multiple_strips)
{
    return make_button_scene(multiple_strips, false);
}

static void draw_button_contact(int64_t time_us, int major)
{
    send_contact(time_us, major, draw_button_area.x1 + button_width / 2, draw_button_area.y1 + button_height / 2);
    dispatch_scheduled();
}

static void replay_button_image(bool warm)
{
    lv_obj_t *button = start_button_scene(false);
    schedule_refresh(&draw_button_area, 1, NULL);
    uint32_t normal_pixels = button_pixel_hash();
    if (warm) {
        /* Prime through an actual LVGL image draw before this contact. */
        lv_btn_set_state(button, LV_BTN_STATE_PRESSED);
        schedule_refresh(&draw_button_area, 1, NULL);
        lv_btn_set_state(button, LV_BTN_STATE_RELEASED);
    }
    draw_button_contact(1000000, 10);
    expect_button_events("exit image down", &monitor_events, 1, 0, 0);
    assert(lv_btn_get_state(button) == LV_BTN_STATE_PRESSED);
    overlap_calls = 0;
    schedule_refresh(&draw_button_area, 1, NULL);
    assert(overlap_calls == 1 && flushed_strips == 1 && flushed_pixels == button_height * button_width);
    uint32_t pressed_pixels = button_pixel_hash();
    assert(pressed_pixels != normal_pixels);
    trace_report(); /* No output until the matching release has frozen the window. */

    send_event(1020000, EV_ABS, ABS_MT_TOUCH_MAJOR, 0);
    dispatch_scheduled();
    expect_untraced_refresh = true;
    /* The renderer still sees the pressed state between the up edge and SYN.
     * Force a cold decode here; it must not change the earlier measurement. */
    lv_img_cache_invalidate_src(&hang_pressed);
    schedule_refresh(&draw_button_area, 1, NULL);
    assert(button_pixel_hash() == pressed_pixels);
    send_event(1020000, EV_SYN, SYN_REPORT, 0);
    dispatch_scheduled();
    expect_button_events("exit image up", &monitor_events, 1, 1, 1);
    schedule_refresh(&draw_button_area, 1, NULL);
    assert(button_pixel_hash() == normal_pixels);
    printf("[R12_TEST] pixels_normal=%08" PRIx32 " pixels_pressed=%08" PRIx32 "\n", normal_pixels, pressed_pixels);
    lv_obj_clean(lv_scr_act()); /* The deferred reporter sees only saved identities. */
    deferred_refresh_report();
    lv_img_cache_invalidate_src(NULL);
}

static void trace_draw_cold(void) { replay_button_image(false); }
static void trace_draw_warm(void) { replay_button_image(true); }

static void render_main_contact(void)
{
    draw_button_contact(1000000, 10);
    schedule_refresh(&draw_button_area, 1, NULL);
    printf("[R13_TEST] pixels=%08" PRIx32 "\n", button_pixel_hash());
    draw_button_contact(1020000, 0);
    expect_button_events("button main release", &monitor_events, 1, 1, 1);
    deferred_refresh_report();
    lv_img_cache_invalidate_src(NULL);
}

static void trace_main_themed(void)
{
    /* Retain the material button theme and the local styles used by home_btn_create_1. */
    lv_obj_t *button = make_button_scene(false, true);
    lv_obj_add_state(button, LV_STATE_FOCUSED);
    render_main_contact();
}

static const rom_bin_info short_png = {'L', 0, ROM_RES_MONITOR_HOLDUP_FOCUS_PNG, 1};

static lv_res_t reject_slow_header(lv_img_decoder_t *decoder, const void *src, lv_img_header_t *header)
{
    (void)decoder;
    (void)header;
    if (src == &short_png) {
        spend_thread_cpu_us(2000);
        delay_wall_us(4000);
    }
    return LV_RES_INV;
}

static void trace_main_header_failure(void)
{
    lv_obj_t *button = start_button_scene(false);
    lv_img_decoder_t *probe = lv_img_decoder_create();
    assert(probe);
    lv_img_decoder_set_info_cb(probe, reject_slow_header);
    lv_obj_set_style_local_pattern_image(button, LV_OBJ_PART_MAIN, LV_STATE_PRESSED, &short_png);
#if PERF_TRACE_VERBOSE
    monitor_touch_trace_exit_pattern(button, &short_png);
#endif
    render_main_contact();
    lv_img_decoder_delete(probe);
}

static void trace_main_repeat(void)
{
    lv_obj_t *button = start_button_scene(false);
    lv_obj_set_style_local_pattern_repeat(button, LV_OBJ_PART_MAIN, LV_STATE_PRESSED, true);
    lv_obj_set_style_local_pattern_image(button, LV_OBJ_PART_MAIN, LV_STATE_PRESSED, &hang_normal);
    render_main_contact();
}

static void trace_slide_into_exit(void)
{
    start_button_scene(false);
    send_contact(1000000, 10, 906, 510);
    dispatch_scheduled();
    send_position(1010000, 892, 511);
    send_event(1010000, EV_SYN, SYN_REPORT, 0);
    dispatch_scheduled();
    schedule_refresh(&draw_button_area, 1, NULL);
    send_contact(1020000, 0, 893, 512);
    dispatch_scheduled();
    expect_button_events("slide into exit", &monitor_events, 1, 1, 1);
    deferred_refresh_report();
    lv_img_cache_invalidate_src(NULL);
}

static void trace_draw_background(void)
{
    lv_obj_t *button = start_button_scene(false);
    /* The display paints its own PNG at (0,0), under the transparent screen. */
    lv_obj_set_pos(lv_obj_get_parent(button), 5, 6);
    lv_obj_get_coords(button, &draw_button_area);
    lv_disp_set_bg_image(lv_disp_get_default(), &backdrop);
    draw_button_contact(1000000, 10);
    schedule_refresh(&draw_button_area, 1, NULL);
    draw_button_contact(1020000, 0);
    expect_button_events("exit over a display background image", &monitor_events, 1, 1, 1);
    deferred_refresh_report();
    lv_img_cache_invalidate_src(NULL);
}

static void trace_draw_mixed(void)
{
    start_button_scene(true);
    /* An overlapping real object and an outside object reuse the same ROM
     * resource. Their image work must still be attributed to its actual owner. */
    lv_obj_set_style_local_pattern_image(overlapping_icon, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, &hang_normal);
    draw_button_contact(1000000, 10);
    expect_button_events("mixed rectangle down", &monitor_events, 1, 0, 0);
    const lv_area_t corner = {898, 562, 901, 565};
    perf_trace_stamp first = perf_trace_now();
    schedule_refresh(&corner, 1, NULL);
    lv_img_cache_invalidate_src(&hang_pressed);
    const lv_area_t areas[] = {
        {810, 483, 859, 536}, {840, 483, 916, 536}, /* Joined; all six strips straddle the button. */
        {818, 541, 904, 569},                       /* Three wholly contained strips. */
        {100, 40, 129, 69},                        /* A real image outside the button. */
    };
    schedule_refresh(areas, sizeof(areas) / sizeof(areas[0]), NULL);
    assert(flushed_strips == 10 && flushed_pixels == 107 * 54 + 87 * 29 + 30 * 30);
    assert(overlap_calls > 1 && outside_calls == 1);
    printf("[R12_TEST] overlap_main=%u outside_main=%u\n", overlap_calls, outside_calls);
    schedule_refresh(&corner, 1, NULL);
    /* R11's longest whole refresh has no intersection with the button. */
    tail_sleep_us = (unsigned)perf_trace_us(first.wall_ns, perf_trace_now().wall_ns) + 20000;
    schedule_refresh(&areas[3], 1, NULL);
    assert(outside_calls == 2);
    draw_button_contact(1020000, 0);
    expect_button_events("mixed rectangle up", &monitor_events, 1, 1, 1);
    deferred_refresh_report();
    lv_img_cache_invalidate_src(NULL);
}

static void trace_draw_capacity(void)
{
    lv_obj_t *button = start_button_scene(false);
    lv_obj_t *parent = lv_obj_get_parent(button);
    /* Separate real objects drawing the same source fill both bounded tables. */
    for (unsigned i = 0; i < 40; ++i) {
        lv_obj_t *tile = draw_test_object(parent, 100 + i, 5 + 9 * (i % 8), 6 + 9 * (i / 8), 8, 8);
        lv_obj_set_style_local_pattern_image(tile, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, &hang_normal);
    }
    lv_obj_move_foreground(button); /* Its design callback comes after all tiles. */
    draw_button_contact(1000000, 10);
    schedule_refresh(&draw_button_area, 1, NULL);
    assert(flushed_strips == 1 && flushed_pixels == button_width * button_height);
    draw_button_contact(1020000, 0);
    expect_button_events("exit after object and image table overflow", &monitor_events, 1, 1, 1);
    lv_obj_clean(lv_scr_act());
    deferred_refresh_report();
    lv_img_cache_invalidate_src(NULL);
}

int main(int argc, char **argv)
{
    static const struct {
        const char *name;
        void (*run)(void);
    } cases[] = {
        {"queued-tap", queued_tap},
        {"board-batches", board_batches},
        {"partial-frame", partial_frame},
        {"held-drag", held_drag},
        {"gsl-slot-deltas", gsl_slot_deltas},
        {"gsl-separate-slots", gsl_separate_slots},
        {"key-buttons", key_buttons},
        {"double-tap", double_tap},
        {"bounded-burst", bounded_burst},
        {"dropped-frame", dropped_frame},
        {"dropped-release", dropped_release},
        {"dropped-key-release", dropped_key_release},
        {"pressure-only-overrun", pressure_only_overrun},
        {"contact-across-flip", contact_across_flip},
        {"late-delivery-across-flip", late_delivery_across_flip},
        {"realtime-empty-read-flip", realtime_empty_read_flip},
        {"trace-exit", trace_exit},
        {"trace-key-exit", trace_key_exit},
        {"trace-unpaired", trace_unpaired},
        {"trace-held", trace_held},
        {"trace-disabled", trace_disabled},
        {"trace-overflow", trace_overflow},
        {"trace-cancelled", trace_cancelled},
        {"trace-refresh", trace_refresh},
        {"trace-refresh-none", trace_refresh_none},
        {"trace-refresh-empty", trace_refresh_empty},
        {"trace-refresh-capacity", trace_refresh_capacity},
        {"trace-refresh-unrelated", trace_refresh_unrelated},
        {"trace-refresh-cancelled", trace_refresh_cancelled},
        {"trace-draw-cold", trace_draw_cold},
        {"trace-main-themed", trace_main_themed},
        {"trace-main-header-failure", trace_main_header_failure},
        {"trace-main-repeat", trace_main_repeat},
        {"trace-slide-into-exit", trace_slide_into_exit},
        {"trace-draw-warm", trace_draw_warm},
        {"trace-draw-background", trace_draw_background},
        {"trace-draw-mixed", trace_draw_mixed},
        {"trace-draw-capacity", trace_draw_capacity},
    };
    assert(argc == 2);
    for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
        if (strcmp(argv[1], cases[i].name) == 0) {
            if (cases[i].run == realtime_empty_read_flip || cases[i].run == trace_key_exit)
                device_clock = CLOCK_REALTIME;
            pressure_only = cases[i].run == pressure_only_overrun;
            if (cases[i].run == key_buttons || cases[i].run == dropped_key_release ||
                cases[i].run == trace_key_exit || pressure_only)
                has_mt_slots = false;
            setup();
            cases[i].run();
            close(evdev_pipe[0]);
            close(evdev_pipe[1]);
            lv_deinit();
            printf("PASS touch frames %s\n", cases[i].name);
            return EXIT_SUCCESS;
        }
    }
    fprintf(stderr, "Unknown test case: %s\n", argv[1]);
    return EXIT_FAILURE;
}
