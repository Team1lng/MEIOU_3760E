/* Check actual AVI parser ownership with a generated recording and OOM. */
#include <errno.h>
#include <fcntl.h>
#include <stdbool.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../src/api/video/avilib.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %d: %s\n", __LINE__, #c); exit(1); } } while (0)

static void *live[32];
static int calls, fail_at;
static unsigned int largest_alloc;
static unsigned int available_kib = 64 * 1024;
extern long AVI_errno;

FILE *__real_fopen(const char *path, const char *mode);
FILE *__wrap_fopen(const char *path, const char *mode)
{
    if (strcmp(path, "/proc/meminfo") != 0)
        return __real_fopen(path, mode);
    FILE *stream = tmpfile();
    CHECK(stream && fprintf(stream, "MemAvailable: %u kB\n", available_kib) > 0);
    rewind(stream);
    return stream;
}

long ak_get_os_timestamp(void) { return 0; }
void *ak_mem_alloc_(int module, unsigned int size, const char *func, long timestamp)
{
    (void)module;
    (void)func;
    (void)timestamp;
    if (size > largest_alloc) largest_alloc = size;
    if (++calls == fail_at) return NULL;
    void *ptr = malloc(size);
    CHECK(ptr);
    for (unsigned int i = 0; i < sizeof(live) / sizeof(live[0]); i++) {
        if (!live[i]) {
            live[i] = ptr;
            return ptr;
        }
    }
    abort();
}
int ak_mem_free(void *ptr)
{
    for (unsigned int i = 0; i < sizeof(live) / sizeof(live[0]); i++) {
        if (live[i] == ptr) {
            live[i] = NULL;
            break;
        }
    }
    free(ptr);
    return 0;
}
static void check_released(void)
{
    for (unsigned int i = 0; i < sizeof(live) / sizeof(live[0]); i++)
        CHECK(!live[i]);
}

static void write_avi(void)
{
    char data[8] = {1, 2, 3, 4, 5, 6, 7, 8};
    avi_t *avi = AVI_open_output_file("recording.AVI");
    CHECK(avi);
    AVI_set_video(avi, 32, 32, 25, "H264");
    AVI_set_audio(avi, 1, 8000, 16, 1, 0);
    CHECK(AVI_write_frame(avi, data, sizeof(data), 1) == 0);
    CHECK(AVI_write_audio(avi, data, sizeof(data)) == 0);
    CHECK(AVI_close(avi) == 0);
    check_released();
}

static void test_large_sequential(void)
{
    struct stat photo;
    int jpeg = open("source.jpg", O_RDONLY);
    CHECK(jpeg >= 0 && fstat(jpeg, &photo) == 0 && photo.st_size > 65536);
    char *picture = malloc(photo.st_size + 1);
    char *readback = malloc(photo.st_size);
    CHECK(picture && readback);
    size_t read_bytes = 0;
    while (read_bytes < photo.st_size) {
        ssize_t len = read(jpeg, picture + read_bytes, photo.st_size - read_bytes);
        CHECK(len > 0);
        read_bytes += len;
    }
    CHECK(close(jpeg) == 0);
    picture[photo.st_size] = 0; /* AVI writer's even-byte padding. */

    avi_t *avi = AVI_open_output_file("large.AVI");
    CHECK(avi);
    AVI_set_video(avi, 1024, 600, 25, "MJPG");
    AVI_set_audio(avi, 1, 16000, 16, 1, 0);
    CHECK(AVI_write_frame(avi, picture, photo.st_size, 1) == 0);
    char silence[16] = {0};
    for (int i = 0; i < 4096; i++)
        CHECK(AVI_write_audio(avi, silence, sizeof(silence)) == 0);
    CHECK(AVI_close(avi) == 0);
    check_released();

    largest_alloc = 0;
    avi = AVI_open_input_file("large.AVI", 0);
    CHECK(avi && !strcmp(AVI_video_compressor(avi), "MJPG"));
    CHECK(largest_alloc <= 2048 && !avi->idx && !avi->video_index && !avi->track[0].audio_index);
    off_t offset;
    size_t length;
    CHECK(AVI_next_video_chunk(avi, &offset, &length) == 1);
    CHECK(length == (size_t)photo.st_size);
    CHECK(pread(avi->fdes, readback, length, offset) == (ssize_t)length);
    CHECK(!memcmp(picture, readback, length));
    CHECK(AVI_next_video_chunk(avi, &offset, &length) == 2);
    CHECK(AVI_close(avi) == 0);
    free(readback);
    free(picture);
}

static unsigned int little32(const unsigned char *bytes)
{
    return bytes[0] | (unsigned int)bytes[1] << 8 |
        (unsigned int)bytes[2] << 16 | (unsigned int)bytes[3] << 24;
}

static void put_little32(unsigned char *bytes, unsigned int number)
{
    for (unsigned int i = 0; i < 4; i++)
        bytes[i] = (number >> (i * 8)) & 255;
}

static void test_extra_track(void)
{
    /* Repeat the writer's valid audio stream list to make a nine-track header. */
    unsigned char original[4096], multi[8192];
    int fd = open("recording.AVI", O_RDONLY);
    CHECK(fd >= 0);
    ssize_t bytes = read(fd, original, sizeof(original));
    CHECK(bytes > 2048 && close(fd) == 0 && !memcmp(original + 20, "hdrl", 4));
    unsigned int header_length = little32(original + 16);
    size_t end = 20 + header_length;
    size_t stream = 24;
    while (stream + 24 < end) {
        if (!memcmp(original + stream, "LIST", 4) &&
            !memcmp(original + stream + 8, "strlstrh", 8) &&
            !memcmp(original + stream + 20, "auds", 4))
            break;
        stream++;
    }
    CHECK(stream + 24 < end);
    size_t track_bytes = 8 + little32(original + stream + 4);
    CHECK(track_bytes <= end - stream && bytes + track_bytes * 8 <= sizeof(multi));

    memcpy(multi, original, end);
    for (unsigned int i = 0; i < 8; i++)
        memcpy(multi + end + i * track_bytes, original + stream, track_bytes);
    memcpy(multi + end + 8 * track_bytes, original + end, bytes - end);
    put_little32(multi + 4, little32(original + 4) + 8 * track_bytes);
    put_little32(multi + 16, header_length + 8 * track_bytes);

    fd = open("many-tracks.AVI", O_RDWR | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    size_t size = bytes + 8 * track_bytes;
    CHECK(write(fd, multi, size) == (ssize_t)size && lseek(fd, 0, SEEK_SET) == 0);
    CHECK(AVI_open_fd(fd, 0) == NULL);
    CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
}

enum { LARGE_FRAMES = 262145, HEADER_PADDING = 128 * 1024 };

static unsigned char *write_playback_avi(int frames, size_t *length)
{
    int jpeg = open("source.jpg", O_RDONLY);
    struct stat info;
    CHECK(jpeg >= 0 && fstat(jpeg, &info) == 0 && info.st_size > 65536 && info.st_size < 307200);
    *length = info.st_size;
    unsigned char *data = calloc(1, *length + 1);
    CHECK(data && read(jpeg, data, *length) == (ssize_t)*length && close(jpeg) == 0);
    avi_t *avi = AVI_open_output_file("playback.AVI");
    CHECK(avi);
    AVI_set_video(avi, 1024, 600, 25, "MJPG");
    AVI_set_audio(avi, 1, 16000, 16, 1, 0);
    CHECK(AVI_write_frame(avi, (char *)data, *length, 1) == 0);
    char first[] = {1, 2, 3, 4};
    char last[] = {5, 6, 7, 8};
    CHECK(AVI_write_audio(avi, first, sizeof(first)) == 0);
    for (int i = 1; i < frames - 1; i++)
        CHECK(AVI_dup_frame(avi) == 0);
    CHECK(AVI_write_frame(avi, (char *)data, *length, 0) == 0);
    CHECK(AVI_write_audio(avi, last, sizeof(last)) == 0);
    CHECK(AVI_close(avi) == 0);
    check_released();
    return data;
}

static void check_playback(const char *path, int frames, unsigned char *expected, size_t size)
{
    avi_t *avi = AVI_open_input_file(path, 1);
    CHECK(avi && AVI_video_frames(avi) == frames && AVI_audio_chunks(avi) == 2);
    CHECK(AVI_frame_size(avi, frames - 1) == (long)size &&
          AVI_get_video_position(avi, frames - 1) > AVI_get_video_position(avi, 0));
    char *actual = malloc(size);
    CHECK(actual);
    int keyframe;
    CHECK(AVI_set_video_position(avi, frames - 1) == 0);
    CHECK(AVI_read_frame(avi, actual, &keyframe) == (long)size && !keyframe);
    CHECK(memcmp(actual, expected, size) == 0);
    CHECK(AVI_set_video_position(avi, 0) == 0);
    CHECK(AVI_read_frame(avi, actual, &keyframe) == (long)size && keyframe);
    CHECK(memcmp(actual, expected, size) == 0);
    char audio[4];
    CHECK(AVI_set_audio_position(avi, 2) == 0);
    CHECK(AVI_read_audio(avi, audio, sizeof(audio)) == sizeof(audio));
    CHECK(!memcmp(audio, (char[]){3, 4, 5, 6}, sizeof(audio)));
    CHECK(AVI_set_audio_position(avi, 6) == 0);
    CHECK(AVI_read_audio(avi, audio, sizeof(audio)) == 2 && audio[0] == 7 && audio[1] == 8);
    CHECK(AVI_close(avi) == 0);
    free(actual);
}

static void test_large_index(bool low_memory)
{
    size_t size;
    unsigned char *data = write_playback_avi(LARGE_FRAMES, &size);
    largest_alloc = 0;
    if (low_memory) {
        available_kib = 256;
        CHECK(AVI_open_input_file("playback.AVI", 1) == NULL && AVI_errno == AVI_ERR_NO_MEM);
        CHECK(largest_alloc < available_kib * 1024);
    } else {
        check_playback("playback.AVI", LARGE_FRAMES, data, size);
    }
    free(data);
}

static void test_large_header(void)
{
    size_t size;
    unsigned char *data = write_playback_avi(2, &size);
    avi_t *scan = AVI_open_input_file("playback.AVI", 0);
    CHECK(scan);
    off_t index = scan->movi_end;
    CHECK(AVI_close(scan) == 0);

    int original = open("playback.AVI", O_RDONLY);
    struct stat info;
    CHECK(original >= 0 && fstat(original, &info) == 0);
    unsigned char *file = malloc(info.st_size);
    CHECK(file && read(original, file, info.st_size) == info.st_size && close(original) == 0);
    CHECK(!memcmp(file + 20, "hdrl", 4) && !memcmp(file + index, "idx1", 4));
    unsigned int hdrl = little32(file + 16);
    size_t header_end = 20 + hdrl;
    unsigned int idx_size = little32(file + index + 4);
    CHECK(index + 8 + idx_size == info.st_size && idx_size == 4 * 16);
    /* Add a legal optional JUNK member to hdrl and adjust absolute idx1 offsets. */
    unsigned char junk[8] = {'J', 'U', 'N', 'K'};
    put_little32(junk + 4, HEADER_PADDING);
    unsigned int extra = sizeof(junk) + HEADER_PADDING;
    put_little32(file + 4, little32(file + 4) + extra);
    put_little32(file + 16, hdrl + extra);
    for (off_t row = index + 8; row < info.st_size; row += 16) {
        unsigned int pos = little32(file + row + 8);
        CHECK(pos >= 2048);
        put_little32(file + row + 8, pos + extra);
    }
    int fd = open("large-header.AVI", O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0 && write(fd, file, header_end) == (ssize_t)header_end);
    CHECK(write(fd, junk, sizeof(junk)) == sizeof(junk));
    CHECK(lseek(fd, HEADER_PADDING, SEEK_CUR) == (off_t)header_end + extra);
    CHECK(write(fd, file + header_end, info.st_size - header_end) == info.st_size - header_end);
    CHECK(close(fd) == 0);
    free(file);
    check_playback("large-header.AVI", 2, data, size);
    free(data);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    write_avi();
    if (!strcmp(argv[1], "avi-audio-index-allocation")) {
        calls = 0;
        avi_t *avi = AVI_open_input_file("recording.AVI", 1);
        CHECK(avi && AVI_video_frames(avi) == 1 && AVI_audio_chunks(avi) == 1);
        CHECK(AVI_close(avi) == 0);
        check_released();
        /* The last mandatory allocation is the buffered audio index. */
        fail_at = calls;
        calls = 0;
        CHECK(AVI_open_input_file("recording.AVI", 1) == NULL);
    } else if (!strcmp(argv[1], "avi-truncated-header")) {
        CHECK(truncate("recording.AVI", 64) == 0);
        CHECK(AVI_open_input_file("recording.AVI", 1) == NULL);
    } else if (!strcmp(argv[1], "avi-rebuild-index")) {
        avi_t *avi = AVI_open_input_file("recording.AVI", 0);
        CHECK(avi);
        off_t end = avi->movi_end;
        CHECK(AVI_close(avi) == 0 && truncate("recording.AVI", end) == 0);
        avi = AVI_open_input_file("recording.AVI", 1);
        CHECK(avi && AVI_video_frames(avi) == 1 && AVI_audio_chunks(avi) == 1);
        char frame[8];
        int keyframe;
        CHECK(AVI_read_frame(avi, frame, &keyframe) == sizeof(frame));
        CHECK(frame[0] == 1 && frame[7] == 8);
        CHECK(AVI_close(avi) == 0);
    } else if (!strcmp(argv[1], "avi-large-sequential")) {
        test_large_sequential();
    } else if (!strcmp(argv[1], "avi-extra-track")) {
        test_extra_track();
    } else if (!strcmp(argv[1], "avi-playback-large-index")) {
        test_large_index(false);
    } else if (!strcmp(argv[1], "avi-playback-low-memory")) {
        test_large_index(true);
    } else if (!strcmp(argv[1], "avi-playback-large-header")) {
        test_large_header();
    } else {
        CHECK(!strcmp(argv[1], "avi-fd-parse-failure"));
        CHECK(truncate("recording.AVI", 1) == 0);
        int fd = open("recording.AVI", O_RDONLY);
        CHECK(fd >= 0);
        CHECK(AVI_open_fd(fd, 1) == NULL);
        CHECK(fcntl(fd, F_GETFD) == -1 && errno == EBADF);
    }
    check_released();
    puts(argv[1]);
    return 0;
}
