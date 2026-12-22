/* Inject known costs at real registry and mapped-ROM boundaries. Only the
 * one pattern lookup sees deterministic clocks; LVGL task scheduling, input,
 * the decoder and rendering run normally in the host replay. */
#define _GNU_SOURCE
#define main touch_suite_main
#include "test_touch_frames.c"
#undef main
#include <pthread.h>
#include <sys/resource.h>
#include "../src/lv_drivers/monitor_button_draw_trace.h"
#include "../src/lvgl/src/lv_misc/lv_gc.h"

static const char *scenario;
static const unsigned char *png_bytes;
static lv_img_decoder_info_f_t png_info;
static const lv_img_header_t *query_output;
static _Thread_local bool outer, nested, registry;
static _Thread_local struct timespec wall_base, cpu_base;
static _Thread_local int64_t wall_extra, cpu_extra;
static unsigned units, samples;

static bool is_case(const char *name) { return strcmp(scenario, name) == 0; }
static void charge(unsigned work)
{
    units += work;
    wall_extra += 100 * work;
    cpu_extra += 10 * work;
}

int __real_clock_gettime(clockid_t, struct timespec *);
int __wrap_clock_gettime(clockid_t clock, struct timespec *out)
{
    if (clock != CLOCK_MONOTONIC && clock != CLOCK_THREAD_CPUTIME_ID)
        return __real_clock_gettime(clock, out);
    if (outer) {
        if ((clock == CLOCK_THREAD_CPUTIME_ID && is_case("no-cpu")) ||
            (clock == CLOCK_MONOTONIC && is_case("no-wall"))) {
            errno = EINVAL;
            return -1;
        }
        *out = clock == CLOCK_MONOTONIC ? wall_base : cpu_base;
    } else if (__real_clock_gettime(clock, out)) {
        return -1;
    }
    int64_t ns = out->tv_nsec + (clock == CLOCK_MONOTONIC ? wall_extra : cpu_extra) * 1000;
    out->tv_sec += ns / 1000000000;
    out->tv_nsec = ns % 1000000000;
    return 0;
}

static struct timeval tv_us(unsigned us)
{
    return (struct timeval){us / 1000000, us % 1000000};
}

int __wrap_getrusage(int who, struct rusage *out)
{
    /* In particular, reject probes during prewarm, cache estimation/open,
     * on a nested lookup reusing both arguments, or on the other thread. */
    assert(outer && !nested && who == RUSAGE_THREAD);
    ++samples;
    wall_extra += 7;
    cpu_extra += 2;
    if (is_case("unsupported") || (is_case("one-error") && samples == 5) ||
        (is_case("first-error") && samples == 1) || (is_case("last-error") && !registry && samples > 1)) {
        errno = ENOSYS;
        return -1;
    }
    *out = (struct rusage){.ru_utime = tv_us(999980 + 3 * units), .ru_stime = tv_us(2999990 + 7 * units),
                           .ru_minflt = 1000 + units, .ru_majflt = 2000 + 2 * units,
                           .ru_nvcsw = 3000 + 4 * units, .ru_nivcsw = 4000 + 5 * units};
    if (is_case("rollback") && samples == 5) out->ru_minflt = 0;
    errno = EDOM; /* A successful resource read must preserve the caller's errno as well. */
    return 0;
}

lv_res_t __real_monitor_button_pattern_info(struct monitor_main_draw *, const void *, lv_img_header_t *);
lv_res_t __wrap_monitor_button_pattern_info(struct monitor_main_draw *trace, const void *src, lv_img_header_t *out)
{
    if (src != &hang_pressed) return __real_monitor_button_pattern_info(trace, src, out);
    assert(!outer);
    assert(!__real_clock_gettime(CLOCK_MONOTONIC, &wall_base));
    assert(!__real_clock_gettime(CLOCK_THREAD_CPUTIME_ID, &cpu_base));
    outer = true;
    query_output = out;
    errno = ENOSPC;
    lv_res_t result = __real_monitor_button_pattern_info(trace, src, out);
    assert(errno == ENOSPC);
    outer = false;
    return result;
}

lv_res_t __real_lv_img_decoder_get_info(const char *, lv_img_header_t *);
lv_res_t __wrap_lv_img_decoder_get_info(const char *src, lv_img_header_t *out)
{
    if (!outer || registry) return __real_lv_img_decoder_get_info(src, out);
    registry = true;
    charge(2);
    lv_res_t result = __real_lv_img_decoder_get_info(src, out);
    charge(3);
    registry = false;
    return result;
}

void *__real__lv_ll_get_head(const lv_ll_t *);
void *__wrap__lv_ll_get_head(const lv_ll_t *list)
{
    if (outer && !nested && list == &LV_GC_ROOT(_lv_img_defoder_ll)) charge(5);
    return __real__lv_ll_get_head(list);
}

struct monitor_header_query *__real_monitor_header_png(const lv_img_decoder_t *, const void *,
                                                       const lv_img_header_t *, lv_img_decoder_info_f_t);
struct monitor_header_query *__wrap_monitor_header_png(const lv_img_decoder_t *decoder, const void *src,
                                                       const lv_img_header_t *out, lv_img_decoder_info_f_t cb)
{
    struct monitor_header_query *q = __real_monitor_header_png(decoder, src, out, cb);
    if (q) charge(7); /* Just entered the matching PNG callback, before descriptor checks. */
    return q;
}

struct monitor_image_scope *__real_monitor_button_image_scope_current(void);
struct monitor_image_scope *__wrap_monitor_button_image_scope_current(void)
{
    /* decoder_info reaches this hook only after validating dimensions and filling the output. */
    if (outer && registry && !nested) charge(4);
    return __real_monitor_button_image_scope_current();
}

int __real_memcmp(const void *, const void *, size_t);
int __wrap_memcmp(const void *a, const void *b, size_t n)
{
    if (outer && a == png_bytes && n == 8) charge(nested ? 1 : 11);
    if (outer && a == png_bytes + 12 && n == 4) charge(nested ? 1 : 13);
    return __real_memcmp(a, b, n);
}

static void *other_thread(void *decoder)
{
    assert(!monitor_header_dispatch(&hang_pressed, query_output));
    assert(!monitor_header_png(decoder, &hang_pressed, query_output, png_info));
    return NULL;
}

static lv_res_t reject_info(lv_img_decoder_t *dec, const void *src, lv_img_header_t *out)
{
    if (outer && !nested) {
        assert(src == &hang_pressed && out == query_output);
        charge(23);
        if (is_case("nested")) {
            assert(!monitor_header_png(dec, src, out, png_info));
            nested = true;
            assert(lv_img_decoder_get_info(src, out) == LV_RES_OK);
            nested = false;
            pthread_t thread;
            assert(!pthread_create(&thread, NULL, other_thread, dec));
            assert(!pthread_join(thread, NULL));
        } else if (is_case("reset")) {
            monitor_button_draw_reset();
        }
    }
    return LV_RES_INV;
}

int main(int argc, char **argv)
{
    assert(argc == 2);
    scenario = argv[1];
    setup();
    lv_obj_t *button = start_button_scene(false);
    extern const unsigned char *get_rom_bin_base(void);
    png_bytes = get_rom_bin_base() + hang_pressed.offset;
    lv_img_decoder_t *png = _lv_ll_get_head(&LV_GC_ROOT(_lv_img_defoder_ll));
    png_info = png->info_cb;
    lv_img_decoder_t *reject = lv_img_decoder_create();
    assert(reject);
    lv_img_decoder_set_info_cb(reject, reject_info);
    if (is_case("unregistered")) monitor_touch_trace_exit_button(button);
    if (is_case("warm")) assert(_lv_img_cache_open(&hang_pressed, LV_COLOR_BLACK));
    /* Another object's draw of the exact same descriptor must stay outside. */
    lv_obj_set_style_local_pattern_image(overlapping_icon, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, &hang_pressed);
    render_main_contact();
    printf("[HEADER_TEST] samples=%u units=%u png_pc=0x%" PRIxPTR " reject_pc=0x%" PRIxPTR "\n",
           samples, units, (uintptr_t)png_info, (uintptr_t)reject_info);
    return 0;
}
