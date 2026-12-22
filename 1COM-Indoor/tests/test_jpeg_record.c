/* Exercise the actual capture workers with a simulated raw surface and encoder. */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "file_api.h"

static ssize_t test_write(int fd, const void *data, size_t length);
static int test_sync(int fd);
static int test_system(const char *command);
#define write test_write
#define fsync test_sync
#define system test_system
#include "../src/api/video/jpeg_record.c"
#undef write
#undef fsync
#undef system
#include "ak_tde.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); exit(1); } } while (0)

extern bool jpg_record_indexed(const char *path, char mode,
                               const media_record_snapshot *record) __attribute__((weak));

static thread_func pending_worker;
static void *pending_arg;
static bool thread_failure, no_frame, lose_frame, bad_stream, raw_locked;
static bool encode_failure, open_failure, invalid_handle, fail_write, fail_sync, short_write;
static int sleeps, acquired, released, opened, encoded, closed, stream_released;
static int recorded, removed, pushed, write_calls;
static const unsigned char encoded_jpeg[] = {0xff, 0xd8, 0x1, 0x2, 0x3, 0xff, 0xd9};
static unsigned char raw_frame[1];

int ak_thread_create(ak_pthread_t *id, thread_func fn, void *arg, int stack, int priority)
{
    (void)stack;
    (void)priority;
    if (thread_failure) return -1;
    CHECK(pending_worker == NULL);
    *id = 11;
    pending_worker = fn;
    pending_arg = arg;
    return 0;
}
int ak_thread_detach(ak_pthread_t id) { CHECK(id == 11); return 0; }
void ak_thread_exit(void) {}
void ak_sleep_ms(const int ms) { CHECK(ms == 1 && !raw_locked); sleeps++; }
static void run_worker(void)
{
    CHECK(pending_worker != NULL);
    thread_func fn = pending_worker;
    pending_worker = NULL;
    fn(pending_arg);
}
unsigned char *video_raw_acquire_frame(void)
{
    CHECK(!raw_locked);
    if (no_frame || (lose_frame && acquired > 0)) return NULL;
    raw_locked = true;
    acquired++;
    return raw_frame;
}
void video_raw_release(void)
{ CHECK(raw_locked); raw_locked = false; released++; }
unsigned char *video_raw_lcd_get(unsigned long long *timestamp)
{ (void)timestamp; return no_frame ? NULL : raw_frame; }
bool get_video_data_display_state(void) { return !no_frame; }

int ak_venc_open(const struct venc_param *param, int *handle)
{
    CHECK(!raw_locked && param->width == 1024 && param->height == 600);
    CHECK(param->enc_out_type == MJPEG_ENC_TYPE);
    *handle = invalid_handle ? -1 : 10;
    if (open_failure) return -1;
    opened += !invalid_handle;
    return 0;
}
int ak_venc_encode_frame(int handle, const unsigned char *frame, unsigned int size,
                         void *md, struct video_stream *stream)
{
    (void)md;
    CHECK(opened == closed + 1 && handle == 10);
    CHECK(raw_locked && frame == raw_frame && size == 1024 * 600 * 3 / 2);
    encoded++;
    if (encode_failure) return -1;
    stream->data = bad_stream ? NULL : (unsigned char *)encoded_jpeg;
    stream->len = bad_stream ? 0 : sizeof(encoded_jpeg);
    return 0;
}
int ak_venc_release_stream(int handle, struct video_stream *stream)
{
    CHECK(!raw_locked && handle == 10 && !encode_failure);
    CHECK(stream->data == encoded_jpeg || bad_stream);
    stream_released++;
    return 0;
}
int ak_venc_close(int handle)
{ CHECK(!raw_locked && handle == 10 && opened == closed + 1); closed++; return 0; }
int ak_mem_dma_vaddr2paddr(void *ptr, unsigned long *address)
{ (void)ptr; *address = 1; return 0; }
int ak_tde_opt_blit(struct ak_tde_layer *src, struct ak_tde_layer *dst)
{ (void)src; (void)dst; return -1; }

IPC_REGISTER_STATUS tuya_ipc_register_status_get(void) { return E_IPC_ACTIVEATED; }
bool is_online_tuya_cloud(void) { return true; }
int tuya_dp_237_response_doorbell(BOOL_T state) { (void)state; CHECK(!raw_locked); return 0; }
OPERATE_RET tuya_ipc_notify_motion_detect(const CHAR_T *data, const UINT_T size,
                                          const NOTIFICATION_CONTENT_TYPE_E type)
{
    CHECK(!raw_locked && size == sizeof(encoded_jpeg) && type == NOTIFICATION_CONTENT_JPEG);
    CHECK(!memcmp(data, encoded_jpeg, size));
    pushed++;
    return 0;
}
OPERATE_RET tuya_ipc_notify_door_bell_press(const CHAR_T *data, const UINT_T size,
                                           const NOTIFICATION_CONTENT_TYPE_E type)
{ return tuya_ipc_notify_motion_detect(data, size, type); }

bool record_jpeg_event_push(char mode)
{ CHECK(mode == REC_MODE_MANUAL && !raw_locked); recorded++; return true; }
void detect_sd_free_space(void) { CHECK(!raw_locked); }
int media_record_delete(const media_record_snapshot *record)
{ CHECK(record->epoch == 123 && !raw_locked); removed++; return 0; }
static int test_system(const char *command) { (void)command; CHECK(!raw_locked); return 0; }

static ssize_t test_write(int fd, const void *data, size_t length)
{
    CHECK(!raw_locked);
    write_calls++;
    if (short_write && write_calls == 1) { errno = EINTR; return -1; }
    if (fail_write) { errno = ENOSPC; return -1; }
    return write(fd, data, short_write && length > 2 ? 2 : length);
}

static int test_sync(int fd)
{
    CHECK(!raw_locked);
    if (fail_sync) { errno = EIO; return -1; }
    return fsync(fd);
}

static void check_picture(const char *path)
{
    unsigned char buffer[32];
    int fd = open(path, O_RDONLY);
    CHECK(fd >= 0);
    CHECK(read(fd, buffer, sizeof(buffer)) == sizeof(encoded_jpeg));
    CHECK(!memcmp(buffer, encoded_jpeg, sizeof(encoded_jpeg)));
    CHECK(close(fd) == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *name = argv[1];
    const char *path = "capture.jpg";
    bool push_only = !strncmp(name, "push-", 5);
    bool thread_case = strstr(name, "thread-failure") != NULL;
    bool indexed = !strcmp(name, "indexed-rollback");
    bool cancel = !strcmp(name, "record-cancel");
    bool success = strstr(name, "success") != NULL;
    thread_failure = thread_case;
    no_frame = strstr(name, "missing-frame") != NULL;
    lose_frame = strstr(name, "vanishing-frame") != NULL;
    open_failure = strstr(name, "open-failure") != NULL;
    invalid_handle = strstr(name, "invalid-handle") != NULL;
    encode_failure = strstr(name, "encode-failure") != NULL;
    bad_stream = strstr(name, "empty-stream") != NULL;
    fail_write = strstr(name, "write-failure") != NULL || indexed;
    fail_sync = strstr(name, "sync-failure") != NULL;
    short_write = success;

    if (indexed) {
        media_record_snapshot snapshot = {.epoch = 123};
        CHECK(jpg_record_indexed != NULL);
        CHECK(jpg_record_indexed(path, REC_MODE_MANUAL, &snapshot));
    } else if (push_only) {
        CHECK(send_tuya_record(REC_MODE_MOTION) == !thread_case);
    } else {
        jpg_push_to_tuya(1);
        CHECK(jpg_record(path, REC_MODE_MANUAL) == !thread_case);
    }
    if (cancel) {
        CHECK(close_jpg_record());
        CHECK(!jpg_record(path, REC_MODE_MANUAL));
    }
    if (!thread_case) run_worker();
    CHECK(!is_jpg_record_ing() && !is_send_tuya_jgp());
    CHECK(!raw_locked && acquired == released && opened == closed);
    if (no_frame) CHECK(sleeps > 0 && sleeps <= 300 && encoded == 0);
    if (lose_frame) CHECK(opened == 1 && encoded == 0);
    if (open_failure || invalid_handle) CHECK(!encoded && !closed);
    CHECK(stream_released == (encode_failure ? 0 : encoded));
    CHECK(removed == (indexed ? 1 : 0));
    CHECK(pushed == (success ? 1 : 0));
    CHECK(recorded == (success && !push_only ? 1 : 0));
    if (success && !push_only) {
        check_picture(path);
        CHECK(unlink(path) == 0);
    } else {
        CHECK(access(path, F_OK) != 0);
    }

    /* A later job can acquire the same worker slot after any outcome. */
    no_frame = lose_frame = thread_failure = open_failure = invalid_handle = false;
    encode_failure = bad_stream = fail_write = fail_sync = false;
    CHECK(jpg_record(path, REC_MODE_MANUAL));
    run_worker();
    CHECK(!is_jpg_record_ing() && !raw_locked && opened == closed);
    check_picture(path);
    CHECK(unlink(path) == 0);
    puts(argv[1]);
    return 0;
}
