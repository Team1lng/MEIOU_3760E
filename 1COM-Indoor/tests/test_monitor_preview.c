/* Exercise the monitor route with and without a local decoder. The network
 * receiver also serves recording and Tuya, independently of the on-screen view. */
#include <assert.h>
#include <string.h>
#include "../src/api/common/leo_monitor.c"

unsigned long long os_get_ms(void) { return get_sys_ms(); }
static bool running, fail_open, screen_enabled;
static int decoder_starts, network_starts;
static moniotr_config test_config;
void tuya_current_channel_set(int ch) { (void)ch; }
moniotr_config *monitor_config_get(void) { return &test_config; }
bool video_decode_open(char type, int width, int height)
{
    assert(type == 0 && width == 1920 && height == 1080);
    ++decoder_starts;
    if (fail_open || running) return false;
    return running = true;
}
bool video_decode_close(void) { running = false; return true; }
bool get_video_decode_state(void) { return running; }
bool video_decode_queue_reset(void) { return running; }
bool video_decode_pause(bool paused) { (void)paused; return running; }
void fb_video_mode_enable(bool enabled) { screen_enabled = enabled; }
bool system_bg_fill_color(unsigned int color, int x, int y, int w, int h)
{ (void)color; (void)x; (void)y; (void)w; (void)h; return true; }
int curr_network_video_receive_eth_id_get(void) { return 0; }
network_device network_local_device_get(void) { return DEVICE_INDOOR_ID1; }
bool device_online_state_get(network_device device) { (void)device; return true; }
int network_common_socket_eth_p_get(char type, int slave, int family)
{ (void)type; (void)family; return slave; }
bool network_video_receive_package_close(void) { return true; }
bool network_video_send_package_close(void) { return true; }
bool network_video_receive_package_open(unsigned long id) { (void)id; ++network_starts; return true; }
bool rtsp_stream_open(char *url) { (void)url; ++network_starts; return true; }
bool rtsp_stream_close(void) { return true; }

int main(int argc, char **argv)
{
    assert(argc == 2);
    bool remote = !strcmp(argv[1], "tuya");
    fail_open = strstr(argv[1], "failure") != NULL;
    monitor_enter_way_set(remote ? MONITOR_ENTER_TUYA : MONITOR_ENTER_MANUAL);
    monitor_channel_set(MON_CH_DOOR_1);
    if (strstr(argv[1], "switch") || remote) monitor_switch();
    else monitor_open(false);
    assert(network_starts == 1);
    assert(screen_enabled == (!fail_open && !remote));
    assert(decoder_starts == (remote ? 0 : 1));
    return 0;
}

int ak_thread_mutex_lock(ak_mutex_t *m) { return pthread_mutex_lock(m); }
int ak_thread_mutex_unlock(ak_mutex_t *m) { return pthread_mutex_unlock(m); }
