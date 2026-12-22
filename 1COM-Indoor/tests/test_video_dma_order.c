/* Real decoder entry points with the shipping ION heap's page-based first-fit
 * policy. The proprietary SDK is modeled with its documented stream sizes and
 * observed 1080p reference-frame request. This is not a board memory trace. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include <unistd.h>
#include "video_decode.h"
#include "ak_mem.h"
#include "ak_thread.h"
#include "ak_vdec.h"
#include "ak_tde.h"
#include "tuya_ipc_p2p.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); exit(1); } } while (0)
enum { PAGE_BYTES = 4096, POOL_PAGES = 4096, RAW_BYTES = 900 * 1024,
       STAGING_BYTES = 64 * 1024, REFERENCE_BYTES = 8160 * 448 + 32 };

_Alignas(PAGE_BYTES) static unsigned char dma_pool[POOL_PAGES * PAGE_BYTES];
static unsigned char page_used[POOL_PAGES];
static unsigned short allocation_pages[POOL_PAGES];
static pthread_mutex_t pool_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t sdk_mutex = PTHREAD_MUTEX_INITIALIZER;
static void *raw_address;
static int fail_raw_alloc, fail_raw_map;
static atomic_int raw_allocations, raw_frees, normal_allocations, normal_frees;
static atomic_int open_calls, close_calls, send_calls, dma_failures;

struct codec {
    int active;
    unsigned int frame_count, allocated_frames;
    void *blocks[5];
};
static struct codec codecs[2];

extern int media_thumb_playback_acquire(enum encode_output_type type);
extern void media_thumb_playback_release(int handle);
extern void thumb_stream_send(int handle, unsigned char *data, int length);
extern bool media_thumb_wait_thread_quit(void);
extern bool video_decode_wait_thread_status(void);

static void *pool_allocate(unsigned int bytes)
{
    unsigned int pages = (bytes + PAGE_BYTES - 1) / PAGE_BYTES;
    unsigned int run = 0;
    void *result = NULL;
    pthread_mutex_lock(&pool_mutex);
    for (unsigned int page = 0; page < POOL_PAGES; page++) {
        run = page_used[page] ? 0 : run + 1;
        if (run == pages) {
            unsigned int first = page + 1 - pages;
            memset(page_used + first, 1, pages);
            allocation_pages[first] = pages;
            result = dma_pool + first * PAGE_BYTES;
            break;
        }
    }
    pthread_mutex_unlock(&pool_mutex);
    return result;
}

static void pool_free(void *pointer)
{
    unsigned char *bytes = pointer;
    CHECK(bytes >= dma_pool && bytes < dma_pool + sizeof(dma_pool));
    size_t offset = bytes - dma_pool;
    CHECK(offset % PAGE_BYTES == 0);
    unsigned int first = offset / PAGE_BYTES;
    pthread_mutex_lock(&pool_mutex);
    unsigned int count = allocation_pages[first];
    CHECK(count > 0);
    memset(page_used + first, 0, count);
    allocation_pages[first] = 0;
    pthread_mutex_unlock(&pool_mutex);
}

static unsigned int free_pages(void)
{
    unsigned int total = 0;
    for (unsigned int page = 0; page < POOL_PAGES; page++)
        total += !page_used[page];
    return total;
}

static void report_allocation_failure(void)
{
    unsigned int run = 0, largest = 0;
    for (unsigned int page = 0; page < POOL_PAGES; page++) {
        run = page_used[page] ? 0 : run + 1;
        if (run > largest) largest = run;
    }
    fprintf(stderr, "DMA request=%u free_KiB=%u largest_KiB=%u\n",
            REFERENCE_BYTES, free_pages() * 4, largest * 4);
}

long ak_get_os_timestamp(void) { return 0; }
void *ak_mem_alloc_(int module, unsigned int bytes, const char *name, long stamp)
{
    (void)module; (void)name; (void)stamp;
    void *pointer = malloc(bytes);
    if (pointer) normal_allocations++;
    return pointer;
}
int ak_mem_free(void *pointer)
{
    CHECK(pointer); normal_frees++; free(pointer); return 0;
}
void *ak_mem_dma_alloc_(int module, unsigned int bytes, const char *name, long stamp)
{
    (void)name; (void)stamp;
    CHECK(module == MODULE_ID_VI && bytes == RAW_BYTES);
    if (fail_raw_alloc) return NULL;
    raw_address = pool_allocate(bytes);
    if (raw_address) raw_allocations++;
    return raw_address;
}
int ak_mem_dma_free(void *pointer)
{
    CHECK(pointer == raw_address);
    pool_free(pointer); raw_address = NULL; raw_frees++; return 0;
}
int ak_mem_dma_vaddr2paddr(void *pointer, unsigned long *physical)
{
    if (pointer == raw_address && fail_raw_map) return -1;
    *physical = (unsigned long)(uintptr_t)pointer;
    return pointer ? 0 : -1;
}
int ak_thread_mutex_lock(ak_mutex_t *mutex) { return pthread_mutex_lock(mutex); }
int ak_thread_mutex_unlock(ak_mutex_t *mutex) { return pthread_mutex_unlock(mutex); }
int ak_thread_cond_init(ak_cond_t *condition) { return pthread_cond_init(condition, NULL); }
int ak_thread_cond_destroy(ak_cond_t *condition) { return pthread_cond_destroy(condition); }
int ak_thread_cond_broadcast(ak_cond_t *condition) { return pthread_cond_broadcast(condition); }
int ak_thread_cond_timedwait(ak_cond_t *condition, ak_mutex_t *mutex, const struct timespec *until)
{
    return pthread_cond_timedwait(condition, mutex, until);
}
int ak_thread_create(ak_pthread_t *id, thread_func fn, void *arg, int stack, int priority)
{
    (void)stack; (void)priority;
    return pthread_create(id, NULL, fn, arg);
}
int ak_thread_join(ak_pthread_t id)
{
    return pthread_join(id, NULL);
}
int ak_thread_detach(ak_pthread_t id) { return pthread_detach(id); }
void ak_thread_exit(void) {}
void ak_sleep_ms(int ms) { usleep(ms * 1000); }
unsigned long long os_get_ms(void)
{
    struct timespec now;
    CHECK(!clock_gettime(CLOCK_MONOTONIC, &now));
    return (unsigned long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}
int tuya_ipc_get_client_online_num(void) { return 0; }
int tuya_online_clinet_num_get(void) { return 0; }
TRANSFER_EVENT_E tuya_event_state_get(void) { return TRANS_LIVE_VIDEO_STOP; }
void screen_force_refresh(void) {}

int ak_vdec_open(const struct ak_vdec_param *parameters, int *handle)
{
    /* This acquisition must complete: no caller may hold raw_mutex in SDK. */
    unsigned char *frame = video_raw_acquire_frame();
    if (frame) video_raw_release();
    CHECK(parameters->vdec_type == H264_ENC_TYPE);
    CHECK(parameters->sc_width == 1920 && parameters->sc_height == 1080);
    CHECK(parameters->output_type == AK_YUV420SP);
    CHECK(parameters->frame_buf_num == 3 || parameters->frame_buf_num == 4);
    CHECK(parameters->stream_buf_size == (parameters->frame_buf_num == 3 ? 4 * 1024 * 1024 : RAW_BYTES));
    pthread_mutex_lock(&sdk_mutex);
    int index = codecs[0].active ? 1 : 0;
    CHECK(!codecs[index].active);
    struct codec *codec = &codecs[index];
    codec->blocks[0] = pool_allocate(parameters->stream_buf_size);
    CHECK(codec->blocks[0]);
    codec->frame_count = parameters->frame_buf_num;
    codec->active = 1;
    *handle = index;
    open_calls++;
    pthread_mutex_unlock(&sdk_mutex);
    return 0;
}
int ak_vdec_close(int handle)
{
    CHECK(handle >= 0 && handle < 2);
    pthread_mutex_lock(&sdk_mutex);
    struct codec *codec = &codecs[handle];
    CHECK(codec->active);
    for (unsigned int i = 0; i <= codec->allocated_frames; i++) pool_free(codec->blocks[i]);
    memset(codec, 0, sizeof(*codec));
    close_calls++;
    pthread_mutex_unlock(&sdk_mutex);
    return 0;
}
int ak_vdec_send_stream(int handle, const unsigned char *data, unsigned int bytes,
                        enum block_mode block, int *consumed)
{
    CHECK(data && bytes && block == NONBLOCK);
    pthread_mutex_lock(&sdk_mutex);
    struct codec *codec = &codecs[handle];
    CHECK(codec->active);
    while (codec->allocated_frames < codec->frame_count) {
        void *frame = pool_allocate(REFERENCE_BYTES);
        if (!frame) {
            dma_failures++;
            report_allocation_failure();
            break;
        }
        codec->blocks[++codec->allocated_frames] = frame;
    }
    *consumed = bytes;
    int result = codec->allocated_frames == codec->frame_count ? 0 : -1;
    send_calls++;
    pthread_mutex_unlock(&sdk_mutex);
    return result;
}
int ak_vdec_get_frame(int handle, struct ak_vdec_frame *frame)
{
    (void)handle; (void)frame; return -1;
}
int ak_vdec_release_frame(int handle, struct ak_vdec_frame *frame)
{
    (void)handle; (void)frame; return 0;
}
int ak_vdec_clear_buff(int handle) { (void)handle; return 0; }
int ak_vdec_end_stream(int handle) { (void)handle; return 0; }
int ak_vdec_get_decode_finish(int handle, int *finished)
{
    (void)handle; *finished = 1; return 0;
}
int ak_tde_opt_scale(struct ak_tde_layer *source, struct ak_tde_layer *destination)
{
    CHECK(source->width == 1920 && source->height == 1088);
    CHECK(destination->width == 1024 && destination->height == 600);
    CHECK(destination->phyaddr == (uintptr_t)raw_address);
    memset(raw_address, 42, RAW_BYTES);
    return 0;
}
int ak_tde_opt_blit(struct ak_tde_layer *source, struct ak_tde_layer *destination)
{
    return ak_tde_opt_scale(source, destination);
}

static void publish_frame(int handle)
{
    struct codec *codec = &codecs[handle];
    CHECK(codec->allocated_frames == codec->frame_count);
    struct ak_vdec_frame frame = {0};
    frame.width = 1920; frame.height = 1080; frame.data_type = AK_YUV420SP;
    frame.frame_obj.data.data = codec->blocks[1];
    frame.frame_obj.data.data_size = 1920 * 1088 * 3 / 2;
    frame.frame_obj.data.pitch_width = 1920; frame.frame_obj.data.pitch_height = 1088;
    CHECK(video_raw_push_frame(&frame));
}

static void monitor_cycle(void)
{
    unsigned char packet[] = {0, 0, 0, 1, 0x65};
    int before = send_calls;
    CHECK(video_decode_open(0, 1920, 1080));
    CHECK(video_decode_push(0, packet, sizeof(packet)));
    for (int i = 0; i < 1500 && send_calls == before; i++) usleep(1000);
    CHECK(send_calls == before + 1 && !dma_failures);
    publish_frame(0);
    CHECK(video_decode_close());
    CHECK(!video_raw_acquire_frame());
    CHECK(normal_allocations == normal_frees);
}

static void open_browsing(void)
{
    CHECK(media_thumb_device_open(1920, 1080));
}

static void close_browsing(void)
{
    CHECK(media_thumb_device_close());
    CHECK(media_thumb_wait_thread_quit());
}

static void playback_cycle(void)
{
    open_browsing();
    int handle = media_thumb_playback_acquire(H264_ENC_TYPE);
    CHECK(handle >= 0);
    unsigned char packet[] = {0, 0, 0, 1, 0x65};
    thumb_stream_send(handle, packet, sizeof(packet));
    CHECK(!dma_failures);
    publish_frame(handle);
    media_thumb_playback_release(handle);
    close_browsing();
    video_raw_clear();
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    CHECK(pool_allocate(STAGING_BYTES));
    video_raw_init(); video_decode_init();
    const char *test = argv[1];
    if (!strcmp(test, "playback-first")) {
        playback_cycle(); monitor_cycle();
    } else if (!strcmp(test, "monitor-first")) {
        monitor_cycle(); playback_cycle(); monitor_cycle();
    } else if (!strcmp(test, "repeat")) {
        for (int i = 0; i < 12; i++) { playback_cycle(); monitor_cycle(); }
    } else {
        bool thumbnail = !strncmp(test, "thumbnail-", 10);
        bool mapping = strstr(test, "map") != NULL;
        CHECK(thumbnail || !strncmp(test, "monitor-", 8));
        fail_raw_alloc = !mapping; fail_raw_map = mapping;
        if (thumbnail) {
            open_browsing();
            CHECK(media_thumb_playback_acquire(H264_ENC_TYPE) == -1);
        } else {
            CHECK(!video_decode_open(0, 1920, 1080));
            CHECK(!get_video_decode_state() && !video_decode_wait_thread_status());
        }
        CHECK(!open_calls && !raw_address);
        CHECK(raw_allocations == raw_frees && normal_allocations == normal_frees);
        CHECK(free_pages() == POOL_PAGES - STAGING_BYTES / PAGE_BYTES);
        fail_raw_alloc = fail_raw_map = 0;
        if (thumbnail) {
            int handle = media_thumb_playback_acquire(H264_ENC_TYPE);
            CHECK(handle >= 0);
            media_thumb_playback_release(handle);
            close_browsing();
        } else {
            monitor_cycle();
        }
    }
    CHECK(!codecs[0].active && !codecs[1].active && open_calls == close_calls);
    CHECK(raw_allocations == raw_frees + 1 && normal_allocations == normal_frees);
    CHECK(free_pages() == POOL_PAGES - (STAGING_BYTES + RAW_BYTES) / PAGE_BYTES);
    CHECK(!video_raw_acquire_frame());
    printf("PASS DMA %s raw_live=1 codecs_live=0 free_KiB=%u\n", test, free_pages() * 4);
    return 0;
}

/* Existing suites run outside monitor shutdown. */
bool monitor_shutdown_busy(void) { return false; }
