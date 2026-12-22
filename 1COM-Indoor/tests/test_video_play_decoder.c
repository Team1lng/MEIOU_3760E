#include <stdio.h>
#include <stdlib.h>
#include "../src/api/video/video_play.c"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
static int h264_calls, jpeg_calls, fail_acquire, joins;
int media_thumb_playback_acquire(enum encode_output_type type)
{
    if (type == H264_ENC_TYPE) { h264_calls++; return fail_acquire ? -1 : 11; }
    CHECK(type == MJPEG_ENC_TYPE); jpeg_calls++; return fail_acquire ? -1 : 22;
}
int ak_thread_join(ak_pthread_t id) { CHECK(id == 77); joins++; return 0; }

int main(void)
{
    int limit;
    CHECK(video_play_decoder_get("MJPG", &limit) == 22 && limit == 307200);
    CHECK(jpeg_calls == 1 && h264_calls == 0);
    CHECK(video_play_decoder_get("H264", &limit) == 11 && limit == 4*1024*1024);
    CHECK(h264_calls == 1 && jpeg_calls == 1);
    CHECK(video_play_decoder_get("BAD!", &limit) == -1);
    CHECK(video_play_decoder_get(NULL, &limit) == -1);
    CHECK(h264_calls == 1 && jpeg_calls == 1);
    fail_acquire = 1;
    CHECK(video_play_decoder_get("H264", &limit) == -1 && h264_calls == 2);
    /* A failed decoder can exit its worker before the UI calls stop. */
    thread_id = 77;
    video_play_task_run = false;
    CHECK(video_play_stop());
    CHECK(joins == 1 && thread_id == 0);
    CHECK(!video_play_stop() && joins == 1);
    puts("PASS playback codec selection and open failure");
    return 0;
}
