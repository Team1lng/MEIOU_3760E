/* Run the actual playback owner, packet feeder and frame workers with pthreads. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "../src/api/video/video_play.c"

#define CHECK(c) do { if (!(c)) { fprintf(stderr,"FAIL %d: %s\n",__LINE__,#c); exit(1); } } while (0)

enum worker { OWNER, FRAME, VIDEO, AUDIO, NUM_WORKERS };
static int fail_worker = -1;
static pthread_mutex_t registry = PTHREAD_MUTEX_INITIALIZER;
static pthread_t tids[NUM_WORKERS];
static bool live[NUM_WORKERS];
static atomic_int attempted[NUM_WORKERS], joined[NUM_WORKERS], bad_joins;
static atomic_int opened, closed, borrowed, returned, invalidated;
static atomic_int packets, ready_frames, frame_releases, published, mode_changes;
static atomic_int packet_allocations, packet_frees;
static atomic_bool invalid_frame, fail_release, with_audio, audio_open_fails;
static atomic_bool freeze_open, enter_open, send_waits_for_drain;
static avi_t fixture;
static int packet_size = 4;
static bool jpeg, packet_oom, short_packet;
static atomic_int read_frames, big_requests;

static enum worker kind(thread_func fn)
{
    if (fn == video_play_task) return OWNER;
    if (fn == video_play_decode_frame_task) return FRAME;
    if (fn == video_play_decode_video_task) return VIDEO;
    CHECK(fn == video_play_audio_decode_task); return AUDIO;
}
int ak_thread_create(ak_pthread_t *id, thread_func fn, void *arg, int stack, int prio)
{
    (void)stack; (void)prio;
    enum worker w = kind(fn);
    ++attempted[w];
    if ((int)w == fail_worker) return -1;
    pthread_mutex_lock(&registry);
    CHECK(!live[w]);
    int err = pthread_create(id, NULL, fn, arg);
    if (!err) { tids[w] = *id; live[w] = true; }
    pthread_mutex_unlock(&registry);
    return err;
}
int ak_thread_join(ak_pthread_t id)
{
    pthread_mutex_lock(&registry);
    int w;
    for (w = 0; w < NUM_WORKERS; ++w) if (live[w] && pthread_equal(tids[w],id)) break;
    pthread_mutex_unlock(&registry);
    if (w == NUM_WORKERS) { ++bad_joins; return -1; }
    CHECK(!pthread_join(id, NULL));
    pthread_mutex_lock(&registry); live[w] = false; ++joined[w]; pthread_mutex_unlock(&registry);
    return 0;
}
void ak_thread_exit(void) { }
int ak_thread_mutex_init(ak_mutex_t *p, ak_mutexattr_t *a) { return pthread_mutex_init(p, a); }
int ak_thread_mutex_lock(ak_mutex_t *p) { return pthread_mutex_lock(p); }
int ak_thread_mutex_unlock(ak_mutex_t *p) { return pthread_mutex_unlock(p); }
void ak_sleep_ms(const int ms) { usleep(ms * 1000U); }
long ak_get_os_timestamp(void) { return 0; }
void *ak_mem_alloc_(int mod, unsigned int size, const char *func, long stamp)
{ (void)mod; (void)func; (void)stamp;
    if (size > (unsigned)(jpeg ? 307200 : 4*1024*1024)) ++big_requests;
    if (packet_oom) return NULL;
    ++packet_allocations; return malloc(size); }
int ak_mem_free(void *p) { CHECK(p); ++packet_frees; free(p); return 0; }
avi_t *AVI_open_input_file(const char *p, int index)
{
    CHECK(!strcmp(p,"sample.avi") && index == 1); enter_open = true;
    while (freeze_open) usleep(100);
    ++opened; return &fixture;
}
int AVI_close(avi_t *f) { CHECK(f == &fixture); ++closed; return 0; }
char *AVI_video_compressor(avi_t *f) { (void)f; return jpeg ? "MJPG" : "H264"; }
double AVI_frame_rate(avi_t *f) { (void)f; return 25.0; }
long AVI_video_frames(avi_t *f) { (void)f; return 3600; }
int AVI_audio_channels(avi_t *f) { (void)f; return with_audio ? 1 : 0; }
int AVI_audio_bits(avi_t *f) { (void)f; return 16; }
long AVI_audio_rate(avi_t *f) { (void)f; return 16000; }
long AVI_cur_frame_size(avi_t *f) { (void)f; return packet_size; }
long AVI_read_frame(avi_t *f, char *p, int *key) { (void)f; CHECK(p); ++read_frames; *key=1;
    p[0]=0x39; p[packet_size-1]=0x51; return short_packet ? packet_size-1 : packet_size; }
long AVI_read_audio(avi_t *f, char *p, long n) { (void)f; CHECK(p && n); return 0; }
int AVI_set_video_position(avi_t *f,long pos) { (void)f; (void)pos; return 0; }
int AVI_set_audio_position(avi_t *f,long pos) { (void)f; (void)pos; return 0; }
int media_thumb_playback_acquire(enum encode_output_type t) { CHECK(t==(jpeg ? MJPEG_ENC_TYPE : H264_ENC_TYPE)); ++borrowed; return 3; }
void media_thumb_playback_release(int h)
{
    CHECK(h == 3);
    pthread_mutex_lock(&registry);
    CHECK(!live[FRAME] && !live[VIDEO] && !live[AUDIO]);
    pthread_mutex_unlock(&registry);
    ++returned;
}
void media_thumb_playback_invalidate(int h) { CHECK(h==3); ++invalidated; }
void thumb_stream_send(int h,unsigned char *p,int n) { CHECK(h==3 && p && n==packet_size && p[0]==0x39 && p[n-1]==0x51); ++packets;
    if (send_waits_for_drain) while (frame_releases < 2) usleep(100);
}
int ak_vdec_get_frame(int h,struct ak_vdec_frame *f)
{
    CHECK(h==3);
    if (!ready_frames) return -1;
    --ready_frames;
    f->width=1024; f->height=600; return 0;
}
int ak_vdec_release_frame(int h,struct ak_vdec_frame *f)
{ CHECK(h==3 && f->width==1024); int count = ++frame_releases; return fail_release && count == 1 ? -1 : 0; }
bool video_raw_push_frame(const struct ak_vdec_frame *f) { CHECK(f->width==1024); return !invalid_frame; }
void screen_force_refresh(void) { ++published; }
void fb_video_mode_enable(bool enabled) { CHECK(enabled); ++mode_changes; }
void audio_output_restart(void) { }
bool audio_output_open(enum ak_audio_channel_type ch,enum ak_audio_sample_rate sr,int vol,int gain)
{ (void)ch; (void)sr; (void)vol; (void)gain; return !audio_open_fails; }
bool audio_output_write(unsigned char *p,int n,bool send,int *fd)
{ (void)p; (void)n; (void)send; (void)fd; return true; }
int audio_output_volume_get(void) { return 100; }
bool audio_output_volume_set(int v) { (void)v; return true; }

static void await_counter(atomic_int *p, int target)
{
    for (int i=0; i<400 && atomic_load(p)<target; ++i) usleep(1000);
    CHECK(atomic_load(p)>=target);
}
static void expect_update(enum video_play_update expected)
{
    CHECK(video_play_take_update() == expected && !mode_changes);
}
static void *cancel(void *unused) { (void)unused; CHECK(video_play_stop()); return NULL; }

static void good_session(void)
{
    fail_worker=-1; audio_open_fails=false; fail_release=false; send_waits_for_drain=false;
    int target=packets+1; CHECK(video_play_open("sample.avi")); await_counter(&packets,target);
    target=frame_releases+1; invalid_frame=true; ready_frames=1;
    await_counter(&frame_releases,target); expect_update(VIDEO_PLAY_NO_UPDATE);
    int refresh=published+1; invalid_frame=false; ready_frames=1;
    await_counter(&published,refresh);
    CHECK(mode_changes==0); expect_update(VIDEO_PLAY_FIRST_FRAME); expect_update(VIDEO_PLAY_NO_UPDATE);
    CHECK(video_play_stop() && !video_play_get_status()); expect_update(VIDEO_PLAY_NO_UPDATE);
    CHECK(!bad_joins && borrowed==returned && opened==closed && packet_allocations==packet_frees);
}
int main(int argc,char **argv)
{
    CHECK(argc==2); video_play_init(); with_audio=true;
    if (!strcmp(argv[1],"output")) { good_session(); return 0; }
    if (!strcmp(argv[1],"cancel-first")) {
        CHECK(video_play_open("sample.avi")); await_counter(&packets,1);
        ready_frames=1; await_counter(&published,1); CHECK(video_play_stop());
        expect_update(VIDEO_PLAY_NO_UPDATE); good_session(); return 0;
    }
    if (!strcmp(argv[1],"cancel-start")) {
        freeze_open=true;
        CHECK(video_play_open("sample.avi"));
        for (int i=0; i<400 && !enter_open; ++i) usleep(1000);
        CHECK(enter_open);
        pthread_t stopper; CHECK(!pthread_create(&stopper,NULL,cancel,NULL));
        for (int i=0; i<400 && video_play_task_run; ++i) usleep(1000);
        CHECK(!video_play_task_run); freeze_open=false;
        CHECK(!pthread_join(stopper,NULL)); expect_update(VIDEO_PLAY_NO_UPDATE);
        CHECK(!borrowed && !returned && !attempted[FRAME] && !attempted[VIDEO]);
        good_session(); return 0;
    }
    if (!strncmp(argv[1],"size-",5) || !strcmp(argv[1],"packet-oom") || !strcmp(argv[1],"short-packet")) {
        with_audio=false; jpeg = strstr(argv[1],"jpeg") != NULL;
        bool above = strstr(argv[1],"above") != NULL;
        packet_oom = !strcmp(argv[1],"packet-oom"); short_packet = !strcmp(argv[1],"short-packet");
        packet_size = (jpeg ? 307200 : 4*1024*1024) + above;
        if (above || packet_oom || short_packet) {
            CHECK(video_play_open("sample.avi")); await_counter(&closed,1);
            CHECK(video_play_wait_thread_quit() && !packets && !big_requests);
            CHECK(read_frames == (short_packet ? 1 : 0) && borrowed == returned);
            expect_update(packet_oom ? VIDEO_PLAY_UNAVAILABLE : VIDEO_PLAY_INVALID_FILE); packet_oom=short_packet=false; packet_size=4;
        }
        good_session(); return 0;
    }
    if (!strcmp(argv[1],"owner-failure")) {
        fail_worker=OWNER; CHECK(!video_play_open("sample.avi")); CHECK(!bad_joins && !opened);
    } else {
        if (!strcmp(argv[1],"frame-failure")) fail_worker=FRAME;
        else if (!strcmp(argv[1],"feed-failure")) fail_worker=VIDEO;
        else if (!strcmp(argv[1],"audio-failure")) fail_worker=AUDIO;
        else if (!strcmp(argv[1],"audio-open-failure")) audio_open_fails=true;
        else {
            send_waits_for_drain = !strcmp(argv[1],"release-last-send");
            CHECK(send_waits_for_drain || !strcmp(argv[1],"release-failure"));
            fail_release=true;
        }
        CHECK(video_play_open("sample.avi"));
        if (fail_release) { await_counter(&packets,1); ready_frames=send_waits_for_drain ? 2 : 1; }
        if (fail_worker>=0) await_counter(&attempted[fail_worker],1);
        await_counter(&closed,1);
        CHECK(video_play_wait_thread_quit() && !video_play_get_status());
        CHECK(!bad_joins && borrowed==1 && returned==1 && invalidated==(int)fail_release);
        expect_update(VIDEO_PLAY_UNAVAILABLE); expect_update(VIDEO_PLAY_NO_UPDATE);
    }
    good_session(); CHECK(!video_play_stop()); return 0;
}
