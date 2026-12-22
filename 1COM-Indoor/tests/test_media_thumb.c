/* Test real session/getter code with real pthreads and a simulated codec API. */
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include <errno.h>
#include <fcntl.h>
#include <sys/stat.h>
#include <time.h>
static ssize_t test_pread(int fd, void *buf, size_t count, off_t offset);
static int test_clock_gettime(clockid_t clock, struct timespec *time);
static int test_fstat(int fd, struct stat *info);
#define pread test_pread
#define clock_gettime test_clock_gettime
#define fstat test_fstat
#include "../src/api/video/media_thumb.c"
#undef pread
#undef clock_gettime
#undef fstat
#include "ak_tde.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static int open_count, close_count, fail_codec = -1, fail_thread, stall_finish;
static pthread_mutex_t close_gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t close_condition = PTHREAD_COND_INITIALIZER;
static int block_close, entered_close, allow_close;
static int codec[32], alive[32];
static int last_frame_count, last_stream_size;
static int send_calls, sent_bytes, send_mode, frame_ready, frame_delay;
static int released, draws, fail_draw, disable_frame, fail_release;
static int allocation, deallocation, fail_alloc;
static int fstat_calls, input_fd = -1, read_calls, read_short, read_eof;
static int close_avi, avi_short, avi_calls, limit_scan, scan_keyframe, avi_oversize;
static unsigned int clock_ms = 1;
static unsigned char sample_idr[] = {0, 0, 0, 1, 0x65, 0x41, 0x42};
static unsigned char sample_sps[] = {0, 0, 1, 0x67, 0x43, 0x44, 0x45};
static unsigned char sample_p_frame[] = {0, 0, 1, 0x61, 0x43, 0x44, 0x45};
static unsigned char *expected_jpeg;
static size_t jpeg_length;
static unsigned char sample_jpg[] = {0xff, 0xd8, 0xf1, 0xf2, 0xf3, 0xff, 0xd9};

int ak_thread_mutex_init(ak_mutex_t *m, ak_mutexattr_t *a) { return pthread_mutex_init(m, a); }
int ak_thread_mutex_lock(ak_mutex_t *m) { return pthread_mutex_lock(m); }
int ak_thread_mutex_unlock(ak_mutex_t *m) { return pthread_mutex_unlock(m); }
int ak_thread_create(ak_pthread_t *id, thread_func fn, void *arg, int stack, int priority)
{ (void)stack; (void)priority; return fail_thread ? -1 : pthread_create(id, NULL, fn, arg); }
int ak_thread_detach(ak_pthread_t id) { return pthread_detach(id); }
void ak_thread_exit(void) {}
void ak_sleep_ms(const int ms) { (void)ms; usleep(100); }
int ak_vdec_open(const struct ak_vdec_param *p, int *handle)
{
    if ((int)p->vdec_type == fail_codec) return -1;
    int id = ++open_count; CHECK(id < 32); CHECK(p->sc_width == 1920 && p->sc_height == 1080);
    codec[id] = p->vdec_type; alive[id] = 1; *handle = id;
    last_frame_count = p->frame_buf_num; last_stream_size = p->stream_buf_size;
    return 0;
}
int ak_vdec_close(int handle)
{
    CHECK(handle > 0 && handle < 32 && alive[handle]);
    pthread_mutex_lock(&close_gate);
    if (block_close) {
        entered_close = 1; pthread_cond_broadcast(&close_condition);
        while (!allow_close) pthread_cond_wait(&close_condition, &close_gate);
    }
    pthread_mutex_unlock(&close_gate);
    alive[handle] = 0; close_count++; return 0;
}
int ak_vdec_get_frame(int handle, struct ak_vdec_frame *frame)
{
    CHECK(handle > 0 && handle < 32 && alive[handle]);
    if (!frame_ready || disable_frame) return -1;
    if (frame_delay > 0) { frame_delay--; return -1; }
    frame_ready = 0;
    frame->width = 32;
    frame->height = 32;
    frame->frame_obj.data.data = sample_jpg;
    return 0;
}
int ak_vdec_release_frame(int handle, struct ak_vdec_frame *frame)
{ (void)frame; CHECK(handle > 0 && handle < 32 && alive[handle]); released++; return fail_release ? -1 : 0; }
int ak_vdec_send_stream(int handle, const unsigned char *data, unsigned int len,
                       enum block_mode block, int *sent)
{
    CHECK(handle > 0 && handle < 32 && alive[handle] && block == NONBLOCK);
    CHECK(++send_calls <= 1200);
    *sent = 0;
    if (send_mode == 1) return 0;
    if (send_mode == 2) { *sent = len; return -1; }
    if (send_mode == 3) { *sent = len + 1; return 0; }
    if (send_mode == 4) { *sent = len - 1; return 0; }
    if (codec[handle] == H264_ENC_TYPE) {
        CHECK(len == sizeof(sample_idr));
        CHECK(!memcmp(data, sample_idr, len) || !memcmp(data, sample_sps, len));
        frame_ready = !memcmp(data, sample_idr, len);
    } else {
        CHECK(len == jpeg_length && !memcmp(data, expected_jpeg, len));
        frame_ready = true;
    }
    *sent = len;
    sent_bytes += len;
    return 0;
}
int ak_vdec_frame_decode(int handle)
{ CHECK(handle > 0 && handle < 32 && alive[handle]); return 0; }
int ak_vdec_end_stream(int handle)
{ CHECK(handle > 0 && handle < 32 && alive[handle]); return 0; }
int ak_vdec_get_decode_finish(int handle, int *finished)
{ CHECK(handle > 0 && handle < 32 && alive[handle]); *finished = !stall_finish; return 0; }
int ak_vdec_clear_buff(int handle)
{ CHECK(handle > 0 && handle < 32 && alive[handle]); return 0; }

long ak_get_os_timestamp(void) { return 0; }
void *ak_mem_alloc_(int module, unsigned int len, const char *func, long time)
{
    CHECK(module == MODULE_ID_VDEC);
    (void)func;
    (void)time;
    allocation++;
    return fail_alloc ? NULL : malloc(len);
}
int ak_mem_free(void *pointer) { deallocation++; free(pointer); return 0; }
/* Ownership is exercised with the real raw buffer in test_video_dma_order. */
static unsigned char display_buffer;
unsigned char *video_raw_acquire(void) { return &display_buffer; }
void video_raw_release(void) {}
int ak_mem_dma_vaddr2paddr(void *ptr, unsigned long *address)
{ (void)ptr; *address = 1; return 0; }
unsigned long system_bg_phyaddres_get(void) { return 2; }
int ak_tde_opt_scale(struct ak_tde_layer *src, struct ak_tde_layer *dst)
{ (void)src; (void)dst; draws++; return fail_draw ? -1 : 0; }
bool system_bg_draw_frame(const struct ak_vdec_frame *frame, int x, int y, int w, int h)
{
    CHECK(frame->width == 32 && frame->frame_obj.data.data == sample_jpg);
    CHECK(x == 0 && y == 0 && w == 32 && h == 32);
    draws++;
    return !fail_draw;
}

static int test_fstat(int fd, struct stat *info)
{ fstat_calls++; input_fd = fd; return fstat(fd, info); }
static int test_clock_gettime(clockid_t clock, struct timespec *time)
{
    if (!limit_scan) return clock_gettime(clock, time);
    CHECK(clock == CLOCK_MONOTONIC);
    time->tv_sec = clock_ms / 1000;
    time->tv_nsec = (clock_ms % 1000) * 1000000L;
    return 0;
}

static ssize_t test_pread(int fd, void *buffer, size_t count, off_t offset)
{
    CHECK(buffer && count <= 32768);
    read_calls++;
    if (read_short && read_calls == 1) { errno = EINTR; return -1; }
    if (read_eof || (avi_short && offset > 0)) return 0;
    if (avi_short && count > 2) count = 2;
    return pread(fd, buffer, read_short && count > 2 ? 2 : count, offset);
}

avi_t *AVI_open_input_file(const char *path, int get_index)
{
    CHECK(!get_index);
    avi_t *avi = calloc(1, sizeof(*avi));
    CHECK(avi);
    avi->fdes = open(path, O_RDONLY);
    CHECK(avi->fdes >= 0);
    return avi;
}
char *AVI_video_compressor(avi_t *avi) { (void)avi; return "H264"; }
int AVI_next_video_chunk(avi_t *avi, off_t *offset, size_t *length)
{
    (void)avi;
    if (limit_scan) {
        clock_ms += 250;
        CHECK(++avi_calls <= 8);
        *offset = 0;
    } else {
        if (avi_calls >= (scan_keyframe ? 3 : 1)) return 0;
        *offset = avi_calls++ * sizeof(sample_idr);
    }
    *length = avi_oversize ? 4 * 1024 * 1024 + 1 : sizeof(sample_idr);
    return 1;
}
int AVI_close(avi_t *avi)
{
    close_avi++;
    CHECK(close(avi->fdes) == 0);
    free(avi);
    return 0;
}

static void open_session(void)
{
    CHECK(media_thumb_device_open(1920, 1080));
    CHECK(video_thumb_wait_ready());
}
static void close_session(void)
{
    CHECK(media_thumb_device_close());
    CHECK(media_h264_decode_handle_id_get() == -1);
    CHECK(media_mjpeg_decode_handle_id_get() == -1);
    CHECK(media_thumb_wait_thread_quit());
    CHECK(close_count == open_count);
}

static bool shutdown_gate;
int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (!strcmp(argv[1], "shutdown-gate")) {
        shutdown_gate = true;
        CHECK(!media_thumb_device_open(1920, 1080) && open_count == 0);
        shutdown_gate = false; open_session();
        shutdown_gate = true;
        CHECK(media_h264_decode_handle_id_get() == -1 && open_count == 0);
        shutdown_gate = false;
        CHECK(media_h264_decode_handle_id_get() >= 0); close_session();
        return 0;
    }
    if (strcmp(argv[1], "thread-failure") == 0) {
        fail_thread = 1;
        CHECK(!media_thumb_device_open(1920, 1080));
        CHECK(!madia_thumb_task_run && !media_thumb_thread && !media_decode_device_ready);
        fail_thread = 0;
        open_session(); close_session();
    } else if (strncmp(argv[1], "load-", 5) == 0) {
        const char *test = argv[1] + 5;
        const bool video = strncmp(test, "avi-", 4) == 0;
        const char *path = video ? "test.AVI" : "test.JPG";
        bool oversize = !strcmp(test, "jpeg-oversize");
        bool jpeg_large = !strcmp(test, "jpeg-large");
        avi_oversize = !strcmp(test, "avi-oversize");
        limit_scan = !strcmp(test, "avi-scan-timeout");
        scan_keyframe = !strcmp(test, "avi-find-keyframe");
        if (video || !jpeg_large) {
            int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
            CHECK(fd >= 0);
            if (video) {
                if (limit_scan || scan_keyframe)
                    CHECK(write(fd, sample_p_frame, sizeof(sample_p_frame)) == sizeof(sample_p_frame));
                if (scan_keyframe)
                    CHECK(write(fd, sample_sps, sizeof(sample_sps)) == sizeof(sample_sps));
                if (!limit_scan)
                    CHECK(write(fd, sample_idr, sizeof(sample_idr)) == sizeof(sample_idr));
            } else {
                CHECK(write(fd, sample_jpg, sizeof(sample_jpg)) == sizeof(sample_jpg));
                if (oversize) CHECK(ftruncate(fd, 307201) == 0);
            }
            CHECK(close(fd) == 0);
        }
        expected_jpeg = sample_jpg;
        jpeg_length = sizeof(sample_jpg);
        if (jpeg_large) {
            int fd = open(path, O_RDONLY);
            struct stat info;
            CHECK(fd >= 0 && fstat(fd, &info) == 0 && info.st_size > 65536 && info.st_size <= 307200);
            jpeg_length = info.st_size;
            expected_jpeg = malloc(jpeg_length);
            size_t loaded = 0;
            while (loaded < jpeg_length) {
                ssize_t count = read(fd, expected_jpeg + loaded, jpeg_length - loaded);
                CHECK(count > 0);
                loaded += count;
            }
            CHECK(close(fd) == 0);
        }
        read_short = !strcmp(test, "jpeg-short-reads");
        read_eof = !strcmp(test, "jpeg-eof");
        fail_alloc = !strcmp(test, "jpeg-allocation") || !strcmp(test, "avi-allocation");
        fail_draw = !strcmp(test, "jpeg-draw-failure") || !strcmp(test, "avi-draw-failure");
        fail_release = !strcmp(test, "jpeg-release-failure");
        disable_frame = !strcmp(test, "avi-no-frame") || !strcmp(test, "jpeg-no-frame");
        avi_short = !strcmp(test, "avi-short");
        if (!strcmp(test, "jpeg-send-stall")) send_mode = 1;
        if (!strcmp(test, "jpeg-send-error")) send_mode = 2;
        if (!strcmp(test, "jpeg-send-bad-count")) send_mode = 3;
        if (!strcmp(test, "jpeg-send-partial")) send_mode = 4;
        if (read_short || !strcmp(test, "avi-delayed")) frame_delay = 2;

        open_session();
        bool expected = read_short || jpeg_large || scan_keyframe || !strcmp(test, "avi-delayed");
        CHECK(media_thumb_load(0, 0, 32, 32, path) == expected);
        bool presented = expected || fail_draw || fail_release;
        CHECK(draws == presented && released == presented);
        CHECK(allocation == (!oversize && !avi_oversize));
        CHECK(deallocation == (!fail_alloc && !oversize && !avi_oversize));
        if (oversize || avi_oversize) CHECK(read_calls == 0 && send_calls == 0);
        if (limit_scan) CHECK(avi_calls >= 2 && send_calls == 0);
        if (scan_keyframe) CHECK(avi_calls == 3 && send_calls == 2);
        if (send_mode == 4) CHECK(send_calls == 1);
        if (jpeg_large) CHECK(read_calls > 2 && send_calls == 1);
        if (fail_release) {
            CHECK(media_mjpeg_decode_handle_id_get() == -1 && close_count == 0);
            fail_release = 0;
        }
        if (video) {
            CHECK(close_avi == 1);
        } else {
            CHECK(fstat_calls == 1 && fcntl(input_fd, F_GETFD) == -1 && errno == EBADF);
            CHECK(!fail_alloc || read_calls == 0);
            if (!read_eof && !fail_alloc && !oversize && send_mode == 0)
                CHECK(sent_bytes == jpeg_length);
        }
        if (send_mode == 1) CHECK(send_calls > 1 && send_calls <= 1000);
        close_session();
        CHECK(unlink(path) == 0);
        if (jpeg_large) free(expected_jpeg);
    } else {
        open_session();
        CHECK(open_count == 0); /* Opening a browsing session must not preallocate both codecs. */
        if (strcmp(argv[1], "jpeg-only") == 0) {
            int handle = media_mjpeg_decode_handle_id_get();
            CHECK(handle > 0 && codec[handle] == MJPEG_ENC_TYPE);
            CHECK(last_frame_count == 2 && last_stream_size == 307200);
            CHECK(media_mjpeg_decode_handle_id_get() == handle && open_count == 1);
            CHECK(media_h264_handle_id == -1);
        } else if (strcmp(argv[1], "h264-only") == 0) {
            int handle = media_h264_decode_handle_id_get();
            CHECK(handle > 0 && codec[handle] == H264_ENC_TYPE);
            CHECK(last_frame_count == 3 && last_stream_size == 4 * 1024 * 1024);
            CHECK(media_h264_decode_handle_id_get() == handle && open_count == 1);
            CHECK(media_mjpeg_handle_id == -1);
        } else if (strcmp(argv[1], "mixed") == 0) {
            int jpeg = media_mjpeg_decode_handle_id_get();
            int h264 = media_h264_decode_handle_id_get();
            CHECK(jpeg > 0 && h264 > 0 && jpeg != h264 && open_count == 2);
            CHECK(alive[jpeg] && alive[h264]);
            CHECK(media_mjpeg_decode_handle_id_get() == jpeg && open_count == 2);
        } else if (strcmp(argv[1], "open-failure") == 0) {
            fail_codec = MJPEG_ENC_TYPE;
            CHECK(media_mjpeg_decode_handle_id_get() == -1 && open_count == 0);
            fail_codec = -1;
            CHECK(media_mjpeg_decode_handle_id_get() > 0 && open_count == 1);
        } else if (strcmp(argv[1], "drain-timeout") == 0) {
            int handle = media_mjpeg_decode_handle_id_get();
            stall_finish = 1;
            CHECK(!media_thumb_decode_clear(handle));
            stall_finish = 0;
        } else if (strcmp(argv[1], "playback-lease") == 0) {
            int handle = media_thumb_playback_acquire(H264_ENC_TYPE);
            CHECK(handle > 0 && media_thumb_playback_acquire(H264_ENC_TYPE) == -1);
            CHECK(media_h264_decode_handle_id_get() == -1);
            media_thumb_playback_invalidate(handle);
            CHECK(media_thumb_device_close());
            usleep(20000);
            CHECK(close_count == 0);
            media_thumb_playback_release(handle);
            CHECK(media_thumb_wait_thread_quit() && close_count == 1);
            open_session();
            CHECK(media_h264_decode_handle_id_get() > handle);
            close_session();
            puts("PASS thumbnail playback-lease"); return 0;
        } else if (strcmp(argv[1], "close-lock") == 0) {
            CHECK(media_mjpeg_decode_handle_id_get() > 0);
            pthread_mutex_lock(&close_gate); block_close = 1; pthread_mutex_unlock(&close_gate);
            CHECK(media_thumb_device_close());
            pthread_mutex_lock(&close_gate);
            while (!entered_close) pthread_cond_wait(&close_condition, &close_gate);
            pthread_mutex_unlock(&close_gate);
            /* State queries must remain available while the SDK closes. */
            CHECK(pthread_mutex_trylock(&media_thumb_mutex) == 0);
            CHECK(!media_decode_device_ready && media_thumb_thread);
            pthread_mutex_unlock(&media_thumb_mutex);
            CHECK(!media_thumb_wait_thread_quit());
            CHECK(media_mjpeg_decode_handle_id_get() == -1);
            pthread_mutex_lock(&close_gate); allow_close = 1; pthread_cond_broadcast(&close_condition); pthread_mutex_unlock(&close_gate);
            CHECK(media_thumb_wait_thread_quit() && close_count == open_count);
            puts("PASS thumbnail close-lock"); return 0;
        }
        close_session();
        open_session();
        CHECK(close_count == open_count);
        close_session();
    }
    printf("PASS thumbnail %s\n", argv[1]);
    return 0;
}

/* Existing suites run outside monitor shutdown. */
bool monitor_shutdown_busy(void) { return shutdown_gate; }
