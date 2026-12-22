/* Real monitor control with blocked SDK/cloud and concurrent completion flags. */
#include <assert.h>
#include <pthread.h>
#include <stdatomic.h>
#include <string.h>
#include <time.h>
#include <unistd.h>

#define PERF_TRACE_VERBOSE 1
static int trace_clock_gettime(clockid_t id, struct timespec *t);
#define clock_gettime trace_clock_gettime
#include "../src/api/common/leo_monitor.c"
#undef clock_gettime

/* Host tests have no LVGL trace collector. Emit the same standalone report. */
bool monitor_exit_collecting(void) { return false; }
void monitor_exit_group(const char *group, const char *const *names,
                        const perf_trace_stamp *points, size_t count)
{
    perf_trace_report(group, names, points, count);
}

static pthread_t ui, cleanup;
static atomic_bool decoder = true, allow_codec, allow_cloud = true;
static atomic_bool recording, input_live, output_live, codec_entered, cloud_entered, network_live, rtsp_live;
static atomic_int creates, stops, input_stops, output_stops, network_stops, cloud_calls;
static int detaches, fail_create, fail_close, online = 1, audio_opens, last_volume, light_device;
static moniotr_config config;

/* Advance the trace clocks in the wrapper calls to verify their exact spans.
 * The waits used to exercise concurrent shutdown retain their real clocks. */
static _Thread_local long trace_wall_us, trace_cpu_us;
static _Thread_local int trace_clock_calls;

static int trace_clock_gettime(clockid_t id, struct timespec *t)
{
    ++trace_clock_calls;
    long us = id == CLOCK_MONOTONIC ? trace_wall_us : trace_cpu_us;
    t->tv_sec = us / 1000000;
    t->tv_nsec = us % 1000000 * 1000;
    return 0;
}

static void advance_trace(long wall_us, long cpu_us)
{
    trace_wall_us += wall_us;
    trace_cpu_us += cpu_us;
}

unsigned long long os_get_ms(void)
{
    struct timespec t; clock_gettime(CLOCK_MONOTONIC, &t);
    return (unsigned long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}
int ak_thread_mutex_lock(ak_mutex_t *m)
{
    int rc = pthread_mutex_lock(m);
    advance_trace(200, 20);
    return rc;
}
int ak_thread_mutex_unlock(ak_mutex_t *m)
{
    int rc = pthread_mutex_unlock(m);
    advance_trace(1000, 100);
    return rc;
}
void ak_sleep_ms(int ms) { usleep(ms * 1000); }
int ak_thread_create(ak_pthread_t *id, thread_func fn, void *arg, int stack, int priority)
{
    assert(stack == ANYKA_THREAD_NORMAL_STACK_SIZE && priority == -1);
    ++creates;
    advance_trace(40000, 5000);
    if (fail_create) return -1;
    int rc = pthread_create(id, NULL, fn, arg);
    if (!rc) cleanup = *id;
    return rc;
}
int ak_thread_detach(ak_pthread_t id)
{
    assert(pthread_equal(id, cleanup));
    ++detaches;
    advance_trace(7000, 700);
    return 0; /* Keep the thread joinable for test ownership. */
}
static void wait_flag(atomic_bool *flag)
{
    unsigned long long end = os_get_ms() + 2000;
    while (!*flag && os_get_ms() < end) usleep(1000);
    assert(*flag);
}
static void wait_idle(void)
{
    unsigned long long end = os_get_ms() + 2000;
    while (monitor_shutdown_busy() && os_get_ms() < end) usleep(1000);
    assert(!monitor_shutdown_busy());
    if (!fail_create) pthread_join(cleanup, NULL);
}
static int decoder_stop_requests;
void video_decode_request_stop(void) { ++decoder_stop_requests; }
bool video_decode_close(void)
{
    assert(stops && input_stops && output_stops && network_stops && decoder_stop_requests == stops);
    assert(!pthread_equal(ui, pthread_self()));
    codec_entered = true;
    while (!allow_codec) usleep(1000);
    decoder = false; return !fail_close;
}
bool video_decode_wait_thread_status(void) { return decoder; }
bool get_video_decode_state(void) { return decoder; }
bool video_decode_open(char t, int w, int h)
{ (void)t; (void)w; (void)h; assert(!monitor_shutdown_busy()); return decoder = true; }
bool video_decode_queue_reset(void) { assert(!monitor_shutdown_busy()); return true; }
bool video_decode_pause(bool p) { (void)p; return true; }
bool record_video_stop(char mode) { assert(!mode); ++stops; return true; }
bool is_video_recording(void) { return recording; }
bool network_video_receive_package_stop(void) { ++network_stops; return true; }
bool network_video_receive_package_close(void) { assert(!monitor_shutdown_busy()); return true; }
bool network_video_send_package_close(void) { return true; }
bool audio_input_close(void) { ++input_stops; return true; }
bool audio_decode_close(void) { ++output_stops; return true; }
bool audio_input_is_running(void) { return input_live; }
bool audio_decode_is_running(void) { return output_live; }
bool network_audio_send_package_close(void) { return true; }
bool network_audio_receive_package_close(void) { return true; }
bool network_video_workers_running(void) { return network_live; }
bool network_audio_workers_running(void) { return network_live; }
bool rtsp_stream_worker_running(void) { return rtsp_live; }
bool rtsp_stream_close(void) { return true; }
IPC_REGISTER_STATUS tuya_ipc_register_status_get(void) { return online ? E_IPC_ACTIVEATED : 0; }
int tuya_dp_138_response_light_switch(BOOL_T on)
{
    assert(!on && !pthread_equal(ui, pthread_self()));
    ++cloud_calls; cloud_entered = true;
    while (!allow_cloud) usleep(1000);
    return -944;
}
bool network_send_cmd_data(network_cmd_data *data)
{
    assert(data->cmd == NET_COMMON_CMD_LIGHT && !data->arg1);
    light_device = data->device; return true;
}
void tuya_current_channel_set(int ch) { (void)ch; }
moniotr_config *monitor_config_get(void) { return &config; }
void fb_video_mode_enable(bool enabled) { (void)enabled; }
bool system_bg_fill_color(unsigned int c, int x, int y, int w, int h)
{ (void)c; (void)x; (void)y; (void)w; (void)h; return true; }
network_device network_local_device_get(void) { return DEVICE_INDOOR_ID1; }
bool device_online_state_get(network_device d) { (void)d; return true; }
int network_common_socket_eth_p_get(char t, int d, int f) { (void)t; (void)f; return d; }
int curr_network_video_receive_eth_id_get(void) { return 0; }
bool network_video_receive_package_open(unsigned long id) { (void)id; return true; }
bool rtsp_stream_open(char *url) { (void)url; return true; }
int network_audio_send_task_eth_id(void) { return 0; }
int network_audio_receive_task_eth_id(void) { return 0; }
bool network_audio_send_package_open(unsigned long id) { (void)id; return true; }
bool network_audio_receive_package_open(unsigned long id) { (void)id; return true; }
bool audio_decode_open(int volume)
{ assert(!monitor_shutdown_busy()); ++audio_opens; last_volume = volume; return true; }
void audio_data_decode_power(bool enabled) { (void)enabled; }
bool audio_decode_start(void) { return true; }
bool audio_decode_stop(void) { return true; }
bool audio_input_open(void) { assert(!monitor_shutdown_busy()); return true; }
bool audio_input_start(void) { return true; }
bool audio_input_stop(void) { return true; }

int main(int argc, char **argv)
{
    assert(argc == 2); ui = pthread_self();
    const char *test = argv[1];
    if (!strcmp(test, "persistent")) {
        allow_codec = true;
        allow_cloud = false;
        monitor_shutdown_worker_init();
        assert(shutdown_worker_ready);
        assert(monitor_close_async(MON_CH_DOOR_1));
        wait_flag(&cloud_entered);
        assert(!monitor_shutdown_busy());
        /* A second exit can arrive while the first light report is blocked. */
        assert(monitor_close_async(MON_CH_DOOR_2));
        assert(!monitor_close_async(MON_CH_DOOR_2));
        for (int i = 0; i < 10; ++i) monitor_shutdown_poll();
        assert(monitor_shutdown_busy() && creates == 1 && stops == 2);
        allow_cloud = true;
        unsigned long long end = os_get_ms() + 2000;
        while (cloud_calls < 2 && os_get_ms() < end) usleep(1000);
        assert(cloud_calls == 2 && !monitor_shutdown_busy());
        assert(!pthread_cancel(cleanup));
        assert(!pthread_join(cleanup, NULL));
        return 0;
    }
    if (!strcmp(test, "idle-poll")) {
        for (int i = 0; i < 3; ++i) monitor_shutdown_poll();
        assert(!creates && !detaches && !trace_clock_calls);
        return 0;
    }
    fail_create = !strcmp(test, "create-failure");
    fail_close = !strcmp(test, "close-failure");
    online = strcmp(test, "offline") != 0;
    if (strcmp(test, "blocked-codec") && strcmp(test, "duplicate") &&
            !strstr(test, "audio")) allow_codec = true;
    if (!strcmp(test, "blocked-cloud")) allow_cloud = false;
    if (!strcmp(test, "recording")) recording = true;
    if (!strcmp(test, "input")) input_live = true;
    if (!strcmp(test, "output")) output_live = true;
    if (!strcmp(test, "network")) network_live = true;
    if (!strcmp(test, "rtsp")) rtsp_live = true;
    if (!strcmp(test, "no-decoder")) decoder = false;
    monitor_channel_set(MON_CH_DOOR_2);
    unsigned long long start = os_get_ms();
    assert(monitor_close_async(MON_CH_DOOR_2));
    assert(os_get_ms() - start < 100);
    assert(monitor_channel_get() == MON_CH_NONE && light_device == DEVICE_OUTDOOR_2);
    assert(stops == 1 && network_stops == 1 && input_stops == 1 && output_stops == 1);
    if (fail_create) {
        assert(creates == 1 && !detaches && monitor_shutdown_busy() && !codec_entered);
        monitor_shutdown_poll();
        assert(creates == 2 && !detaches && monitor_shutdown_busy() && !codec_entered);
        fail_create = 0; monitor_shutdown_poll();
        assert(creates == 3);
    }
    assert(detaches == 1);
    wait_flag(&codec_entered);
    int prior_clocks = trace_clock_calls;
    int prior_creates = creates;
    monitor_shutdown_poll();
    assert(trace_clock_calls == prior_clocks && creates == prior_creates && detaches == 1);
    if (!strcmp(test, "duplicate")) {
        assert(!monitor_close_async(MON_CH_DOOR_1)); assert(creates == 1 && stops == 1);
    }
    if (!allow_codec) {
        assert(monitor_shutdown_busy());
        monitor_channel_set(MON_CH_DOOR_1);
        monitor_open(true); monitor_switch(); monitor_reset(true); monitor_close_1();
        assert(monitor_channel_get() == MON_CH_DOOR_1);
    }
    bool queue = strstr(test, "audio") != NULL;
    if (queue) {
        audio_talk_ctrl ctrl = {{DEVICE_OUTDOOR_1}, OPERATION_OPTION(AUDIO_OUT_EN), AI_AO_O, true, true, 20};
        assert(audio_talk_open(ctrl)); ctrl.vol = 45; assert(audio_talk_open(ctrl));
        assert(!audio_opens); monitor_shutdown_resume_audio(); assert(!audio_opens);
        if (!strcmp(test, "cancel-audio")) monitor_shutdown_cancel_audio();
    }
    if (!strcmp(test, "wrong-channel-audio")) monitor_channel_set(MON_CH_CCTV_1);
    allow_codec = true;
    if (recording || input_live || output_live || network_live || rtsp_live) {
        usleep(20000); assert(monitor_shutdown_busy());
    }
    if (!allow_cloud) {
        wait_flag(&cloud_entered);
        assert(!monitor_shutdown_busy());
        allow_cloud = true;
    }
    recording = input_live = output_live = network_live = rtsp_live = false;
    if (fail_close) {
        pthread_join(cleanup, NULL); assert(monitor_shutdown_busy()); return 0;
    }
    wait_idle();
    assert(cloud_calls == online);
    monitor_shutdown_resume_audio();
    assert(audio_opens == (!strcmp(test, "queued-audio") ? 1 : 0));
    if (audio_opens) assert(last_volume == 45);
    puts("PASS shutdown"); return 0;
}
