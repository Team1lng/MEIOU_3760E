/* Exercise the real planar buffer and region fill. Only the DMA and TDE
 * interfaces are simulated. The palette deliberately differs by pixel layout. */
#include <limits.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "video_decode.h"
#include "ak_mem.h"
#include "ak_thread.h"
#include "ak_tde.h"
#include "../src/api/video/video_play.c"

#define CHECK(e) do { if (!(e)) { fprintf(stderr, "FAIL %d %s\n", __LINE__, #e); exit(1); } } while (0)
#define WIDTH 1024
#define HEIGHT 600
#define Y_BYTES (WIDTH * HEIGHT)
#define FRAME_BYTES (Y_BYTES * 3 / 2)

extern unsigned char *video_raw_acquire(void) __attribute__((weak));
extern unsigned char *video_raw_acquire_frame(void) __attribute__((weak));
extern void video_raw_release(void) __attribute__((weak));
extern bool video_yuv420_fill(unsigned char *, enum ak_gp_format, unsigned int,
                              int, int, int, int) __attribute__((weak));
extern bool video_raw_push_frame(const struct ak_vdec_frame *) __attribute__((weak));

static unsigned char input[16];
static int fail_alloc, fail_map, fail_source, zero_map, fail_scale, fail_fill, fail_format;
static atomic_int allocations, frees, raw_allocations, scratch_allocations, largest_scratch;
static atomic_int scales, blits, fills, formats, writer_started;
static atomic_int hold_conversion, entered_conversion, fill_started;
static unsigned int expected_color = 0xff276dbc;
static int fail_clock;
static int clock_ms, playback_count, playback_released, refresh_count, enabled_count;
static video_play_info *playing;
static int source_w = 1920, source_h = 1080, source_pw = 1920, source_ph = 1088;
static AK_GP_FORMAT source_format = GP_FORMAT_YUV420SP;

long ak_get_os_timestamp(void) { return 0; }
int __wrap_gettimeofday(struct timeval *tv, void *tz)
{
    (void)tz;
    tv->tv_sec = fail_clock ? 0x7fffffffL : 1700000000L;
    tv->tv_usec = 123000 + clock_ms * 1000;
    return fail_clock ? -1 : 0;
}
int ak_thread_mutex_lock(ak_mutex_t *mutex) { return pthread_mutex_lock(mutex); }
int ak_thread_mutex_unlock(ak_mutex_t *mutex) { return pthread_mutex_unlock(mutex); }
void ak_sleep_ms(int ms) { clock_ms += ms; }
void ak_thread_exit(void) {}
static struct ak_vdec_frame example_frame(void)
{
    struct ak_vdec_frame frame = {0};
    frame.data_type = AK_YUV420SP; frame.width=1920; frame.height=1080;
    frame.frame_obj.data.pitch_width=1920; frame.frame_obj.data.pitch_height=1088;
    frame.frame_obj.data.data_size=1920*1088*3/2; frame.frame_obj.data.data=input;
    return frame;
}
int ak_vdec_get_frame(int handle, struct ak_vdec_frame *frame)
{
    CHECK(handle==2); *frame=example_frame(); ++playback_count;
    if (playback_count <= 2) frame->frame_obj.data.data_size = playback_count-1;
    return 0;
}
int ak_vdec_release_frame(int handle, struct ak_vdec_frame *frame)
{
    CHECK(handle==2 && frame->frame_obj.data.data==input); ++playback_released;
    if (playback_released==4) playing->run=false;
    return 0;
}
void screen_force_refresh(void) { CHECK(playback_count>=3); ++refresh_count; }
void media_thumb_playback_invalidate(int handle) { (void)handle; CHECK(0); }
void fb_video_mode_enable(bool enabled) { CHECK(enabled && playback_count>=3); ++enabled_count; }
void *ak_mem_dma_alloc_(int module, unsigned int size, const char *where, long stamp)
{
    (void)module; (void)where; (void)stamp;
    if (fail_alloc) return NULL;
    if (size == FRAME_BYTES) ++raw_allocations;
    else {
        ++scratch_allocations;
        if (size > (unsigned int)largest_scratch) largest_scratch = size;
        CHECK(size <= 4096);
    }
    unsigned char *p = malloc(size);
    if (p) { ++allocations; memset(p, 0xa5, size); }
    return p;
}
int ak_mem_dma_free(void *p) { CHECK(p); ++frees; free(p); return 0; }
int ak_mem_dma_vaddr2paddr(void *p, unsigned long *out)
{
    if (!p || (p == input ? fail_source : fail_map)) return -1;
    *out = zero_map && p != input ? 0 : (unsigned long)(uintptr_t)p;
    return 0;
}
static int produce(struct ak_tde_layer *s, struct ak_tde_layer *d)
{
    CHECK(s->phyaddr == (uintptr_t)input && s->format_param == source_format);
    CHECK(s->width == source_pw && s->height == source_ph);
    CHECK(s->pos_width == source_w && s->pos_height == source_h);
    CHECK(d->pos_width == WIDTH && d->pos_height == HEIGHT && d->format_param == GP_FORMAT_YUV420P);
    CHECK(d->phyaddr);
    unsigned char *raw = (unsigned char *)(uintptr_t)d->phyaddr;
    if (fail_scale) { raw[0] = 0xeb; return -1; } /* A failed hardware transfer can be partial. */
    memset(raw, 33, Y_BYTES);
    memset(raw + Y_BYTES, 71, Y_BYTES / 4);
    memset(raw + Y_BYTES * 5/4, 181, Y_BYTES / 4);
    return 0;
}
int ak_tde_opt_scale(struct ak_tde_layer *s, struct ak_tde_layer *d) { ++scales; return produce(s, d); }
int ak_tde_opt_blit(struct ak_tde_layer *s, struct ak_tde_layer *d) { ++blits; return produce(s, d); }
int ak_tde_opt_fillrect(struct ak_tde_layer *l, unsigned int color)
{
    ++fills; CHECK(l->format_param == GP_FORMAT_RGB565 && l->phyaddr && color == expected_color);
    CHECK(l->width * l->height * 2 <= 4096);
    return fail_fill ? -1 : 0;
}
int ak_tde_opt_format(struct ak_tde_layer *s, struct ak_tde_layer *d)
{
    ++formats; CHECK(s->format_param == GP_FORMAT_RGB565 && s->phyaddr);
    entered_conversion = 1;
    while (hold_conversion) usleep(100);
    /* libplat_tde in the shipping USR rejects either source dimension <= 17. */
    if (s->pos_width <= 17 || s->pos_height <= 17) return -1;
    CHECK(d->format_param == GP_FORMAT_YUV420P || d->format_param == GP_FORMAT_YUV420SP);
    CHECK(s->width == d->width && s->height == d->height && (unsigned int)d->width * d->height <= 4096);
    if (fail_format) return -1;
    unsigned int area = (unsigned int)d->width * d->height;
    unsigned char *buf = (unsigned char *)(uintptr_t)d->phyaddr;
    memset(buf, 47, area);
    if (d->format_param == GP_FORMAT_YUV420P) {
        memset(buf + area, 83, area / 4); memset(buf + area * 5/4, 177, area / 4);
    } else {
        for (unsigned int i = 0; i < area / 2; i += 2) { buf[area+i] = 177; buf[area+i+1] = 83; }
    }
    return 0;
}

static bool push(void)
{
    return video_raw_lcd_push(input, 0, source_w, source_h, source_pw, source_ph, source_format);
}
static void check_unpublished(unsigned char *p)
{
    CHECK(p);
    CHECK(!video_raw_acquire_frame());
    unsigned long long stamp = 0;
    CHECK(!video_raw_lcd_get(&stamp) && stamp == 0);
}
static void *writer(void *arg) { (void)arg; writer_started = 1; CHECK(push()); return NULL; }
static void *fill_worker(void *arg)
{
    ++fill_started;
    CHECK(video_yuv420_fill(arg, GP_FORMAT_YUV420P, expected_color, 2, 2, 4, 4));
    return NULL;
}

static void test_fill(enum ak_gp_format fmt, int x, int y, int w, int h)
{
    unsigned char *storage = malloc(FRAME_BYTES + 32);
    CHECK(storage && video_yuv420_fill);
    memset(storage, 0xcd, FRAME_BYTES + 32);
    unsigned char *p = storage + 16;
    memset(p, 10, FRAME_BYTES);
    CHECK(video_yuv420_fill(p, fmt, expected_color, x, y, w, h));
    CHECK(fills == 1 && formats == 1 && raw_allocations == 0 && frees == allocations);
    CHECK(scratch_allocations == 1 && largest_scratch <= 4096);
    for (int i=0; i<16; ++i) CHECK(storage[i] == 0xcd && storage[16+FRAME_BYTES+i] == 0xcd);
    for (int yy=0; yy<HEIGHT; ++yy) for (int xx=0; xx<WIDTH; ++xx) {
        bool in = xx >= x && yy >= y && (int64_t)xx < (int64_t)x+w && (int64_t)yy < (int64_t)y+h;
        CHECK(p[yy*WIDTH+xx] == (in ? 47 : 10));
    }
    for (int yy=0; yy<HEIGHT/2; ++yy) for (int xx=0; xx<WIDTH/2; ++xx) {
        int covered = 0;
        for (int dy=0; dy<2; ++dy) for (int dx=0; dx<2; ++dx) {
            int px=2*xx+dx, py=2*yy+dy;
            covered += px >= x && py >= y && (int64_t)px < (int64_t)x+w && (int64_t)py < (int64_t)y+h;
        }
        int i=yy*(WIDTH/2)+xx;
        unsigned char a = (10*(4-covered)+83*covered+2)/4, b=(10*(4-covered)+177*covered+2)/4;
        if (fmt == GP_FORMAT_YUV420P) CHECK(p[Y_BYTES+i] == a && p[Y_BYTES*5/4+i] == b);
        else CHECK(p[Y_BYTES+2*i] == b && p[Y_BYTES+2*i+1] == a);
    }
    free(storage);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2); const char *test = argv[1];
    if (!strcmp(test, "lazy")) {
        video_raw_init(); video_raw_clear(); CHECK(!allocations);
        unsigned long long stamp = 0; CHECK(!video_raw_lcd_get(&stamp) && stamp == 0 && !allocations);
        CHECK(video_raw_acquire && video_raw_release);
        unsigned char *p = video_raw_acquire(); CHECK(p); video_raw_release(); check_unpublished(p);
        CHECK(video_raw_lcd_get(NULL) == p && raw_allocations == 1);
    } else if (!strcmp(test, "source")) {
        fail_source = 1; CHECK(!push() && scales == 0);
        fail_source = 0;
        CHECK(!video_raw_lcd_push(NULL, 0, 20, 20, 20, 20, source_format));
        CHECK(!video_raw_lcd_push(input, 0, 20, 20, 18, 20, source_format));
        CHECK(!video_raw_lcd_push(input, 0, 20, 20, 65536, 20, source_format));
        CHECK(!video_raw_lcd_push(input, 0, -1, 20, 20, 20, source_format));
        CHECK(!video_raw_lcd_push(input, 0, 20, 20, 20, 20, (AK_GP_FORMAT)99));
        CHECK(!video_raw_lcd_push(input, 0, 20, 20, 20, 20, GP_FORMAT_TILED32X4));
        CHECK(!scales && !blits);
        CHECK(video_raw_lcd_push(NULL, (uintptr_t)input, source_w, source_h, source_pw, source_ph, source_format));
        CHECK(scales == 1);
        source_w = source_pw = WIDTH; source_h = source_ph = HEIGHT; source_format = GP_FORMAT_YUV420P;
        CHECK(push() && blits == 1);
    } else if (!strcmp(test, "retry")) {
        CHECK(video_raw_acquire && video_raw_release);
        fail_alloc = 1; CHECK(!push() && !video_raw_acquire()); fail_alloc = 0;
        fail_map = 1; CHECK(!push() && allocations == frees);
        CHECK(!video_raw_acquire() && allocations == frees); fail_map = 0;
        zero_map = 1; CHECK(!push() && allocations == frees); zero_map = 0;
        CHECK(push() && scales == 1); unsigned char *p = video_raw_acquire(); CHECK(p && p[0] == 33);
        video_raw_release(); CHECK(allocations == frees + 1);
    } else if (!strcmp(test, "publish")) {
        CHECK(push()); unsigned long long stamp = 0;
        unsigned char *p = video_raw_lcd_get(&stamp);
        CHECK(p && stamp == 1700000000123ULL && !video_raw_lcd_get(&stamp)); unsigned long long previous = stamp;
        fail_scale = 1; CHECK(!push() && !video_raw_lcd_get(&stamp) && stamp == previous);
        check_unpublished(video_raw_lcd_get(NULL)); fail_scale = 0;
        fail_clock=1; CHECK(push() && video_raw_lcd_get(&stamp) == p && stamp == previous+1);
        video_raw_clear(); check_unpublished(p);
        unsigned long long old = 0; CHECK(!video_raw_lcd_get(&old) && old == 0);
    } else if (!strcmp(test, "capture")) {
        CHECK(video_raw_acquire_frame && video_raw_acquire && video_raw_release);
        CHECK(!video_raw_acquire_frame() && !allocations);
        video_raw_clear(); CHECK(!video_raw_acquire_frame() && !allocations);
        unsigned char *screen = video_raw_acquire(); CHECK(screen); video_raw_release(); check_unpublished(screen);
        CHECK(!video_raw_acquire_frame() && raw_allocations==1);
        CHECK(push()); unsigned char *held = video_raw_acquire_frame(); CHECK(held==screen && held[0]==33);
        pthread_t tid; CHECK(!pthread_create(&tid,NULL,writer,NULL)); while (!writer_started) usleep(100);
        usleep(40000); CHECK(scales==1); video_raw_release(); CHECK(!pthread_join(tid,NULL));
        video_raw_clear(); CHECK(!video_raw_acquire_frame());
        CHECK(push()); held=video_raw_acquire_frame(); CHECK(held==screen); video_raw_release();
        fail_scale=1; CHECK(!push() && !video_raw_acquire_frame());
        held=video_raw_acquire(); CHECK(held); video_raw_release(); check_unpublished(held);
        fail_scale=0; CHECK(push()); held=video_raw_acquire_frame(); CHECK(held==screen && held[0]==33);
        video_raw_release(); CHECK(raw_allocations==1);
    } else if (!strcmp(test, "lock")) {
        CHECK(push() && video_raw_acquire && video_raw_release);
        unsigned char *p = video_raw_acquire(); CHECK(p);
        pthread_t tid; CHECK(!pthread_create(&tid, NULL, writer, NULL));
        while (!writer_started) usleep(100);
        usleep(40000); CHECK(scales == 1 && p[0] == 33);
        video_raw_release(); CHECK(!pthread_join(tid,NULL) && scales == 2);
    } else if (!strcmp(test,"fill-planar")) test_fill(GP_FORMAT_YUV420P, 1, 1, 5, 3);
    else if (!strcmp(test,"fill-nv")) test_fill(GP_FORMAT_YUV420SP, -1, -2, 8, 5);
    else if (!strcmp(test,"fill-all")) test_fill(GP_FORMAT_YUV420SP, 0, 0, WIDTH, HEIGHT);
    else if (!strcmp(test,"fill-clip")) test_fill(GP_FORMAT_YUV420P, WIDTH-3, HEIGHT-1, INT_MAX, INT_MAX);
    else if (!strcmp(test,"fill-errors")) {
        CHECK(video_yuv420_fill); unsigned char *p=malloc(FRAME_BYTES); CHECK(p); memset(p,0xac,FRAME_BYTES);
        CHECK(!video_yuv420_fill(NULL,GP_FORMAT_YUV420P,expected_color,0,0,2,2));
        CHECK(!video_yuv420_fill(p,GP_FORMAT_RGB565,expected_color,0,0,2,2));
        CHECK(!video_yuv420_fill(p,GP_FORMAT_YUV420P,expected_color,INT_MIN,0,2,2));
        CHECK(!video_yuv420_fill(p,GP_FORMAT_YUV420P,expected_color,0,0,0,2));
        CHECK(!allocations); fail_alloc=1; CHECK(!video_yuv420_fill(p,GP_FORMAT_YUV420P,expected_color,0,0,2,2));
        fail_alloc=0; fail_fill=1; CHECK(!video_yuv420_fill(p,GP_FORMAT_YUV420P,expected_color,0,0,2,2)); fail_fill=0;
        fail_format=1; CHECK(!video_yuv420_fill(p,GP_FORMAT_YUV420SP,expected_color,0,0,2,2)); fail_format=0;
        fail_map=1; CHECK(!video_yuv420_fill(p,GP_FORMAT_YUV420SP,expected_color,0,0,2,2)); fail_map=0;
        CHECK(frees == allocations); for (int i=0;i<FRAME_BYTES;i++) CHECK(p[i]==0xac); free(p);
    } else if (!strcmp(test,"frame-guard")) {
        CHECK(video_raw_push_frame && !video_raw_push_frame(NULL));
        struct ak_vdec_frame f=example_frame();
        int full_size=f.frame_obj.data.data_size;
        int bad_sizes[]={0,-1,1920*1088,full_size-1,full_size+1,1920*1088*2};
        for (unsigned int i=0;i<sizeof(bad_sizes)/sizeof(bad_sizes[0]);i++) {
            f.frame_obj.data.data_size=bad_sizes[i]; CHECK(!video_raw_push_frame(&f));
        }
        f=example_frame(); f.data_type=AK_TILE_YUV; CHECK(!video_raw_push_frame(&f));
        f=example_frame(); f.data_type=AK_YUV420P; CHECK(!video_raw_push_frame(&f));
        f=example_frame(); f.frame_obj.data.data=NULL; CHECK(!video_raw_push_frame(&f));
        f=example_frame(); f.frame_obj.data.pitch_width=INT_MAX; f.frame_obj.data.pitch_height=INT_MAX;
        CHECK(!video_raw_push_frame(&f)); f=example_frame(); f.height=1090; CHECK(!video_raw_push_frame(&f));
        unsigned long long stamp=0; CHECK(!video_raw_lcd_get(&stamp) && !allocations && !scales);
        f=example_frame(); CHECK(video_raw_push_frame(&f) && scales==1 && video_raw_lcd_get(&stamp));
    } else if (!strcmp(test,"playback")) {
        video_play_info session={.handle_id=2,.run=true}; playing=&session;
        video_play_task_run=true; video_play_state=PLAY_VIDEO_STATE_PLAY;
        video_play_video_frame_duration=40; video_play_decode_frame_task(&session);
        CHECK(video_play_take_update()==VIDEO_PLAY_FIRST_FRAME);
        CHECK(playback_released==4 && scales==2 && refresh_count==2 && enabled_count==0);
        CHECK(video_play_take_update()==VIDEO_PLAY_NO_UPDATE);
    } else if (!strcmp(test,"shared-scratch")) {
        unsigned char *a=calloc(1,FRAME_BYTES), *b=calloc(1,FRAME_BYTES); CHECK(a && b && video_yuv420_fill);
        pthread_t first, second; hold_conversion=1;
        CHECK(!pthread_create(&first,NULL,fill_worker,a)); while (!entered_conversion) usleep(100);
        CHECK(!pthread_create(&second,NULL,fill_worker,b)); while (fill_started<2) usleep(100);
        usleep(40000); CHECK(allocations-frees==1); hold_conversion=0;
        CHECK(!pthread_join(first,NULL) && !pthread_join(second,NULL));
        CHECK(frees==allocations && allocations==1 && formats==1);
        CHECK(a[2*WIDTH+2]==47 && b[2*WIDTH+2]==47);
        free(a); free(b);
    } else if (!strcmp(test,"raw-color")) {
        video_raw_color_rect(expected_color,0,0,WIDTH,HEIGHT);
        unsigned char *p=video_raw_lcd_get(NULL); CHECK(p && p[0]==47 && p[Y_BYTES]==83 && p[Y_BYTES*5/4]==177);
        CHECK(allocations-frees==1 && raw_allocations==1 && scratch_allocations==1);
    } else CHECK(0);
    return 0;
}
