/* Link both real production modules. Only hardware SDK and the worker launcher
 * are replaced so capture exercises the raw producer's actual validity state. */
#include "../src/api/video/video_decode.h"
#include "ak_mem.h"
#include "ak_tde.h"
#include "ak_thread.h"
#include "ak_vdec.h"
#include "ak_venc.h"
#include "file_api.h"
#include "tuya_ipc_api.h"
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); exit(1); } } while (0)

enum {
    WIDTH = 1024, HEIGHT = 600, RAW_BYTES = WIDTH * HEIGHT * 3 / 2,
    SOURCE_WIDTH = 32, SOURCE_HEIGHT = 24, FRAME_LUMA = 93,
};
static unsigned char source_pixels[SOURCE_WIDTH * SOURCE_HEIGHT * 3 / 2] = {FRAME_LUMA};
static unsigned char *raw_pixels;
static int raw_locks, dma_allocations, waits;
static int encoder_opens, encodes, encoder_closes, releases, recorded, pushed;
static unsigned char encoded_jpeg[] = {0xff, 0xd8, 0xf1, 0xff, 0xd9};
static unsigned char encoded_luma;
static bool fail_transfer;
static thread_func pending_worker;
static void *pending_arg;

int ak_thread_mutex_lock(ak_mutex_t *mutex)
{
    CHECK(pthread_mutex_lock(mutex) == 0);
    raw_locks++;
    return 0;
}
int ak_thread_mutex_unlock(ak_mutex_t *mutex)
{
    CHECK(raw_locks > 0);
    raw_locks--;
    return pthread_mutex_unlock(mutex);
}
int ak_thread_create(ak_pthread_t *id, thread_func worker, void *arg, int stack, int priority)
{
    (void)stack;
    (void)priority;
    CHECK(!pending_worker);
    *id = 1;
    pending_worker = worker;
    pending_arg = arg;
    return 0;
}
int ak_thread_detach(ak_pthread_t id) { CHECK(id == 1); return 0; }
void ak_thread_exit(void) {}
void ak_sleep_ms(const int ms) { CHECK(ms == 1 && !raw_locks); waits++; }

long ak_get_os_timestamp(void) { return 0; }
void *ak_mem_dma_alloc_(int module, unsigned int bytes, const char *fn, long time)
{
    (void)fn;
    (void)time;
    CHECK(module == MODULE_ID_VI && bytes == RAW_BYTES && !raw_pixels);
    raw_pixels = malloc(bytes);
    CHECK(raw_pixels);
    dma_allocations++;
    return raw_pixels;
}
int ak_mem_dma_vaddr2paddr(void *pointer, unsigned long *phys)
{
    CHECK(pointer == raw_pixels || pointer == source_pixels);
    *phys = (unsigned long)pointer;
    return 0;
}
int ak_mem_dma_free(void *pointer) { free(pointer); return 0; }

int ak_tde_opt_scale(struct ak_tde_layer *source, struct ak_tde_layer *dest)
{
    CHECK(raw_locks == 1 && source->phyaddr == (unsigned long)source_pixels);
    CHECK(dest->phyaddr == (unsigned long)raw_pixels && dest->width == WIDTH && dest->height == HEIGHT);
    CHECK(source->format_param == GP_FORMAT_YUV420SP && dest->format_param == GP_FORMAT_YUV420P);
    /* A real transfer might partially overwrite the surface before failing. */
    raw_pixels[0] = fail_transfer ? 255 : source_pixels[0];
    return fail_transfer ? -1 : 0;
}
int ak_tde_opt_blit(struct ak_tde_layer *source, struct ak_tde_layer *dest)
{ return ak_tde_opt_scale(source, dest); }

int ak_venc_open(const struct venc_param *params, int *handle)
{
    CHECK(!raw_locks && encoder_opens == encoder_closes);
    CHECK(params->width == WIDTH && params->height == HEIGHT && params->enc_out_type == MJPEG_ENC_TYPE);
    encoder_opens++;
    *handle = 10;
    return 0;
}
int ak_venc_encode_frame(int handle, const unsigned char *frame, unsigned int size,
                         void *md, struct video_stream *stream)
{
    (void)md;
    CHECK(raw_locks == 1 && handle == 10 && frame == raw_pixels && size == RAW_BYTES);
    encoded_luma = frame[0];
    encodes++;
    stream->data = encoded_jpeg;
    stream->len = sizeof(encoded_jpeg);
    return 0;
}
int ak_venc_release_stream(int handle, struct video_stream *stream)
{
    CHECK(!raw_locks && handle == 10 && stream->data == encoded_jpeg);
    releases++;
    return 0;
}
int ak_venc_close(int handle) { CHECK(!raw_locks && handle == 10); encoder_closes++; return 0; }

IPC_REGISTER_STATUS tuya_ipc_register_status_get(void) { return E_IPC_ACTIVEATED; }
bool is_online_tuya_cloud(void) { return true; }
int tuya_dp_237_response_doorbell(BOOL_T state) { (void)state; CHECK(!raw_locks); return 0; }
OPERATE_RET tuya_ipc_notify_motion_detect(const CHAR_T *data, const UINT_T size,
                                          const NOTIFICATION_CONTENT_TYPE_E type)
{
    CHECK(!raw_locks && size == sizeof(encoded_jpeg) && type == NOTIFICATION_CONTENT_JPEG);
    CHECK(!memcmp(data, encoded_jpeg, size));
    pushed++;
    return 0;
}
OPERATE_RET tuya_ipc_notify_door_bell_press(const CHAR_T *data, const UINT_T size,
                                           const NOTIFICATION_CONTENT_TYPE_E type)
{ return tuya_ipc_notify_motion_detect(data, size, type); }
bool record_jpeg_event_push(char mode)
{ CHECK(!raw_locks && mode == REC_MODE_MANUAL); recorded++; return true; }
void detect_sd_free_space(void) { CHECK(!raw_locks); }
int media_record_delete(const media_record_snapshot *record)
{ (void)record; CHECK(false); return -1; }

static void run_worker(void)
{
    CHECK(pending_worker);
    thread_func worker = pending_worker;
    pending_worker = NULL;
    worker(pending_arg);
    CHECK(!raw_locks && !is_jpg_record_ing());
}

static bool publish_frame(void)
{
    const struct ak_vdec_frame frame = {
        .width = SOURCE_WIDTH,
        .height = SOURCE_HEIGHT,
        .data_type = AK_YUV420SP,
        .frame_obj.data = {
            .pitch_width = SOURCE_WIDTH,
            .pitch_height = SOURCE_HEIGHT,
            .data_size = sizeof(source_pixels),
            .data = source_pixels,
        },
    };
    return video_raw_push_frame(&frame);
}

static void run_capture_jobs(bool expect_frame)
{
    int before = encoder_opens, events = recorded, notifications = pushed, slept = waits;
    jpg_push_to_tuya(1);
    CHECK(jpg_record("capture.JPG", REC_MODE_MANUAL));
    run_worker();
    CHECK(send_tuya_record(REC_MODE_MOTION));
    run_worker();
    if (!expect_frame) {
        CHECK(encoder_opens == before && recorded == events && pushed == notifications);
        CHECK(access("capture.JPG", F_OK) != 0);
        CHECK(waits > slept && waits - slept <= 600);
        return;
    }
    CHECK(encoder_opens == before + 2 && recorded == events + 1 && pushed == notifications + 2);
    CHECK(encoder_opens == encoder_closes && encodes == releases && encoded_luma == FRAME_LUMA);
    unsigned char bytes[sizeof(encoded_jpeg) + 1];
    int fd = open("capture.JPG", O_RDONLY);
    CHECK(fd >= 0);
    CHECK(read(fd, bytes, sizeof(bytes)) == sizeof(encoded_jpeg));
    CHECK(!memcmp(bytes, encoded_jpeg, sizeof(encoded_jpeg)));
    CHECK(close(fd) == 0 && unlink("capture.JPG") == 0);
}

static void check_display_unpublished(void)
{
    unsigned char *display = video_raw_acquire();
    CHECK(display == raw_pixels);
    video_raw_release();
    CHECK(!video_raw_acquire_frame());
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    video_raw_init();
    if (!strcmp(argv[1], "capture-before-first-frame")) {
        run_capture_jobs(false);
        CHECK(!dma_allocations);
        check_display_unpublished();
        run_capture_jobs(false);
    } else if (!strcmp(argv[1], "capture-after-clear")) {
        CHECK(publish_frame());
        video_raw_clear();
        check_display_unpublished();
        run_capture_jobs(false);
    } else if (!strcmp(argv[1], "capture-after-tde-error")) {
        CHECK(publish_frame());
        fail_transfer = true;
        CHECK(!publish_frame());
        check_display_unpublished();
        run_capture_jobs(false);
        fail_transfer = false;
    } else {
        CHECK(!strcmp(argv[1], "capture-success"));
    }
    CHECK(publish_frame());
    run_capture_jobs(true);
    puts(argv[1]);
    return 0;
}
