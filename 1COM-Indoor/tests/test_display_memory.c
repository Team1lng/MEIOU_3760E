/* Exercise the real display adapter; only board/SDK boundaries are simulated. */
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <errno.h>
#include <limits.h>
#include <fcntl.h>
#include <unistd.h>
#include <sys/ioctl.h>
#include <semaphore.h>
#if PERF_TRACE_VERBOSE
#include <time.h>
static _Thread_local int64_t trace_wall_us, trace_cpu_us;
static _Thread_local int charge_copy;
static _Thread_local int charge_ready;
static _Thread_local unsigned fb_query_us = 30;
static _Thread_local clockid_t unavailable_clock = -1;
static _Thread_local unsigned trace_clock_reads;
static void *display_memcpy(void *dst, const void *src, size_t len)
{
    if (charge_copy) { trace_wall_us += 7; trace_cpu_us += 2; }
    return memcpy(dst, src, len);
}
static int display_clock(clockid_t id, struct timespec *ts)
{
    if (!trace_wall_us) return clock_gettime(id, ts);
    ++trace_clock_reads;
    if (id == unavailable_clock) { errno = EINVAL; return -1; }
    int64_t us = id == CLOCK_THREAD_CPUTIME_ID ? trace_cpu_us : trace_wall_us;
    *ts = (struct timespec){us / 1000000, (us % 1000000) * 1000};
    return 0;
}
#define clock_gettime display_clock
#define memcpy display_memcpy
#endif
/* Interpose only the adapter's device calls. libc and sanitizers keep their own fds. */
#define access display_access
#define open display_open
#define close display_close
#define ioctl display_ioctl
#define usleep display_usleep
#define sem_init display_sem_init
#define sem_destroy display_sem_destroy
#define system display_system
int display_sem_init(sem_t *, int, unsigned int);
int display_sem_destroy(sem_t *);
int display_system(const char *);
int display_access(const char *, int);
int display_open(const char *, int, ...);
int display_close(int);
int display_ioctl(int, unsigned long, ...);
int display_usleep(useconds_t);
#include "../src/lv_drivers/lv_port_disp.c"
#undef access
#undef open
#undef close
#undef ioctl
#undef usleep
#undef sem_init
#undef sem_destroy
#undef system
#if PERF_TRACE_VERBOSE
#undef clock_gettime
#undef memcpy
static bool trace_exit;
static atomic_bool observe_gui_lock;
static sem_t worker_at_gui;
static sem_t fb_in_ioctl, ui_at_lock, fb_finished;
static _Thread_local bool pause_in_ioctl;
static _Thread_local unsigned pending_fb_frames;
static _Thread_local int64_t gui_acquire_us;
bool monitor_exit_trace_pending(void) { return trace_exit; }
static struct monitor_refresh_gui *sampled_gui;
struct monitor_refresh_gui *monitor_refresh_gui_sample(void) { return sampled_gui; }
#endif

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

enum { W = 1024, H = 600, Y_BYTES = W * H, TEST_WALL_BYTES = Y_BYTES * 3 / 2, RGB_BYTES = Y_BYTES * 3 };
static lv_disp_t test_display;
static unsigned int draw_allocs, gui_allocs, wall_allocs, heap_live, dma_live;
static unsigned int largest_dma_request, dma_requests, fake_ms;
static int opens, closes, releases, sends, gets, flushes;
static int open_error, send_error, no_progress, frame_missing, invalid_frame;
static int live_handle = -1;
static int probe_result;
static struct ak_vdec_frame *decoded_override;
static unsigned char fake_rom[512], fake_frame[TEST_WALL_BYTES], raw_frame[TEST_WALL_BYTES];
static unsigned char fake_fb[2][RGB_BYTES], *dma_ptr;
static unsigned int dma_bytes, blits, formats, planar_formats, raw_acquires, raw_releases;
static unsigned int first_strip, last_strip;
static int raw_locked, raw_missing, raw_phys_error, transfer_error, fail_fill;
static int active_fd, maps, sdk_live, tde_live, workers, registrations, sem_live, loads;
static const char *fail = "";
static struct fb_var_screeninfo device_var;
static _Atomic unsigned long panel_busy;
static bool busy_on_put;
static _Atomic unsigned int pending_sleep_us;
static void (*after_gui_unlock)(void);

int display_usleep(useconds_t us) {
    if (scanout_pending) pending_sleep_us = us;
    return usleep(us);
}
int display_access(const char *path, int mode) {
    (void)path; (void)mode; return !strcmp(fail, "modules-missing") ? -1 : 0;
}
int display_system(const char *command) {
    if (strstr(command, "insmod")) loads++;
    return 0;
}
int display_sem_init(sem_t *sem, int shared, unsigned int value) {
    if (!strcmp(fail, "semaphore")) return -1;
    int rc = sem_init(sem, shared, value); if (rc == 0) sem_live++; return rc;
}
int display_sem_destroy(sem_t *sem) {
    CHECK(sem_live == 1); sem_live--; return sem_destroy(sem);
}
int display_open(const char *path, int flags, ...) {
    (void)flags; CHECK(strcmp(path, "/dev/fb0") == 0 && !active_fd);
    if (!strcmp(fail, "fd")) return -1;
    active_fd = 1; return 31;
}
int display_close(int fd) { CHECK(fd == 31 && active_fd); active_fd = 0; return 0; }
int display_ioctl(int fd, unsigned long request, ...)
{
    CHECK(fd == 31 && active_fd);
    va_list ap; va_start(ap, request); void *arg = va_arg(ap, void *); va_end(ap);
    if (request == FBIOGET_FSCREENINFO) {
        if (!strcmp(fail, "fix")) return -1;
        struct fb_fix_screeninfo *fix = arg;
        memset(fix, 0, sizeof(*fix)); fix->smem_start = (uintptr_t)fake_fb;
        fix->line_length = W * 3; fix->reserved[0] = 1;
        fix->smem_len = sizeof(fake_fb) - (!strcmp(fail, "short-fb") ? 1 : 0);
        if (!strcmp(fail, "stride")) fix->line_length++;
        if (!strcmp(fail, "single-page")) fix->reserved[0] = 0;
        if (!strcmp(fail, "bad-fb-phys")) fix->smem_start = ULONG_MAX - 3;
    } else if (request == FBIOGET_VSCREENINFO) {
#if PERF_TRACE_VERBOSE
        if (pause_in_ioctl) {
            pause_in_ioctl = false;
            CHECK(sem_post(&fb_in_ioctl) == 0 && sem_wait(&ui_at_lock) == 0);
        }
        if (trace_wall_us) { trace_wall_us += fb_query_us; trace_cpu_us += 3; }
#endif
        if (!strcmp(fail, "var")) return -1;
        *(struct fb_var_screeninfo *)arg = device_var;
    } else if (request == FBIOPUT_VSCREENINFO) {
#if PERF_TRACE_VERBOSE
        if (trace_wall_us) { trace_wall_us += 10; trace_cpu_us += 1; }
#endif
        if (!strcmp(fail, "put")) return -1;
        if (busy_on_put) panel_busy = 1;
        device_var = *(struct fb_var_screeninfo *)arg;
        CHECK(device_var.reserved[0] <= 1);
        device_var.xres_virtual = W; device_var.yres_virtual = H;
    } else if (request == 0x4680) { /* ak_fb FBIOGET_CUS_LCDBUSY */
        if (!strcmp(fail, "busy-unsupported")) { errno = ENOTTY; return -1; }
        *(unsigned long *)arg = panel_busy;
    } else CHECK(0);
    return 0;
}
void *osal_fb_mmap_viraddr(int len, int fd) {
    CHECK(len == (int)sizeof(fake_fb) && fd == 31);
    if (!strcmp(fail, "map")) return MAP_FAILED;
    maps++; return fake_fb;
}
int osal_fb_munmap_viraddr(void *ptr, int len) {
    CHECK(ptr == fake_fb && len == (int)sizeof(fake_fb) && maps == 1); maps--; return 0;
}
int ak_sdk_init(sdk_run_config *config) {
    (void)config; if (!strcmp(fail, "sdk")) return -1; sdk_live++; return 0;
}
int ak_sdk_exit(void) { CHECK(sdk_live == 1); sdk_live--; return 0; }
int ak_tde_open(void) {
    if (!strcmp(fail, "tde") || (!strcmp(fail, "modules-missing") && loads != 2)) return -1;
    tde_live++; return 0;
}
int ak_tde_close(void) { CHECK(tde_live == 1); tde_live--; return 0; }
int ak_tde_opt_fillrect(struct ak_tde_layer *layer, unsigned int color) {
    if (!strcmp(fail, "initial-clear")) return -1;
    CHECK(layer->format_param == GP_FORMAT_RGB888 && color == 0);
    CHECK(layer->phyaddr == (uintptr_t)fake_fb[0] || layer->phyaddr == (uintptr_t)fake_fb[1]);
    memset((void *)layer->phyaddr, 0, RGB_BYTES); return 0;
}

static int in_dma(unsigned long phys, size_t len)
{
    unsigned long base = (uintptr_t)dma_ptr;
    return dma_ptr && len <= dma_bytes && phys >= base && phys - base <= dma_bytes - len;
}

static void check_rect(struct ak_tde_layer *layer)
{
    CHECK(layer->pos_width >= 18 && layer->pos_height >= 18);
    CHECK(layer->pos_left + layer->pos_width <= layer->width);
    CHECK(layer->pos_top + layer->pos_height <= layer->height);
}

static unsigned int blend(unsigned int fg, unsigned int bg, unsigned int a)
{ return (fg * a + bg * (255 - a) + 127) / 255; }

int ak_tde_opt_blit(struct ak_tde_layer *src, struct ak_tde_layer *dst)
{
    check_rect(src); check_rect(dst); blits++;
    CHECK(src->format_param == GP_FORMAT_ARGB8888 && dst->format_param == GP_FORMAT_RGB888);
    CHECK(in_dma(src->phyaddr, src->width * src->height * 4U));
    CHECK(in_dma(dst->phyaddr, dst->width * dst->height * 3U) ||
          dst->phyaddr == (uintptr_t)fake_fb[0] || dst->phyaddr == (uintptr_t)fake_fb[1]);
    CHECK(src->pos_width == dst->pos_width && src->pos_height == dst->pos_height);
    if (transfer_error) return -1;
    for (int y = 0; y < src->pos_height; y++) for (int x = 0; x < src->pos_width; x++) {
        unsigned char *s = (unsigned char *)src->phyaddr +
            ((src->pos_top + y) * src->width + src->pos_left + x) * 4;
        unsigned char *d = (unsigned char *)dst->phyaddr +
            ((dst->pos_top + y) * dst->width + dst->pos_left + x) * 3;
        for (int k = 0; k < 3; k++) d[k] = blend(s[k], d[k], s[3]);
    }
    return 0;
}

/* Expose Y, U and V as distinct output bytes, so the test detects wrong planes,
 * UV order, row pitch, stripe height or fb selection independently of colorimetry. */
int ak_tde_opt_format(struct ak_tde_layer *src, struct ak_tde_layer *dst)
{
    check_rect(src); check_rect(dst); formats++;
    CHECK(dst->format_param == GP_FORMAT_RGB888 && (dst->phyaddr == (uintptr_t)fake_fb[0] ||
                                                     dst->phyaddr == (uintptr_t)fake_fb[1]));
    CHECK(dst->pos_width == src->pos_width && dst->pos_height == src->pos_height);
    size_t n = src->width * src->height;
    unsigned char *s = (unsigned char *)src->phyaddr;
    if (src->format_param == GP_FORMAT_YUV420P) {
        CHECK(raw_locked && s == raw_frame && src->pos_width == W && src->pos_height == H);
        planar_formats++;
    } else {
        CHECK(src->format_param == GP_FORMAT_YUV420SP && in_dma(src->phyaddr, n * 3 / 2));
        if (!first_strip) first_strip = src->pos_height;
        last_strip = src->pos_height;
    }
    if (transfer_error) return -1;
    for (int y = 0; y < src->pos_height; y++) for (int x = 0; x < src->pos_width; x++) {
        int sy = src->pos_top + y, sx = src->pos_left + x;
        size_t c = (sy / 2) * (src->width / 2) + sx / 2;
        unsigned char *d = (unsigned char *)dst->phyaddr + ((y + dst->pos_top) * dst->width + x + dst->pos_left) * 3;
        d[0] = s[sy * src->width + sx];
        d[1] = s[n + (src->format_param == GP_FORMAT_YUV420P ? c : 2 * c)];
        d[2] = s[n + (src->format_param == GP_FORMAT_YUV420P ? n / 4 + c : 2 * c + 1)];
    }
    return 0;
}
long ak_get_os_timestamp(void) { return fake_ms; }
unsigned long long os_get_ms(void) { return fake_ms; }
void ak_sleep_ms(const int ms) { fake_ms += ms; }
void *ak_mem_alloc_(int module, unsigned int size, const char *func, long time)
{
    (void)module; (void)func; (void)time;
    if (size == W * 128U * 4) { draw_allocs++; if (!strcmp(fail, "draw-heap")) return NULL; }
    if (size == Y_BYTES * 4U) { gui_allocs++; if (!strcmp(fail, "gui-heap")) return NULL; }
    if (size == TEST_WALL_BYTES) { wall_allocs++; if (!strcmp(fail, "wall-heap")) return NULL; }
    void *p = malloc(size); CHECK(p); memset(p, 0xcc, size); heap_live++; return p;
}
void *ak_mem_dma_alloc_(int module, unsigned int size, const char *func, long time)
{
    (void)module; (void)func; (void)time; dma_requests++;
    if (size > largest_dma_request) largest_dma_request = size;
    if (!strcmp(fail, "dma")) return NULL;
    CHECK(!dma_ptr); dma_ptr = malloc(size); CHECK(dma_ptr); dma_live++; dma_bytes = size; return dma_ptr;
}
int ak_mem_dma_vaddr2paddr(void *addr, unsigned long *phys) {
    CHECK(addr && (addr == dma_ptr || addr == raw_frame));
    if (!strcmp(fail, "phys") || (addr == raw_frame && raw_phys_error)) return -1;
    *phys = !strcmp(fail, "zero-phys") ? 0 : (uintptr_t)addr; return 0;
}
int ak_mem_dma_get_reserved_size(unsigned long *size) { *size = 16U * 1024 * 1024; return 0; }
int ak_mem_free(void *addr) { CHECK(addr && heap_live); heap_live--; free(addr); return 0; }
int ak_mem_dma_free(void *addr) { CHECK(addr == dma_ptr && dma_live); dma_live--; free(addr); dma_ptr = NULL; return 0; }
int ak_thread_mutex_lock(ak_mutex_t *mutex) {
#if PERF_TRACE_VERBOSE
    if (mutex == &gui_buffer_mutex && atomic_exchange(&observe_gui_lock, false))
        sem_post(&worker_at_gui);
    if (mutex == &gui_buffer_mutex && gui_acquire_us) {
        if (pending_fb_frames) CHECK(sem_post(&ui_at_lock) == 0);
        if (pending_fb_frames > 1) CHECK(sem_wait(&fb_finished) == 0);
        int result = pthread_mutex_lock(mutex);
        trace_wall_us = gui_acquire_us;
        trace_cpu_us += 3;
        gui_acquire_us = 0;
        pending_fb_frames = 0;
        return result;
    }
#endif
    return pthread_mutex_lock(mutex);
}
int ak_thread_mutex_unlock(ak_mutex_t *mutex) {
    int rc = pthread_mutex_unlock(mutex);
    if (rc == 0 && mutex == &gui_buffer_mutex && after_gui_unlock) {
        void (*callback)(void) = after_gui_unlock;
        after_gui_unlock = NULL;
        callback();
    }
    return rc;
}
int ak_thread_create(ak_pthread_t *id, thread_func fn, void *arg, int stack, int priority)
{
    (void)stack; (void)priority;
    if (!strcmp(fail, "thread")) return -1;
    if (!strcmp(fail, "register")) CHECK(pthread_create(id, NULL, fn, arg) == 0);
    workers++; return 0;
}
int ak_thread_join(ak_pthread_t id) {
    CHECK(!strcmp(fail, "register") && workers == 1);
    CHECK(pthread_join(id, NULL) == 0); workers--; return 0;
}
void ak_thread_exit(void) {}
unsigned char *video_raw_acquire_frame(void) {
    CHECK(!raw_locked); raw_acquires++;
    if (raw_missing) return NULL;
    raw_locked = 1; return raw_frame;
}
void video_raw_release(void) { CHECK(raw_locked); raw_locked = 0; raw_releases++; }
bool video_yuv420_fill(unsigned char *p, enum ak_gp_format fmt, unsigned color, int x,int y,int w,int h) {
    CHECK(fmt == GP_FORMAT_YUV420SP && p == system_bg_addres && p != dma_ptr);
    if (fail_fill) return false;
    CHECK(x == 0 && y == 0 && w == W && h == H);
    memset(p, color & 255, Y_BYTES); memset(p + Y_BYTES, 0x7b, Y_BYTES / 2); return true;
}
void lv_disp_drv_init(lv_disp_drv_t *drv) { memset(drv, 0, sizeof(*drv)); }
void lv_disp_buf_init(lv_disp_buf_t *buf, void *first, void *second, uint32_t pixels)
{ memset(buf, 0, sizeof(*buf)); buf->buf1 = first; buf->buf2 = second; buf->buf_act = first; buf->size = pixels; }
lv_disp_t *lv_disp_drv_register(lv_disp_drv_t *drv) { if (!strcmp(fail, "register")) return NULL; registrations++; test_display.driver = *drv; return &test_display; }
bool lv_disp_flush_is_last(lv_disp_drv_t *drv) { return drv->buffer->flushing_last; }
void lv_disp_flush_ready(lv_disp_drv_t *drv) {
#if PERF_TRACE_VERBOSE
    if (charge_ready) {
        trace_wall_us += 3; trace_cpu_us += 1;
#if LV_COLOR_SCREEN_TRANSP
        if (drv->screen_transp && drv->buffer->buf_act) {
            memset(drv->buffer->buf_act, 0, drv->buffer->size * sizeof(lv_color32_t));
            trace_wall_us += 11; trace_cpu_us += 4;
        }
#endif
    }
#endif
    drv->buffer->flushing = 0; flushes++;
}
const unsigned char *get_rom_bin_base(void) { return fake_rom; }
unsigned int get_rom_bin_size(void) { return sizeof(fake_rom); }
int ak_vdec_open(const struct ak_vdec_param *param, int *handle)
{
    (void)param; opens++;
    if (open_error) return -1;
    CHECK(live_handle == -1); *handle = live_handle = 7; return 0;
}
int ak_vdec_close(int handle) { CHECK(handle == live_handle); closes++; live_handle = -1; return 0; }
int ak_vdec_clear_buff(int handle) { CHECK(handle == live_handle && handle >= 0); return 0; }
int ak_vdec_end_stream(int handle) { CHECK(handle == live_handle && handle >= 0); return 0; }
int ak_vdec_send_stream(int handle, const unsigned char *data, unsigned int len, enum block_mode mode, int *count)
{
    (void)data; (void)mode;
    CHECK(handle == live_handle && handle >= 0);
    CHECK(++sends <= 2000); /* Watchdog catches unbounded nonblocking retries. */
    *count = no_progress || send_error ? 0 : (int)len;
    return send_error ? -1 : 0;
}
int ak_vdec_get_frame(int handle, struct ak_vdec_frame *frame)
{
    CHECK(handle == live_handle && handle >= 0); CHECK(++gets <= 2000);
    if (frame_missing) return -1;
    if (decoded_override) { *frame = *decoded_override; return 0; }
    frame->width = frame->frame_obj.data.pitch_width = LV_HOR_RES_MAX;
    frame->height = frame->frame_obj.data.pitch_height = LV_VER_RES_MAX;
    frame->data_type = AK_YUV420SP;
    frame->frame_obj.data.data_size = invalid_frame ? 0 : sizeof(fake_frame);
    frame->frame_obj.data.data = fake_frame; return 0;
}
int ak_vdec_release_frame(int handle, struct ak_vdec_frame *frame)
{ (void)frame; CHECK(handle == live_handle && handle >= 0); releases++; return 0; }
int ak_vdec_get_decode_finish(int handle, int *finished)
{ CHECK(handle == live_handle && handle >= 0); *finished = 1; return 0; }

static void test_draw_buffer(void)
{
    CHECK(lv_port_disp_init());
    CHECK(dma_requests == 1 && largest_dma_request <= 64U * 1024U);
    CHECK(draw_allocs == 1 && gui_allocs == 1 && wall_allocs == 0);
    CHECK(test_display.driver.buffer->size == 1024U * 128U);
    CHECK(test_display.driver.hor_res == 1024 && test_display.driver.ver_res == 600);

}

static void *probe_gui_lock(void *unused)
{
    (void)unused;
    probe_result = pthread_mutex_trylock(&gui_buffer_mutex);
    if (probe_result == 0) pthread_mutex_unlock(&gui_buffer_mutex);
    return NULL;
}

static void check_gui_lock(int expected)
{
    pthread_t thread;
    CHECK(pthread_create(&thread, NULL, probe_gui_lock, NULL) == 0);
    CHECK(pthread_join(thread, NULL) == 0);
    CHECK(probe_result == expected);
}

static void test_chunk_copy(void)
{
    enum { W = 7, H = 3 };
    lv_color_t pixels[W * H];
    unsigned char old_buffer[sizeof(pixels)]; memset(old_buffer, 0xee, sizeof(old_buffer));
    for (unsigned i = 0; i < W * H; i++) pixels[i].full = 0xff102030U + i;
    lv_gui_addres = old_buffer;
    gui_buffer = calloc(LV_HOR_RES_MAX * LV_VER_RES_MAX, sizeof(lv_color_t));
    CHECK(gui_buffer != NULL);
    sem_init(&lv_fb_sem_t, 0, 0);
    lv_disp_buf_t buf = {0}; lv_disp_drv_t drv = {0}; drv.buffer = &buf;
    lv_area_t area = {17, 135, 17 + W - 1, 135 + H - 1};
    disp_flush(&drv, &area, pixels);
    for (int row = 0; row < H; row++)
        CHECK(memcmp(gui_buffer + ((area.y1 + row) * LV_HOR_RES_MAX + area.x1) * 4,
                     pixels + row * W, W * 4) == 0);
    CHECK(gui_buffer[(area.y1 * LV_HOR_RES_MAX + area.x1 - 1) * 4] == 0);
    int pending = -1; sem_getvalue(&lv_fb_sem_t, &pending); CHECK(pending == 0);
    check_gui_lock(EBUSY);
    buf.flushing_last = 1; disp_flush(&drv, &area, pixels);
    sem_getvalue(&lv_fb_sem_t, &pending); CHECK(pending == 1 && flushes == 2);
    check_gui_lock(0);
    lv_area_t clipped = {-2, -1, W - 3, H - 2};
    disp_flush(&drv, &clipped, pixels);
    CHECK(memcmp(gui_buffer, pixels + W + 2, (W-2) * sizeof(*pixels)) == 0);
    CHECK(memcmp(gui_buffer + LV_HOR_RES_MAX * sizeof(*pixels), pixels + 2*W + 2,
                 (W-2) * sizeof(*pixels)) == 0);
    disp_flush(&drv, NULL, NULL); check_gui_lock(0);
    sem_destroy(&lv_fb_sem_t); free(gui_buffer);
}

static void test_full_refresh(void)
{
    lv_color_t *strip = calloc(1024 * 128, sizeof(*strip));
    gui_buffer = calloc(1024 * 600, sizeof(lv_color_t));
    CHECK(strip != NULL && gui_buffer != NULL);
    sem_init(&lv_fb_sem_t, 0, 0);
    lv_disp_buf_t buf = {0}; lv_disp_drv_t drv = {0}; drv.buffer = &buf;
    for (int y = 0; y < 600; y += 128) {
        int height = 600 - y < 128 ? 600 - y : 128;
        for (int row = 0; row < height; row++)
            for (int x = 0; x < 1024; x++) strip[row * 1024 + x].full = 0xff000000U | ((y + row) * 1024 + x);
        lv_area_t area = {0, y, 1023, y + height - 1};
        buf.flushing_last = y + height == 600;
        disp_flush(&drv, &area, strip);
        check_gui_lock(buf.flushing_last ? 0 : EBUSY);
    }
    const lv_color_t *composed = (const lv_color_t *)gui_buffer;
    for (unsigned i = 0; i < 1024 * 600; i++) CHECK(composed[i].full == (0xff000000U | i));
    int pending = -1; sem_getvalue(&lv_fb_sem_t, &pending); CHECK(pending == 1 && flushes == 5);
    screen_force_refresh(); screen_force_refresh();
    sem_getvalue(&lv_fb_sem_t, &pending); CHECK(pending == 1);
    sem_destroy(&lv_fb_sem_t); free(gui_buffer); free(strip);
}

static void flush_next_layout(void)
{
    lv_disp_buf_t buf = {.flushing_last = 1};
    lv_disp_drv_t drv = {.buffer = &buf};
    lv_area_t area = {0, 0, 0, 0};
    lv_color_t pixel = {.full = 0xff008800U};
    disp_mark_layout_switched(fake_ms);
    disp_flush(&drv, &area, &pixel);
}

#if PERF_TRACE_VERBOSE
static struct monitor_refresh_gui empty_gui_sample(void)
{
    return (struct monitor_refresh_gui){.wait_start = {-1, -1}, .acquired = {-1, -1},
                                        .worker_start = {-1, -1}, .worker_end = {-1, -1}};
}

static void test_gui_copy_timing(void)
{
    CHECK(lv_port_disp_init());
    monitor_refresh_watch_workers(true);
    lv_disp_drv_t *drv = &test_display.driver;
    lv_color_t pixels[15] = {0};
    lv_area_t outside = {-5, 0, -1, 2}, clipped = {-2, -1, 2, 1}, line = {16, 7, 19, 7};
    struct monitor_refresh_gui gui = empty_gui_sample();
    sampled_gui = &gui;
    charge_copy = 1;
    trace_wall_us = 100; trace_cpu_us = 10;
    drv->flush_cb(drv, NULL, NULL);
    drv->flush_cb(drv, &outside, pixels);
    CHECK(gui.wait_start.wall_ns == -1 && gui.copied_strips == 0);

    trace_wall_us = 200; trace_cpu_us = 20;
    drv->flush_cb(drv, &clipped, pixels); /* Two copied rows, three visible pixels in each. */
    trace_wall_us = 300; trace_cpu_us = 60;
    drv->buffer->flushing_last = 1;
    drv->flush_cb(drv, &line, pixels); /* Four more pixels in one row. */
    CHECK(gui.wait_start.wall_ns == 200000 && gui.acquired.wall_ns == 200000);
    CHECK(gui.wait_start.cpu_ns == 20000 && gui.acquired.cpu_ns == 20000);
    CHECK(gui.copy.wall_ns == 21000 && gui.copy.cpu_ns == 6000);
    CHECK(gui.copied_strips == 2 && gui.copied_pixels == 10);

    sampled_gui = NULL;
    drv->flush_cb(drv, &line, pixels);
    CHECK(gui.copied_strips == 2 && gui.copy.wall_ns == 21000);

    /* A sample armed after another strip acquired GUI cannot reconstruct that wait. */
    drv->buffer->flushing_last = 0;
    drv->flush_cb(drv, &line, pixels);
    gui = empty_gui_sample();
    sampled_gui = &gui;
    drv->buffer->flushing_last = 1;
    drv->flush_cb(drv, &line, pixels);
    CHECK(gui.wait_start.wall_ns < 0 && gui.acquired.wall_ns < 0 && gui.truncated);
    CHECK(gui.copied_strips == 1 && gui.copied_pixels == 4);
    sampled_gui = NULL;
}

struct worker_replay { int64_t first_us; unsigned frames; };

static void *run_gui_worker(void *arg)
{
    struct worker_replay *replay = arg;
    const bool submit_succeeds = strcmp(fail, "put") != 0;
    /* A completed, disjoint hold precedes the frame already in progress at touch. */
    trace_wall_us = replay->first_us - 100; trace_cpu_us = 1;
    CHECK(refresh_frame() == submit_succeeds);
    for (unsigned i = 0; i < replay->frames; ++i) {
        static const unsigned query_times[] = {35, 30, 5};
        fb_query_us = i < 3 ? query_times[i] : 30;
        trace_wall_us = replay->first_us + 50 * i;
        trace_cpu_us = 10 + 10 * i;
        pause_in_ioctl = i == 0;
        CHECK(refresh_frame() == submit_succeeds);
    }
    if (replay->frames > 1) CHECK(sem_post(&fb_finished) == 0);
    return NULL;
}

static void flush_test_pixel(void)
{
    lv_disp_drv_t *drv = &test_display.driver;
    drv->buffer->flushing_last = 1;
    lv_area_t area = {0, 0, 0, 0};
    lv_color_t pixel = {.full = 0xffff0000U};
    drv->flush_cb(drv, &area, &pixel);
}

static void test_gui_ready_timing(void)
{
    CHECK(lv_port_disp_init());
    monitor_refresh_watch_workers(true);
    lv_disp_drv_t *drv = &test_display.driver;
    struct monitor_refresh_gui gui = empty_gui_sample();
    sampled_gui = &gui;
    trace_wall_us = 100; trace_cpu_us = 10;
    charge_copy = charge_ready = 1;
#if LV_COLOR_SCREEN_TRANSP
    drv->screen_transp = 1;
    lv_color32_t *draw = drv->buffer->buf_act;
    memset(draw, 0xa5, drv->buffer->size * sizeof(*draw));
#endif
    drv->flush_cb(drv, NULL, NULL); /* Ready still runs for a discarded strip. */
    CHECK(gui.wait_start.wall_ns == -1 && gui.copied_strips == 0);
    flush_test_pixel();
    CHECK(gui.copy.wall_ns == 7000 && gui.copy.cpu_ns == 2000 && gui.copied_pixels == 1);
#if LV_COLOR_SCREEN_TRANSP
    CHECK(gui.ready.wall_ns == 28000 && gui.ready.cpu_ns == 10000);
    CHECK(gui.cleared_bytes == 1048576 && !draw[0].full && !draw[drv->buffer->size - 1].full);
    drv->screen_transp = 0;
    flush_test_pixel();
    CHECK(gui.ready.wall_ns == 31000 && gui.ready.cpu_ns == 11000 && gui.cleared_bytes == 1048576);
    drv->screen_transp = 1;
    drv->buffer->size = 5;
    draw[4].full = draw[5].full = 0xffffffffU;
    flush_test_pixel();
    CHECK(!draw[4].full && draw[5].full == 0xffffffffU);
    CHECK(gui.cleared_bytes == 1048596 && gui.ready.wall_ns == 45000 && gui.ready.cpu_ns == 16000);
    gui.cleared_bytes = ULLONG_MAX - 8;
    flush_test_pixel();
    CHECK(gui.cleared_bytes == ULLONG_MAX);
#else
    CHECK(gui.ready.wall_ns == 6000 && gui.ready.cpu_ns == 2000 && gui.cleared_bytes == 0);
#endif
    sampled_gui = NULL;
    perf_trace_stamp before = gui.ready;
    flush_test_pixel();
    CHECK(gui.ready.wall_ns == before.wall_ns && gui.ready.cpu_ns == before.cpu_ns);
}

static struct monitor_refresh_gui replay_gui_wait(int64_t first_us, unsigned frames, bool watch_before)
{
    struct worker_replay replay = {first_us, frames};
    monitor_refresh_watch_workers(watch_before);
    CHECK(sem_init(&fb_in_ioctl, 0, 0) == 0 && sem_init(&ui_at_lock, 0, 0) == 0);
    CHECK(sem_init(&fb_finished, 0, 0) == 0);
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, run_gui_worker, &replay) == 0);
    CHECK(sem_wait(&fb_in_ioctl) == 0); /* Worker already owns GUI before the UI input. */
    monitor_refresh_watch_workers(true);
    struct monitor_refresh_gui gui = empty_gui_sample();
    sampled_gui = &gui;
    trace_wall_us = first_us + 15; trace_cpu_us = 500;
    gui_acquire_us = first_us + 50 * frames + 5;
    pending_fb_frames = frames; /* Model descheduling across several worker acquisitions. */
    flush_test_pixel();
    sampled_gui = NULL;
    CHECK(pthread_join(worker, NULL) == 0);
    CHECK(sem_destroy(&fb_in_ioctl) == 0 && sem_destroy(&ui_at_lock) == 0);
    CHECK(sem_destroy(&fb_finished) == 0);
    return gui;
}

static void test_gui_worker_wait(void)
{
    CHECK(lv_port_disp_init());
    struct monitor_refresh_gui gui = replay_gui_wait(1000, 3, true);
    CHECK(gui.wait_start.wall_ns == 1015000 && gui.acquired.wall_ns == 1155000);
    CHECK(gui.wait_start.cpu_ns == 500000 && gui.acquired.cpu_ns == 503000);
    /* The first full hold is longest, the middle one overlaps the wait longest. */
    CHECK(gui.holds == 3 && gui.overlap_ns == 85000 && !gui.truncated);
    CHECK(gui.worker_start.wall_ns == 1050000 && gui.worker_end.wall_ns == 1090000);
    CHECK(gui.worker_start.cpu_ns == 20000 && gui.worker_end.cpu_ns == 24000);
    CHECK(gui.copy.wall_ns == 0 && gui.copy.cpu_ns == 0);

    fail = "put";
    gui = replay_gui_wait(2000, 1, true); /* A failed PUT still held the mutex. */
    CHECK(gui.holds == 1 && gui.overlap_ns == 30000 && !gui.truncated);
    CHECK(gui.worker_start.wall_ns == 2000000 && gui.worker_end.wall_ns == 2045000);
}

static void test_gui_history_limits(void)
{
    CHECK(lv_port_disp_init());
    struct monitor_refresh_gui gui = replay_gui_wait(1000, 1, false);
    CHECK(gui.truncated && !gui.holds && !gui.overlap_ns);
    CHECK(gui.worker_start.wall_ns == -1 && gui.worker_end.wall_ns == -1);

    gui = replay_gui_wait(2000, 32, true);
    CHECK(gui.truncated && gui.holds > 0 && gui.holds < 32);
    CHECK(gui.overlap_ns == 40000 * gui.holds); /* Each retained worker took 40 us. */

    gui = empty_gui_sample();
    sampled_gui = &gui;
    trace_wall_us = 4000; gui_acquire_us = 4020;
    flush_test_pixel(); /* All workers and evictions finished before this wait. */
    CHECK(gui.holds == 0 && gui.overlap_ns == 0 && !gui.truncated);
    CHECK(gui.worker_start.wall_ns == -1 && gui.worker_end.wall_ns == -1);

    charge_copy = 1;
    gui = empty_gui_sample();
    unavailable_clock = CLOCK_MONOTONIC;
    flush_test_pixel();
    CHECK(gui.wait_start.wall_ns == -1 && gui.acquired.wall_ns == -1 && gui.truncated);
    CHECK(gui.copy.wall_ns == -1 && gui.copy.cpu_ns == 2000 && gui.copied_strips == 1);

    gui = empty_gui_sample();
    unavailable_clock = CLOCK_THREAD_CPUTIME_ID;
    flush_test_pixel();
    CHECK(gui.wait_start.cpu_ns == -1 && gui.acquired.cpu_ns == -1);
    CHECK(gui.copy.wall_ns == 7000 && gui.copy.cpu_ns == -1 && !gui.truncated);

    sampled_gui = NULL;
    unavailable_clock = -1;
    monitor_refresh_watch_workers(false);
    unsigned reads = trace_clock_reads;
    CHECK(refresh_frame());
    flush_test_pixel();
    CHECK(trace_clock_reads == reads);
}

static void test_frame_timing(void)
{
    CHECK(lv_port_disp_init());
    lv_disp_drv_t *drv = &test_display.driver;
    lv_area_t pixel_area = {0, 0, 0, 0};
    lv_color_t pixel = {.full = 0xffffffffU};
    const perf_trace_stamp callback = {900000, 50000};
    drv->buffer->flushing_last = 1;

    /* Same millisecond, two pages. Discard a completed flush without a PUT. */
    trace_exit = true;
    flush_next_layout();
    trace_exit = false;
    flush_next_layout();
    CHECK(refresh_frame());
    monitor_frame_trace_report(callback);

    trace_exit = true;
    trace_wall_us = 1000; trace_cpu_us = 100;
    disp_mark_layout_switched(fake_ms);
    trace_wall_us = 1100; trace_cpu_us = 105;
    monitor_frame_trace_render_start(drv);
    trace_wall_us = 1400; trace_cpu_us = 130;
    disp_flush(drv, &pixel_area, &pixel);
    fail = "put";
    CHECK(!refresh_frame());
    monitor_frame_trace_report(callback);
    fail = "";
    /* The successful attempt runs on a thread with a different CPU clock. */
    trace_wall_us = 1500; trace_cpu_us = 10;
    CHECK(refresh_frame());
    puts("FIRST_R9_SUBMISSION");
    monitor_frame_trace_report(callback);
    monitor_frame_trace_report(callback);
    trace_wall_us = 0;

    /* A queued wake can start composition before LVGL finishes its last
     * strip. The cross-thread handoff ends when the GUI lock is acquired. */
    perf_trace_stamp concurrent_callback = perf_trace_now();
    disp_mark_layout_switched(fake_ms);
    monitor_frame_trace_render_start(drv);
    drv->buffer->flushing_last = 0;
    disp_flush(drv, &pixel_area, &pixel);
    CHECK(sem_init(&worker_at_gui, 0, 0) == 0);
    atomic_store(&observe_gui_lock, true);
    screen_force_refresh();
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, platform_refresh_screen_task, NULL) == 0);
    CHECK(sem_wait(&worker_at_gui) == 0);
    drv->buffer->flushing_last = 1;
    disp_flush(drv, &pixel_area, &pixel);
    while (!disp_layout_first_flip_done()) usleep(100);
    puts("R9_OVERLAPPING_WORKER");
    monitor_frame_trace_report(concurrent_callback);
    ak_thread_mutex_lock(&composition_mutex);
    refresh_stop = true;
    ak_thread_mutex_unlock(&composition_mutex);
    sem_post(&lv_fb_sem_t);
    CHECK(pthread_join(worker, NULL) == 0);
    sem_destroy(&worker_at_gui);
}
#endif

static void test_layout_first_flip(void)
{
    lv_disp_buf_t buf = {0};
    lv_disp_drv_t drv = {.buffer = &buf};
    lv_area_t area = {0, 0, 0, 0};
    lv_color_t pixel = {.full = 0xffffffffU};
    CHECK(lv_port_disp_init());
    lv_area_t region = {0, 0, 1, 1}; /* The compositor uses exclusive right/bottom. */
    gui_draw_area_set(&region, 1);
    CHECK(!disp_layout_first_flip_done());
    CHECK(disp_layout_first_flip_us(CLOCK_MONOTONIC) == 0);
    disp_mark_layout_switched(fake_ms);
    CHECK(refresh_frame() && !disp_layout_first_flip_done()); /* Old buffer. */
    CHECK(disp_layout_first_flip_us(CLOCK_MONOTONIC) == -1);
    buf.flushing_last = 1;
    disp_flush(&drv, NULL, NULL);
    CHECK(refresh_frame() && !disp_layout_first_flip_done()); /* No new pixels. */

    buf.flushing_last = 0;
    disp_flush(&drv, &area, &pixel);
    CHECK(!disp_layout_first_flip_done()); /* The GUI mutex is held between strips. */
    buf.flushing_last = 1;
    disp_flush(&drv, &area, &pixel);
    fail = "put";
    CHECK(!refresh_frame() && !disp_layout_first_flip_done());
    CHECK(disp_layout_first_flip_us(CLOCK_REALTIME) == -1);
    fail = "";
    int64_t earliest_mono = clock_us(CLOCK_MONOTONIC), earliest_real = clock_us(CLOCK_REALTIME);
    panel_busy = 1;
    CHECK(refresh_frame() && disp_layout_first_flip_done());
    CHECK(disp_layout_first_flip_us(CLOCK_MONOTONIC) == -1);
    panel_busy = 0;
    check_first_scanout(); /* No intervening flush, refresh or touch. */
    int64_t first = disp_layout_first_flip_us(CLOCK_MONOTONIC);
    CHECK(first >= earliest_mono && first <= clock_us(CLOCK_MONOTONIC));
    CHECK(disp_layout_first_flip_us(CLOCK_REALTIME) >= earliest_real);
    CHECK(disp_layout_first_flip_us(CLOCK_REALTIME) <= clock_us(CLOCK_REALTIME));
    CHECK(fake_fb[device_var.reserved[0]][0] == 0xff);
    CHECK(refresh_frame() && disp_layout_first_flip_done());
    CHECK(disp_layout_first_flip_us(CLOCK_MONOTONIC) == first);

    /* The next PUT resets busy. Observe the previous frame's completion
     * before resubmitting during continuous refresh. */
    flush_next_layout();
    busy_on_put = true;
    CHECK(refresh_frame() && disp_layout_first_flip_us(CLOCK_MONOTONIC) == -1);
    panel_busy = 0;
    CHECK(refresh_frame() && panel_busy && disp_layout_first_flip_us(CLOCK_MONOTONIC) > 0);
    busy_on_put = false;

    flush_next_layout();
    panel_busy = 1;
    CHECK(refresh_frame() && disp_layout_first_flip_done());
    flush_next_layout();
    panel_busy = 0;
    check_first_scanout(); /* The previous submission just reached the panel. */
    CHECK(disp_layout_first_flip_us(CLOCK_MONOTONIC) == -1);
    fail = "busy-unsupported";
    CHECK(refresh_frame() && disp_layout_first_flip_us(CLOCK_MONOTONIC) > 0);
    fail = "";

    disp_mark_layout_switched(fake_ms); /* Two switches in the same millisecond. */
    disp_flush(&drv, &area, &pixel);
    disp_mark_layout_switched(fake_ms);
    CHECK(refresh_frame() && !disp_layout_first_flip_done());
    disp_flush(&drv, &area, &pixel);
    CHECK(refresh_frame() && disp_layout_first_flip_done());

    /* The UI can complete another page's flush as soon as the renderer drops
     * the GUI mutex, even before the old refresh_frame() returns. */
    flush_next_layout();
    after_gui_unlock = flush_next_layout;
    CHECK(refresh_frame() && !disp_layout_first_flip_done());
    CHECK(disp_layout_first_flip_us(CLOCK_MONOTONIC) == -1);
    CHECK(refresh_frame() && disp_layout_first_flip_done());

    /* The production worker must notice the IRQ on a static page, even with
     * no second redraw or input read to wake it. */
    flush_next_layout();
    panel_busy = 1;
    pthread_t worker;
    CHECK(pthread_create(&worker, NULL, platform_refresh_screen_task, NULL) == 0);
    int64_t deadline = clock_us(CLOCK_MONOTONIC) + 1000000;
    while (!pending_sleep_us && clock_us(CLOCK_MONOTONIC) < deadline)
        usleep(1000);
    CHECK(disp_layout_first_flip_done() && disp_layout_first_flip_us(CLOCK_MONOTONIC) == -1);
    CHECK(pending_sleep_us > 0 && pending_sleep_us < 10000);
    panel_busy = 0;
    while (disp_layout_first_flip_us(CLOCK_MONOTONIC) < 0 && clock_us(CLOCK_MONOTONIC) < deadline)
        usleep(1000);
    CHECK(disp_layout_first_flip_us(CLOCK_MONOTONIC) > 0);
    ak_thread_mutex_lock(&composition_mutex);
    refresh_stop = true;
    ak_thread_mutex_unlock(&composition_mutex);
    sem_post(&lv_fb_sem_t);
    CHECK(pthread_join(worker, NULL) == 0);
}

static void test_background(const char *mode)
{
    rom_bin_info info = {0}; info.offset = 0; info.size = sizeof(fake_rom);
    open_error = strcmp(mode, "open-failure") == 0;
    send_error = strcmp(mode, "send-failure") == 0;
    no_progress = strcmp(mode, "send-stall") == 0;
    frame_missing = strcmp(mode, "frame-timeout") == 0;
    int wall_failure = strcmp(mode, "wall-heap-failure") == 0;
    if (wall_failure) fail = "wall-heap";
    invalid_frame = strcmp(mode, "copy-failure") == 0;
    for (size_t i = 0; i < sizeof(fake_frame); ++i) fake_frame[i] = (i + i / W) % 241;
    bool loaded = system_bg_resource_load(&info);
    CHECK(loaded == !(open_error || send_error || no_progress || frame_missing || wall_failure || invalid_frame));
    CHECK(opens == 1 && closes == !open_error && live_handle == -1);
    CHECK(releases == !(open_error || send_error || no_progress || frame_missing));
    if (open_error) CHECK(sends == 0 && gets == 0);
    if (no_progress || frame_missing) CHECK(fake_ms <= 1500);
    if (!(open_error || send_error || no_progress || frame_missing || wall_failure || invalid_frame)) {
        CHECK(memcmp(system_bg_addres, fake_frame, TEST_WALL_BYTES) == 0);
        CHECK(system_bg_resource_load(&info));
        CHECK(opens == 2 && closes == 2 && releases == 2 && live_handle == -1);
    }
    free(system_bg_addres);
}

static void test_init_failures(void)
{
    static const char *cases[] = {"sdk", "tde", "fd", "fix", "var", "put", "short-fb", "stride",
        "single-page", "bad-fb-phys", "semaphore", "map", "initial-clear", "gui-heap", "draw-heap", "dma", "phys", "zero-phys", "thread", "register"};
    for (size_t i = 0; i < sizeof(cases)/sizeof(cases[0]); i++) {
        fail = cases[i];
        CHECK(!lv_port_disp_init());
        CHECK(!active_fd && !maps && !sdk_live && !tde_live && !workers && !registrations);
        CHECK(!heap_live && !dma_live && !sem_live);
    }
    fail = "modules-missing"; CHECK(lv_port_disp_init() && loads == 2);
    CHECK(active_fd && maps == 1 && workers == 1 && registrations == 1);
}

static void test_composition(void)
{
    CHECK(lv_port_disp_init()); fb_bg_mode_enable(false);
    unsigned char *g = gui_buffer;
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        unsigned char *p = g + (y * W + x) * 4;
        p[0] = x * 7; p[1] = y * 5; p[2] = x + 3*y; p[3] = 85 * ((x + y) % 4);
    }
    memset(fake_fb[1], 0xa9, RGB_BYTES);
    lv_area_t areas[32] = {{-5, 521, 701, 565}, {1008, 585, 1040, 608},
                           {851, 527, 852, 598}, {940, 548, 1024, 549},
                           {2, 2, 1, 100}, {-8, -8, 0, 0}, {0, 0, 0, 4}, {0, 285, 512, 302}};
    gui_draw_area_set(areas, INT_MAX);
    CHECK(refresh_frame() && device_var.reserved[0] == 1);
    CHECK(blits >= 4 && formats == 0 && wall_allocs == 0 && dma_requests == 1);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        unsigned char *p = g + (y * W + x) * 4;
        int inside = (x < 701 && y >= 521 && y < 565) || (x >= 1008 && y >= 585) ||
            (x == 851 && y >= 527 && y < 598) || (x >= 940 && y == 548) || (x < 512 && y >= 285 && y < 302);
        for (int k = 0; k < 3; k++)
            CHECK(fake_fb[1][(y * W + x) * 3 + k] == (inside ? blend(p[k], 0xa9, p[3]) : 0xa9));
    }
    unsigned int previous = blits;
    gui_draw_area_set(NULL, 4); CHECK(refresh_frame()); CHECK(blits == previous);
    gui_draw_area_set(areas, -1); CHECK(refresh_frame()); CHECK(blits == previous);
    gui_draw_area_set(areas, 1); transfer_error = 1;
    unsigned page = device_var.reserved[0]; CHECK(!refresh_frame() && device_var.reserved[0] == page);
}

static struct ak_vdec_frame frame_from(unsigned char *data, int w, int h, int pitch, int rows)
{
    struct ak_vdec_frame frame = {.width=w, .height=h, .data_type=AK_YUV420SP};
    frame.frame_obj.data = (struct ak_vdec_data){.pitch_width=pitch, .pitch_height=rows,
        .data_size=pitch * rows * 3/2, .data=data};
    return frame;
}

static void test_native_layouts(void)
{
    enum { PITCH = 8, ROWS = 6, LUMA = PITCH * ROWS };
    unsigned char y_only[LUMA], native_422[LUMA * 2], native_444[LUMA * 3], nv12[LUMA * 3 / 2];
    memset(y_only, 61, sizeof(y_only));
    memset(native_422, 77, sizeof(native_422));
    memset(native_444, 91, sizeof(native_444));
    memset(nv12, 103, sizeof(nv12));
    struct ak_vdec_frame frame = frame_from(native_422, 6, 5, PITCH, ROWS);
    frame.frame_obj.data.data_size = sizeof(native_422);
    CHECK(!system_bg_draw_frame(&frame,0,0,6,5) && !system_bg_addres);
    frame.frame_obj.data.data = native_444; frame.frame_obj.data.data_size = sizeof(native_444);
    CHECK(!system_bg_draw_frame(&frame,0,0,6,5) && !system_bg_addres);
    frame.frame_obj.data.data = y_only; frame.frame_obj.data.data_size = sizeof(y_only);
    CHECK(!system_bg_draw_frame(&frame,0,0,6,5) && !system_bg_addres);
    frame.frame_obj.data.data = nv12; frame.frame_obj.data.data_size = sizeof(nv12);
    CHECK(system_bg_draw_frame(&frame,0,0,6,5) && system_bg_addres[0] == 103);
    CHECK(wall_allocs == 1);
}

static void test_monochrome_rom(void)
{
    /* An actual baseline, single-component 8x6 JPEG and its decoded luma. */
    static const unsigned char gray_jpeg[] = {
        0xff, 0xd8, 0xff, 0xe0, 0x00, 0x10, 0x4a, 0x46, 0x49, 0x46, 0x00, 0x01, 0x01, 0x00,
        0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xff, 0xdb, 0x00, 0x43, 0x00, 0x03, 0x02, 0x02,
        0x03, 0x02, 0x02, 0x03, 0x03, 0x03, 0x03, 0x04, 0x03, 0x03, 0x04, 0x05, 0x08, 0x05,
        0x05, 0x04, 0x04, 0x05, 0x0a, 0x07, 0x07, 0x06, 0x08, 0x0c, 0x0a, 0x0c, 0x0c, 0x0b,
        0x0a, 0x0b, 0x0b, 0x0d, 0x0e, 0x12, 0x10, 0x0d, 0x0e, 0x11, 0x0e, 0x0b, 0x0b, 0x10,
        0x16, 0x10, 0x11, 0x13, 0x14, 0x15, 0x15, 0x15, 0x0c, 0x0f, 0x17, 0x18, 0x16, 0x14,
        0x18, 0x12, 0x14, 0x15, 0x14, 0xff, 0xc0, 0x00, 0x0b, 0x08, 0x00, 0x06, 0x00, 0x08,
        0x01, 0x01, 0x11, 0x00, 0xff, 0xc4, 0x00, 0x14, 0x00, 0x01, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x06, 0xff, 0xc4,
        0x00, 0x1c, 0x10, 0x00, 0x00, 0x06, 0x03, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x00,
        0x00, 0x00, 0x00, 0x00, 0x00, 0x00, 0x01, 0x04, 0x05, 0x06, 0x22, 0x08, 0x92, 0xd1,
        0xff, 0xda, 0x00, 0x08, 0x01, 0x01, 0x00, 0x00, 0x3f, 0x00, 0x10, 0xc9, 0x84, 0x51,
        0xea, 0xd9, 0x3e, 0xa7, 0xc1, 0xff, 0xd9,
    };
    static const unsigned char gray_luma[] = {
        0x00, 0x03, 0x06, 0x09, 0x0c, 0x0f, 0x12, 0x15, 0x1f, 0x21, 0x25, 0x28, 0x2a, 0x2d,
        0x31, 0x33, 0x3f, 0x41, 0x45, 0x48, 0x4a, 0x4d, 0x51, 0x53, 0x5e, 0x60, 0x64, 0x67,
        0x69, 0x6c, 0x70, 0x72, 0x7c, 0x7e, 0x81, 0x84, 0x87, 0x8a, 0x8d, 0x90, 0x9c, 0x9f,
        0xa2, 0xa5, 0xa8, 0xab, 0xae, 0xb1,
    };
    unsigned char decoded[sizeof(gray_luma)];
    memcpy(decoded, gray_luma, sizeof(decoded));
    struct ak_vdec_frame frame = frame_from(decoded,8,6,8,6);
    frame.frame_obj.data.data_size = sizeof(decoded);
    decoded_override = &frame;
    memcpy(fake_rom, gray_jpeg, sizeof(gray_jpeg));
    rom_bin_info info = {.offset = 0, .size = sizeof(gray_jpeg)};
    CHECK(!system_bg_draw_frame(&frame,0,0,W,H));
    CHECK(system_bg_resource_load(&info));
    CHECK(system_bg_addres[0] == decoded[0] && system_bg_addres[Y_BYTES-1] == decoded[sizeof(decoded)-1]);
    for (size_t i = Y_BYTES; i < TEST_WALL_BYTES; i++) CHECK(system_bg_addres[i] == 128);
    CHECK(opens == 1 && releases == 1 && closes == 1);
    /* A corrupt segment size, changed component count and unexpected frame
     * geometry must not turn an unlabeled luma buffer into a gray picture. */
    fake_rom[4] = 0xff; CHECK(!system_bg_resource_load(&info));
    memcpy(fake_rom, gray_jpeg, sizeof(gray_jpeg));
    const size_t sof = 89;
    CHECK(fake_rom[sof] == 0xff && fake_rom[sof+1] == 0xc0);
    fake_rom[sof+9] = 3; CHECK(!system_bg_resource_load(&info));
    memcpy(fake_rom, gray_jpeg, sizeof(gray_jpeg));
    frame.width = 7; CHECK(!system_bg_resource_load(&info));
    frame.width = 8;
    size_t scan = sof + 2;
    while (scan + 5 < info.size && !(fake_rom[scan] == 0xff && fake_rom[scan+1] == 0xda))
        scan++;
    CHECK(scan + 5 < info.size);
    fake_rom[scan+5] ^= 1; CHECK(!system_bg_resource_load(&info));
    CHECK(opens == 5 && releases == 5 && closes == 5);
}

static void test_wall_frames(void)
{
    CHECK(lv_port_disp_init());
    fail_fill = 1;
    /* A new wallpaper already represents black; a nonblack fill reaches the failure path. */
    CHECK(!system_bg_fill_color(0x55,0,0,W,H) && !system_bg_addres && heap_live == 2);
    fail_fill = 0; wall_allocs = 0;
    struct ak_vdec_frame full = frame_from(fake_frame, W, H, W, H);
    for (size_t i = 0; i < sizeof(fake_frame); i++) fake_frame[i] = (i / W * 7 + i % W) % 251;
    CHECK(system_bg_draw_frame(&full, 0, 0, W, H));
    CHECK(memcmp(fake_frame, system_bg_addres, TEST_WALL_BYTES) == 0);
    CHECK(refresh_frame() && formats > 1 && !planar_formats && dma_requests == 1 && wall_allocs == 1);
    CHECK(first_strip != last_strip && last_strip >= 18);
    for (int y = 0; y < H; y++) for (int x = 0; x < W; x++) {
        size_t c = Y_BYTES + (y/2)*W + (x & ~1);
        unsigned char *dest = fake_fb[1] + (y * W + x) * 3;
        CHECK(dest[0] == fake_frame[y*W+x] && dest[1] == fake_frame[c] && dest[2] == fake_frame[c+1]);
    }
    /* Padded, visible 4x4 source (2x2 distinct UV), scaled to 8x8. */
    unsigned char small[8*6*3/2]; memset(small, 239, sizeof(small));
    for (int y=0; y<4; y++) for (int x=0; x<4; x++) small[y*8+x] = 16*y+8*x;
    for (int y=0;y<2;y++) for (int x=0;x<2;x++) {
        small[48+y*8+x*2] = 10+40*x+20*y; small[49+y*8+x*2] = 210-40*x-20*y;
    }
    struct ak_vdec_frame thumb = frame_from(small, 4, 4, 8, 6);
    CHECK(system_bg_draw_frame(&thumb, 6, 4, 8, 8));
    CHECK(system_bg_addres[4*W+6]==0 && system_bg_addres[11*W+13]==72);
    CHECK(system_bg_addres[7*W+9]==30);
    CHECK(system_bg_addres[Y_BYTES+2*W+6]==10 && system_bg_addres[Y_BYTES+2*W+7]==210);
    CHECK(system_bg_addres[Y_BYTES+3*W+8]==25 && system_bg_addres[Y_BYTES+3*W+9]==195);
    CHECK(system_bg_addres[Y_BYTES+5*W+12]==70 && system_bg_addres[Y_BYTES+5*W+13]==150);
    CHECK(system_bg_addres[4*W+5] == fake_frame[4*W+5]);
    CHECK(system_bg_fill_color(9,0,0,W,H));
    fail_fill = 1; CHECK(!system_bg_fill_color(0x55,0,0,W,H));
    /* 3x3 cropped at bottom/right, one shared chroma sample gets 1/4 coverage. */
    thumb.width=3; thumb.height=3;
    CHECK(system_bg_draw_frame(&thumb, W-3, H-3, 3, 3));
    CHECK(system_bg_addres[(H-3)*W+W-3] == 0 && system_bg_addres[Y_BYTES-1] == 48);
    size_t edge = Y_BYTES+((H-4)/2)*W+W-4;
    CHECK(system_bg_addres[edge] == (3*0x7b+10+2)/4 &&
          system_bg_addres[edge+1] == (3*0x7b+210+2)/4);
    CHECK(system_bg_draw_frame(&thumb, -1, -1, 3, 3));
    CHECK(system_bg_addres[0] == small[9] && system_bg_addres[W+1] == small[18]);
    unsigned char before = system_bg_addres[0];
    thumb.frame_obj.data.data_size = 0; CHECK(!system_bg_draw_frame(&thumb,0,0,3,3));
    thumb.frame_obj.data.data_size = sizeof(small)-1; CHECK(!system_bg_draw_frame(&thumb,0,0,3,3));
    thumb.frame_obj.data.data_size = sizeof(small); thumb.data_type = AK_TILE_YUV;
    CHECK(!system_bg_draw_frame(&thumb,0,0,3,3)); thumb.data_type = AK_YUV420SP;
    thumb.frame_obj.data.pitch_width = INT_MAX; CHECK(!system_bg_draw_frame(&thumb,0,0,3,3));
    thumb.frame_obj.data.pitch_width = 2; CHECK(!system_bg_draw_frame(&thumb,0,0,3,3));
    CHECK(!system_bg_draw_frame(&full,INT_MAX,INT_MAX,INT_MAX,INT_MAX));
    CHECK(!system_bg_draw_frame(NULL,0,0,3,3) && system_bg_addres[0] == before);
    CHECK(dma_requests == 1 && wall_allocs == 1);
}

static void test_video(void)
{
    CHECK(lv_port_disp_init()); is_video_mode_enable = true;
    memset(raw_frame, 41, Y_BYTES); memset(raw_frame + Y_BYTES, 76, Y_BYTES/4);
    memset(raw_frame + Y_BYTES*5/4, 150, Y_BYTES/4);
    CHECK(refresh_frame()); CHECK(formats==1 && planar_formats==1 && !blits);
    CHECK(raw_acquires==1 && raw_releases==1 && !raw_locked);
    CHECK(fake_fb[1][RGB_BYTES-3]==41 && fake_fb[1][RGB_BYTES-2]==76 && fake_fb[1][RGB_BYTES-1]==150);
    raw_phys_error=1; CHECK(!refresh_frame() && raw_releases==2 && !raw_locked);
    raw_phys_error=0; transfer_error=1; CHECK(!refresh_frame() && raw_releases==3 && !raw_locked);
    transfer_error=0; raw_missing=1; (void)refresh_frame(); CHECK(raw_releases==3 && !raw_locked);
    CHECK(wall_allocs==0 && system_bg_addres==NULL && dma_requests==1 && largest_dma_request<=65536);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (strcmp(argv[1], "dma-failure") == 0) {
        fail = "dma"; CHECK(!lv_port_disp_init() && !heap_live && !dma_live && !active_fd);
        fail = ""; CHECK(lv_port_disp_init() && dma_live == 1);
    } else if (strcmp(argv[1], "draw-buffer") == 0) test_draw_buffer();
    else if (strcmp(argv[1], "chunk-copy") == 0) test_chunk_copy();
    else if (strcmp(argv[1], "full-refresh") == 0) test_full_refresh();
    else if (strcmp(argv[1], "layout-flip") == 0) test_layout_first_flip();
#if PERF_TRACE_VERBOSE
    else if (strcmp(argv[1], "frame-timing") == 0) test_frame_timing();
    else if (strcmp(argv[1], "gui-copy-timing") == 0) test_gui_copy_timing();
    else if (strcmp(argv[1], "gui-ready-timing") == 0) test_gui_ready_timing();
    else if (strcmp(argv[1], "gui-worker-wait") == 0) test_gui_worker_wait();
    else if (strcmp(argv[1], "gui-history-limits") == 0) test_gui_history_limits();
#endif
    else if (strcmp(argv[1], "composition") == 0) test_composition();
    else if (strcmp(argv[1], "wall-frames") == 0) test_wall_frames();
    else if (strcmp(argv[1], "native-layouts") == 0) test_native_layouts();
    else if (strcmp(argv[1], "monochrome-rom") == 0) test_monochrome_rom();
    else if (strcmp(argv[1], "video-direct") == 0) test_video();
    else if (strcmp(argv[1], "init-failures") == 0) test_init_failures();
    else test_background(argv[1]);
    printf("PASS display %s\n", argv[1]);
    return 0;
}
