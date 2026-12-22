/* Exercise the application decoder and queue with real threads and a simulated SDK. */
#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>
#include "video_decode.h"
#include "ak_mem.h"
#include "ak_vdec.h"
#include "ak_tde.h"
#include "ring_buffer.h"
#include "tuya_ipc_p2p.h"

#define CHECK(expr) do { if (!(expr)) { fprintf(stderr, "FAIL line %d: %s\n", __LINE__, #expr); exit(1); } } while (0)
extern bool video_decode_wait_thread_status(void);
extern bool video_decode_queue_clear(void);
extern bool video_decode_pause(bool keep);
extern bool get_video_data_display_state(void);

static int fail_open, fail_clear, fail_create, fail_cond, fail_close;
static unsigned int fail_bytes;
static atomic_int active, allocations, frees, opens, closes, created, joined, attempted;
static atomic_int sends, received, releases, incompatible, no_finish, frames, displayed, allow_display;
static atomic_int close_entered, hold_close, send_mode, send_calls, available_frames;
static atomic_int open_entered, hold_open, parallel_success;
static atomic_int tuya_live;
static atomic_int short_frame, raw_writes, wait_after_last_frame;
static atomic_int watch_ring_wait, ring_wait_entered, ring_wait_woke;
static const unsigned char packet[] = {0, 0, 1, 0x65, 0x88, 0x84, 0x11};
static unsigned char frame_bytes[32];
static unsigned char lcd[1024 * 600 * 3 / 2];
static pthread_mutex_t barrier = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int hold_copy, copy_entered, hold_fetch, fetch_entered, control_started, control_done;
static int defer_sdk_control, sdk_control_entered, required_release, late_writes;

static void wait_flag(int *flag)
{
    pthread_mutex_lock(&barrier);
    while (!*flag) pthread_cond_wait(&changed, &barrier);
    pthread_mutex_unlock(&barrier);
}
static void set_flag(int *flag, int value)
{
    pthread_mutex_lock(&barrier); *flag=value; pthread_cond_broadcast(&changed); pthread_mutex_unlock(&barrier);
}
static void wait_in_sdk_control(void)
{
    pthread_mutex_lock(&barrier);
    if (defer_sdk_control) {
        sdk_control_entered=1; pthread_cond_broadcast(&changed);
        while (releases < required_release) pthread_cond_wait(&changed,&barrier);
    }
    pthread_mutex_unlock(&barrier);
}

static void checked_handle(int handle)
{
    if (handle != 0 || !atomic_load(&active)) ++incompatible;
}

long ak_get_os_timestamp(void) { return 0; }
void *ak_mem_alloc_(int module, unsigned int size, const char *where, long stamp)
{
    (void)module; (void)where; (void)stamp;
    if (fail_bytes && size == fail_bytes) return NULL;
    void *p = malloc(size);
    if (p) ++allocations;
    return p;
}
int ak_mem_free(void *p) { if (p) ++frees; free(p); return 0; }
int ak_thread_mutex_init(ak_mutex_t *m, ak_mutexattr_t *a) { return pthread_mutex_init(m, a); }
int ak_thread_mutex_lock(ak_mutex_t *m) { return pthread_mutex_lock(m); }
int ak_thread_mutex_unlock(ak_mutex_t *m) { return pthread_mutex_unlock(m); }
int ak_thread_cond_init(ak_cond_t *c) { return fail_cond ? -1 : pthread_cond_init(c, NULL); }
int ak_thread_cond_destroy(ak_cond_t *c) { return pthread_cond_destroy(c); }
int ak_thread_cond_broadcast(ak_cond_t *c) { return pthread_cond_broadcast(c); }
int ak_thread_cond_timedwait(ak_cond_t *c, ak_mutex_t *m, const struct timespec *d)
{
    if (!atomic_exchange(&watch_ring_wait,0)) return pthread_cond_timedwait(c,m,d);
    struct timespec limit=*d; limit.tv_sec+=2;
    ring_wait_entered=1; int ret=pthread_cond_timedwait(c,m,&limit); ring_wait_woke=1; return ret;
}
int ak_thread_create(ak_pthread_t *id, thread_func fn, void *arg, int stack, int priority)
{
    (void)stack; (void)priority;
    if (++attempted == fail_create) return -1;
    int rc = pthread_create(id, NULL, fn, arg);
    if (!rc) ++created;
    return rc;
}
int ak_thread_join(ak_pthread_t id)
{
    int rc = pthread_join(id, NULL);
    if (!rc) ++joined;
    return rc;
}
void ak_thread_exit(void) {}
void ak_sleep_ms(int ms) { usleep(1000 * ms); }
unsigned long long os_get_ms(void)
{
    struct timespec now;
    clock_gettime(CLOCK_MONOTONIC, &now);
    return (unsigned long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}
int tuya_ipc_get_client_online_num(void) { return tuya_live; }
int tuya_online_clinet_num_get(void) { return tuya_live; }
TRANSFER_EVENT_E tuya_event_state_get(void) { return TRANS_LIVE_VIDEO_START; }
int ak_vdec_open(const struct ak_vdec_param *p, int *handle)
{
    CHECK(p->frame_buf_num == 4 && p->sc_width == 1920 && p->sc_height == 1080);
    CHECK(p->output_type == AK_YUV420SP && p->stream_buf_size == 900 * 1024);
    open_entered = 1;
    while (hold_open) usleep(1000);
    if (fail_open) return -1;
    CHECK(!atomic_exchange(&active, 1));
    ++opens;
    *handle = 0; /* The first channel is a valid zero handle. */
    return 0;
}
int ak_vdec_close(int handle)
{
    checked_handle(handle);
    close_entered = 1;
    while (hold_close) usleep(1000);
    active = 0; ++closes; return fail_close ? -1 : 0;
}
int ak_vdec_get_frame(int handle, struct ak_vdec_frame *f)
{
    checked_handle(handle);
    while (wait_after_last_frame && releases >= 3) usleep(100);
    if (!available_frames) return -1;
    --available_frames;
    f->frame_obj.data.pitch_width = f->width = 1920;
    f->height = 1080; f->frame_obj.data.pitch_height = 1088;
    f->frame_obj.data.data = frame_bytes;
    f->data_type = AK_YUV420SP;
    f->frame_obj.data.data_size = short_frame ? 0 : 1920 * 1088 * 3 / 2;
    ++frames;
    pthread_mutex_lock(&barrier);
    if (hold_fetch) { fetch_entered=1; pthread_cond_broadcast(&changed); }
    while (hold_fetch) pthread_cond_wait(&changed,&barrier);
    pthread_mutex_unlock(&barrier);
    return 0;
}
int ak_vdec_release_frame(int handle, struct ak_vdec_frame *f)
{ checked_handle(handle); CHECK(f->frame_obj.data.data == frame_bytes); pthread_mutex_lock(&barrier); ++releases; pthread_cond_broadcast(&changed); pthread_mutex_unlock(&barrier); return 0; }
int ak_vdec_get_decode_finish(int handle, int *done)
{ checked_handle(handle); *done = !no_finish; return 0; }
int ak_vdec_end_stream(int handle) { checked_handle(handle); wait_in_sdk_control(); return 0; }
int ak_vdec_clear_buff(int handle) { checked_handle(handle); wait_in_sdk_control(); return fail_clear ? -1 : 0; }
int ak_vdec_send_stream(int handle, const unsigned char *p, unsigned int len, enum block_mode mode, int *count)
{
    checked_handle(handle); CHECK(mode == NONBLOCK && len > 0); ++send_calls;
    if (send_mode == 1) { *count = 0; return 0; }
    if (send_mode == 2) { *count = len + 1; return 0; }
    if (send_mode == 3) { *count = -1; return -1; }
    if (send_mode == 4) {
        /* Some SDKs process a submitted stream until an output frame is released. */
        for (int i = 0; !releases && i < 1800; i++) usleep(1000);
        if (!releases) ++incompatible;
    }
    int n = len > 3 ? 3 : (int)len;
    int offset = atomic_fetch_add(&received, n);
    for (int i = 0; i < n; ++i)
        if (p[i] != packet[(offset + i) % sizeof(packet)]) ++incompatible;
    *count = n; ++sends; return 0;
}
void *ak_mem_dma_alloc_(int module, unsigned int size, const char *where, long stamp)
{ (void)module; (void)where; (void)stamp; CHECK(size == sizeof(lcd)); return lcd; }
int ak_mem_dma_free(void *p) { CHECK(p == lcd); return 0; }
int ak_mem_dma_vaddr2paddr(void *p, unsigned long *phys)
{ CHECK(p == lcd || p == frame_bytes); *phys = (unsigned long)(uintptr_t)p; return 0; }
int ak_tde_opt_scale(struct ak_tde_layer *src, struct ak_tde_layer *dst)
{
    CHECK(src->phyaddr == (uintptr_t)frame_bytes && dst->phyaddr == (uintptr_t)lcd);
    pthread_mutex_lock(&barrier);
    if (hold_copy) { copy_entered=1; pthread_cond_broadcast(&changed); }
    while (hold_copy) pthread_cond_wait(&changed,&barrier);
    if (control_done) late_writes++;
    ++raw_writes; lcd[0]=77;
    pthread_mutex_unlock(&barrier);
    return allow_display ? 0 : -1;
}
int ak_tde_opt_blit(struct ak_tde_layer *src, struct ak_tde_layer *dst) { return ak_tde_opt_scale(src, dst); }
void screen_force_refresh(void) { ++displayed; }

static void wait_value_at(atomic_int *p, int expected, int line)
{
    for (int i = 0; i < 1500 && atomic_load(p) < expected; ++i) usleep(1000);
    if (atomic_load(p) < expected) {
        fprintf(stderr,"FAIL wait at line %d: expected %d, got %d\n",line,expected,atomic_load(p)); exit(1);
    }
}
#define wait_value(p, n) wait_value_at((p), (n), __LINE__)
static bool open_main(void) { return video_decode_open(0, 1920, 1080); }
static bool push_packet(void) { return video_decode_push(0, (unsigned char *)packet, sizeof(packet)); }
static void check_stopped(void)
{
    CHECK(!get_video_decode_state() && !video_decode_wait_thread_status());
    CHECK(!push_packet() && !video_decode_queue_reset());
    CHECK(!active && opens == closes && allocations == frees && created == joined && incompatible == 0);
}
static void retry(void)
{
    fail_open = fail_clear = fail_create = fail_cond = 0; fail_bytes = 0;
    CHECK(open_main() && get_video_decode_state());
    CHECK(push_packet());
    wait_value(&received, sizeof(packet));
    CHECK(video_decode_close());
    check_stopped();
}
static void *close_thread(void *unused) { (void)unused; CHECK(video_decode_close()); return NULL; }
static void *try_open(void *unused) { (void)unused; if (open_main()) ++parallel_success; return NULL; }
static void *try_close(void *unused) { (void)unused; if (video_decode_close()) ++parallel_success; return NULL; }

static void *run_control(void *arg)
{
    const char *name=arg; set_flag(&control_started,1);
    bool ok = !strcmp(name,"reset") ? video_decode_queue_reset() :
              !strcmp(name,"clear") ? video_decode_queue_clear() : video_decode_pause(true);
    CHECK(ok); set_flag(&control_done,1); return NULL;
}

static void exercise_publication(const char *operation, bool pause_in_copy)
{
    CHECK(open_main()); allow_display=1; no_finish=1;
    usleep(55000); available_frames=1; wait_value(&displayed,1);
    unsigned char *frame=video_raw_acquire_frame(); CHECK(frame && frame[0]==77); video_raw_release();
    if (pause_in_copy) set_flag(&hold_copy,1); else set_flag(&hold_fetch,1);
    usleep(55000); available_frames=1; wait_flag(pause_in_copy ? &copy_entered : &fetch_entered);
    pthread_t worker; CHECK(!pthread_create(&worker,NULL,run_control,(void *)operation)); wait_flag(&control_started);
    if (pause_in_copy) {
        /* A transition can only finish after an already running write finishes. */
        usleep(30000); pthread_mutex_lock(&barrier); int completed=control_done; pthread_mutex_unlock(&barrier);
        set_flag(&hold_copy,0); CHECK(!completed);
    } else {
        /* A frame in get_frame must not block invalidation or publish after it. */
        wait_flag(&control_done); CHECK(!video_raw_acquire_frame()); set_flag(&hold_fetch,0);
    }
    CHECK(!pthread_join(worker,NULL)); wait_value(&releases,2);
    CHECK(!late_writes && !video_raw_acquire_frame() && !get_video_data_display_state());
    available_frames=6; wait_value(&releases,8);
    CHECK(!late_writes && !video_raw_acquire_frame());
    set_flag(&control_done,0); no_finish=0;
    CHECK(push_packet()); wait_value(&received,sizeof(packet));
    usleep(55000); available_frames=8; wait_value(&releases,16);
    frame=video_raw_acquire_frame(); CHECK(frame && frame[0]==77); video_raw_release();
    CHECK(video_decode_close()); check_stopped();
}

static void exercise_control_drain(const char *operation)
{
    CHECK(open_main()); send_mode=4; CHECK(push_packet()); wait_value(&send_calls,1);
    pthread_mutex_lock(&barrier);
    defer_sdk_control=strcmp(operation,"reset")!=0; required_release=2;
    pthread_mutex_unlock(&barrier);
    pthread_t worker; CHECK(!pthread_create(&worker,NULL,run_control,(void *)operation)); wait_flag(&control_started);
    available_frames=1; wait_value(&releases,1); /* releases the synchronous send */
    if (strcmp(operation,"reset")) {
        wait_flag(&sdk_control_entered); available_frames=1; wait_value(&releases,2);
    }
    CHECK(!pthread_join(worker,NULL) && !video_raw_acquire_frame() && incompatible==0);
    set_flag(&defer_sdk_control,0); set_flag(&control_done,0); CHECK(video_decode_close()); check_stopped();
}

static void seed_capture(void)
{
    struct ak_vdec_frame f={.width=1920,.height=1080,.data_type=AK_YUV420SP};
    f.frame_obj.data.pitch_width=1920; f.frame_obj.data.pitch_height=1088;
    f.frame_obj.data.data=frame_bytes; f.frame_obj.data.data_size=1920*1088*3/2;
    allow_display=1; CHECK(video_raw_push_frame(&f));
    unsigned char *p=video_raw_acquire_frame(); CHECK(p && p[0]==77); video_raw_release();
}

static bool shutdown_gate;
int main(int argc, char **argv)
{
    CHECK(argc == 2); const char *test = argv[1]; video_decode_init();
    if (!strcmp(test,"shutdown-gate")) {
        shutdown_gate = true;
        CHECK(!video_decode_wait_thread_status() && !open_main());
        CHECK(!get_video_decode_state() && allocations == 0);
        shutdown_gate = false; CHECK(open_main()); CHECK(video_decode_close()); check_stopped(); return 0;
    }
    if (!strcmp(test,"stop-request")) {
        CHECK(open_main());
        video_decode_request_stop();
        CHECK(!push_packet() && video_decode_wait_thread_status());
        available_frames = 2;
        wait_value(&releases, 2);
        CHECK(!displayed && !sends && !closes);
        CHECK(video_decode_close());
        check_stopped(); retry(); return 0;
    }
    if (!strncmp(test,"publish-",8)) { exercise_publication(test+8,true); return 0; }
    if (!strncmp(test,"fetch-",6)) { exercise_publication(test+6,false); return 0; }
    if (!strncmp(test,"control-drain-",14)) { exercise_control_drain(test+14); return 0; }
    if (!strcmp(test,"capture-lifecycle")) {
        seed_capture(); fail_open=1; CHECK(!open_main() && !video_raw_acquire_frame()); check_stopped();
        fail_open=0; seed_capture(); CHECK(open_main() && !video_raw_acquire_frame());
        usleep(55000); available_frames=1; wait_value(&displayed,1);
        CHECK(!open_main()); unsigned char *p=video_raw_acquire_frame(); CHECK(p); video_raw_release();
        fail_clear=1; CHECK(!video_decode_queue_clear() && !video_raw_acquire_frame());
        CHECK(video_decode_data_status() && !get_video_data_display_state()); fail_clear=0;
        seed_capture(); hold_close=1; pthread_t closer; CHECK(!pthread_create(&closer,NULL,close_thread,NULL));
        wait_value(&close_entered,1); CHECK(!video_raw_acquire_frame() && video_decode_data_status());
        hold_close=0; CHECK(!pthread_join(closer,NULL)); check_stopped(); return 0;
    }
    if (!strcmp(test,"sdk-open")) fail_open = 1;
    else if (!strcmp(test,"sdk-clear")) fail_clear = 1;
    else if (!strcmp(test,"thread-1")) fail_create = 1;
    else if (!strcmp(test,"thread-2")) fail_create = 2;
    else if (!strcmp(test,"queue-oom")) fail_bytes = 2 * 1024 * 1024;
    else if (!strcmp(test,"scratch-oom")) fail_bytes = 320 * 1024;
    else if (!strcmp(test,"condition")) fail_cond = 1;
    else if (!strcmp(test,"invalid-input")) {
        CHECK(!video_decode_open(0, -1, 1080));
        tuya_live = 1; CHECK(!open_main()); tuya_live = 0;
        CHECK(!video_decode_queue_clear() && !video_decode_pause(true));
        CHECK(open_main()); CHECK(!open_main());
        CHECK(!video_decode_push(0, NULL, 1));
        CHECK(!video_decode_push(0, (unsigned char *)packet, -1));
        CHECK(!video_decode_push(0, (unsigned char *)packet, 2*1024*1024+1));
        CHECK(!video_decode_push(1, (unsigned char *)packet, sizeof(packet)));
        CHECK(video_decode_close()); check_stopped(); return 0;
    } else if (!strcmp(test,"close-error")) {
        CHECK(open_main()); fail_close = 1;
        CHECK(!video_decode_close()); check_stopped();
        fail_close = 0; retry(); return 0;
    } else if (!strcmp(test,"reset")) {
        CHECK(open_main()); int old_allocs = allocations; fail_bytes = 2*1024*1024;
        CHECK(video_decode_queue_reset()); CHECK(allocations == old_allocs);
        CHECK(push_packet()); wait_value(&received, sizeof(packet));
        CHECK(video_decode_queue_clear()); CHECK(push_packet()); wait_value(&received, 2*sizeof(packet));
        CHECK(video_decode_close()); check_stopped(); return 0;
    } else if (!strcmp(test,"close-stall") || !strcmp(test,"bad-count") || !strcmp(test,"send-error")) {
        no_finish = 1;
        send_mode = !strcmp(test,"close-stall") ? 1 : !strcmp(test,"bad-count") ? 2 : 3;
        CHECK(open_main() && push_packet()); wait_value(&send_calls, 1);
        unsigned long long start = os_get_ms();
        CHECK(video_decode_close() && os_get_ms() - start < 2000);
        check_stopped(); send_mode = 0; no_finish = 0; retry(); return 0;
    } else if (!strcmp(test,"closing")) {
        CHECK(open_main()); hold_close = 1;
        pthread_t closer; CHECK(pthread_create(&closer, NULL, close_thread, NULL) == 0);
        wait_value(&close_entered, 1); CHECK(!get_video_decode_state() && video_decode_wait_thread_status());
        CHECK(allocations == frees); /* Input memory is free while SDK close is blocked. */
        CHECK(!push_packet() && !video_decode_queue_reset());
        CHECK(!video_decode_close() && !video_decode_pause(true) && !video_decode_queue_clear());
        unsigned long long start = os_get_ms();
        CHECK(!open_main() && os_get_ms() - start < 4000);
        hold_close = 0; CHECK(pthread_join(closer, NULL) == 0);
        check_stopped(); retry(); return 0;
    } else if (!strcmp(test,"draining-input")) {
        CHECK(open_main()); send_mode = 4; CHECK(push_packet()); wait_value(&send_calls, 1);
        pthread_t closer; CHECK(!pthread_create(&closer, NULL, close_thread, NULL));
        usleep(650000); available_frames = 1;
        CHECK(!pthread_join(closer, NULL));
        CHECK(frames == 1 && releases == 1); check_stopped(); return 0;
    } else if (!strcmp(test,"parallel")) {
        pthread_t thread[8];
        hold_open = 1;
        for (unsigned int i = 0; i < 8; ++i) CHECK(!pthread_create(&thread[i], NULL, try_open, NULL));
        wait_value(&open_entered, 1);
        CHECK(video_decode_wait_thread_status() && !get_video_decode_state() && !push_packet());
        hold_open = 0;
        for (unsigned int i = 0; i < 8; ++i) CHECK(!pthread_join(thread[i], NULL));
        CHECK(parallel_success == 1 && opens == 1); parallel_success = 0;
        for (unsigned int i = 0; i < 8; ++i) CHECK(!pthread_create(&thread[i], NULL, try_close, NULL));
        for (unsigned int i = 0; i < 8; ++i) CHECK(!pthread_join(thread[i], NULL));
        CHECK(parallel_success == 1 && closes == 1); check_stopped(); retry(); return 0;
    } else if (!strcmp(test,"pause-waiting-reader")) {
        no_finish=1; watch_ring_wait=1; CHECK(open_main()); wait_value(&ring_wait_entered,1);
        CHECK(video_decode_pause(true) && push_packet()); wait_value(&ring_wait_woke,1);
        usleep(20000); CHECK(received==0); no_finish=0; wait_value(&received,sizeof(packet));
        CHECK(video_decode_close()); check_stopped(); return 0;
    } else if (!strcmp(test,"pause")) {
        CHECK(open_main()); no_finish = 1;
        CHECK(video_decode_pause(true) && push_packet()); usleep(30000);
        CHECK(received == 0); no_finish = 0;
        wait_value(&received, sizeof(packet));
        CHECK(video_decode_close()); check_stopped(); return 0;
    } else if (!strcmp(test,"no-progress")) {
        CHECK(open_main()); send_mode = 1; CHECK(push_packet()); wait_value(&send_calls, 1);
        usleep(750000); int calls_after_timeout = send_calls; usleep(50000);
        CHECK(calls_after_timeout == send_calls && calls_after_timeout < 1500);
        send_mode = 0; CHECK(push_packet()); wait_value(&received, sizeof(packet));
        CHECK(video_decode_close()); check_stopped(); return 0;
    } else if (!strcmp(test,"invalid-frame")) {
        CHECK(open_main()); allow_display=1; short_frame=1;
        usleep(55000); available_frames=1; wait_value(&releases,1);
        CHECK(!raw_writes && !displayed && !get_video_data_display_state() && video_decode_data_status());
        short_frame=0; available_frames=1; wait_value(&displayed,1);
        CHECK(!video_decode_data_status() && get_video_data_display_state());
        /* A short frame inside the 45 ms presentation limit is still invalid data. */
        wait_after_last_frame=1; short_frame=1; available_frames=1; wait_value(&releases,3);
        for (int i=0;i<100 && !video_decode_data_status();i++) usleep(1000);
        CHECK(raw_writes==1 && displayed==1 && video_decode_data_status() && !get_video_data_display_state());
        CHECK(!video_raw_acquire_frame());
        wait_after_last_frame=0; CHECK(video_decode_close()); check_stopped(); return 0;
    } else if (!strcmp(test,"display")) {
        CHECK(open_main()); usleep(55000); available_frames = 1; wait_value(&releases, 1);
        CHECK(!displayed && !get_video_data_display_state());
        allow_display = 1; usleep(55000); available_frames = 1; wait_value(&displayed, 1);
        CHECK(get_video_data_display_state());
        CHECK(video_decode_close()); CHECK(releases == frames); check_stopped(); return 0;
    } else if (!strcmp(test, "ring-wrap")) {
        ring_buffer r = {0}; ak_mutex_t m = PTHREAD_MUTEX_INITIALIZER; char out[9] = {0};
        CHECK(ring_buffer_init(&r, 8, &m)); CHECK(ring_buffer_write(&r, "123456", 6));
        CHECK(ring_buffer_read(&r, out, 3) == 3 && !memcmp(out, "123", 3));
        CHECK(ring_buffer_write(&r, "abcdefg", 7)); CHECK(ring_buffer_read(&r, out, 8) == 8);
        CHECK(!memcmp(out,"6abcdefg",8) && !ring_buffer_write(&r, "a", -1));
        CHECK(ring_buffer_write(&r, "abcd", 4));
        fail_bytes = 16; CHECK(!ring_buffer_init(&r, 16, &m));
        CHECK(ring_buffer_read(&r, out, 4) == 4 && !memcmp(out, "abcd", 4));
        fail_bytes = 8; CHECK(ring_buffer_init(&r, 8, &m));
        CHECK(ring_buffer_release(&r)); return 0;
    } else CHECK(0);
    CHECK(!open_main()); check_stopped(); retry(); return 0;
}

/* Existing suites run outside monitor shutdown. */
bool monitor_shutdown_busy(void) { return shutdown_gate; }
