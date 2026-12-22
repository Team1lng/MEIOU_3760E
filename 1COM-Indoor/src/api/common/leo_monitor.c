#include "monitor_exit_trace.h"
#include "leo_api.h"
#include "stdbool.h"
#include "video_decode.h"
#include "file_api.h"
#include "network_common.h"
#include "../audio/audio_input.h"
#include "../audio/audio_decode.h"
#include "stdio.h"
#include "ak_thread.h"
#include "ak_common.h"
#include "tuya_sdk.h"
#include <stdatomic.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

static MONITOR_ENTER_WAY monitor_enter_flag = MONITOR_ENTER_NONE;

extern void fb_video_mode_enable(bool);

void monitor_enter_way_set(MONITOR_ENTER_WAY flag)
{
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_MEMORY && PERF_TRACE_EXIT_SIGNAL_PIN
	/* Remote takeover and alarms can leave manual mode without a layout quit. */
	if (monitor_enter_flag == MONITOR_ENTER_MANUAL && flag != MONITOR_ENTER_MANUAL)
		monitor_signal_unpin();
#endif
	monitor_enter_flag = flag;
}

MONITOR_ENTER_WAY monitor_enter_way_get(void)
{
	return monitor_enter_flag;
}

static MONITOR_CH monitor_channel = MON_CH_NONE;

enum {
	SHUTDOWN_WORKER_NONE,
	SHUTDOWN_WORKER_INITIAL,
	SHUTDOWN_WORKER_RETRY
};
static ak_mutex_t shutdown_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool shutdown_pending;
static atomic_int shutdown_worker_request;
static bool shutdown_audio_pending;
static audio_talk_ctrl shutdown_audio;
static MONITOR_CH shutdown_audio_channel;

bool monitor_shutdown_busy(void)
{
	ak_thread_mutex_lock(&shutdown_mutex);
	bool pending = shutdown_pending;
	ak_thread_mutex_unlock(&shutdown_mutex);
	return pending;
}

void monitor_shutdown_cancel_audio(void)
{
	ak_thread_mutex_lock(&shutdown_mutex);
	shutdown_audio_pending = false;
	ak_thread_mutex_unlock(&shutdown_mutex);
}

/* Called on the UI thread after the deferred destination has entered. */
void monitor_shutdown_resume_audio(void)
{
	ak_thread_mutex_lock(&shutdown_mutex);
	bool resume = shutdown_audio_pending && !shutdown_pending &&
		shutdown_audio_channel == monitor_channel;
	audio_talk_ctrl ctrl = shutdown_audio;
	if (!shutdown_pending)
		shutdown_audio_pending = false;
	ak_thread_mutex_unlock(&shutdown_mutex);
	if (resume)
		audio_talk_open(ctrl);
}

void monitor_reset(bool close_decode)
{
	if (monitor_shutdown_busy())
		return;
#if PERF_TRACE_VERBOSE
	extern unsigned long long os_get_ms(void);
	unsigned long long _t0 = os_get_ms(), _t1;
#endif

	/* 先切断网络收发包，避免收包线程在解码器关闭期间继续灌流抢锁。 */
	network_video_receive_package_close();
	network_video_send_package_close();

	if (close_decode)
		video_decode_close();
	else
		video_decode_queue_reset();

#if PERF_TRACE_VERBOSE
	_t1 = os_get_ms();
#endif
	extern bool system_bg_fill_color(unsigned int color, int x, int y, int w, int h);
	system_bg_fill_color(0x00, 0, 0, 1024, 600);
#if PERF_TRACE_VERBOSE
	printf("[PERF] monitor_reset: vdec+net %llu ms, bg_fill %llu ms\n", _t1 - _t0, os_get_ms() - _t1);
#endif
}

extern bool rtsp_stream_open(char *url);

/* The compressed receiver also feeds recording and Tuya when the local codec
 * cannot open. Only select the raw display plane for a live local decoder. */
static void update_local_video_mode(void)
{
	bool show = get_video_decode_state();
	if (monitor_channel == MON_CH_DOOR_1 || monitor_channel == MON_CH_DOOR_2)
		show = show && device_online_state_get(monitor_channel + DEVICE_INDOOR_ID6);
	fb_video_mode_enable(show);
}

void monitor_open(bool reset)
{
	if (monitor_shutdown_busy())
		return;
	Debug_Lib("[%s]==========================>>>\n", __func__);
	if (monitor_channel == MON_CH_NONE)
	{
		return;
	}
	if (reset)
		monitor_reset(true); // 22ms

	extern bool rtsp_stream_close(void);
	rtsp_stream_close();
	video_decode_queue_reset();
#ifndef DHCP_IPCAMERA
	static char buf[96] = {0};
#endif

	if (monitor_channel == MON_CH_DOOR_1 && (device_online_state_get(DEVICE_OUTDOOR_1) || monitor_enter_way_get() == MONITOR_ENTER_CALL))
	{
		int eth_p_id = network_common_socket_eth_p_get(0, network_get_id_outdoor1(network_local_device_get()), 0);
		video_decode_open(0, DECODE_WIDTH, DECODE_HIGHT); // 640, 360);
		network_video_receive_package_open(eth_p_id);	  // while(1);
	}
	else if (monitor_channel == MON_CH_DOOR_2 && (device_online_state_get(DEVICE_OUTDOOR_2) || monitor_enter_way_get() == MONITOR_ENTER_CALL))
	{
		int eth_p_id = network_common_socket_eth_p_get(0, network_get_id_outdoor2(network_local_device_get()), 0);
		video_decode_open(0, DECODE_WIDTH, DECODE_HIGHT); // 640, 360);
		network_video_receive_package_open(eth_p_id);
	}
	else if (monitor_channel == MON_CH_CCTV_1 && monitor_config_get()->cctv1 != NULL)
	{
		video_decode_open(0, DECODE_WIDTH, DECODE_HIGHT); // 640, 360);

#ifndef DHCP_IPCAMERA
		if (monitor_config_get()->cctv1->model)
		{ // HIK
			sprintf(buf, "rtsp://%s:%s@%s:554/Streaming/Channels/1", monitor_config_get()->cctv1->account, monitor_config_get()->cctv1->pwd, monitor_config_get()->cctv1->ip);
		}
		else
		{ // DAH
			sprintf(buf, "rtsp://%s:%s@%s:554/cam/realmonitor?channel=1&subtype=1", monitor_config_get()->cctv1->account, monitor_config_get()->cctv1->pwd, monitor_config_get()->cctv1->ip);
		}
		Debug_Lib("==>>%s\n\n\n\n\n", buf);
		rtsp_stream_open(buf);
#else
		if (monitor_config_get()->cctv1->url[0] == 'r')
			rtsp_stream_open(monitor_config_get()->cctv1->url);
#endif
	}
	else if (monitor_channel == MON_CH_CCTV_2 && monitor_config_get()->cctv2 != NULL)
	{
		video_decode_open(0, DECODE_WIDTH, DECODE_HIGHT); // 640, 360);

#ifndef DHCP_IPCAMERA
		if (monitor_config_get()->cctv2->model)
		{ // HIK
			sprintf(buf, "rtsp://%s:%s@%s:554/Streaming/Channels/1", monitor_config_get()->cctv2->account, monitor_config_get()->cctv2->pwd, monitor_config_get()->cctv2->ip);
		}
		else
		{ // DAH
			sprintf(buf, "rtsp://%s:%s@%s:554/cam/realmonitor?channel=1&subtype=1", monitor_config_get()->cctv2->account, monitor_config_get()->cctv2->pwd, monitor_config_get()->cctv2->ip);
		}
		Debug_Lib("==>>%s\n\n\n\n\n", buf);
		rtsp_stream_open(buf);
#else
		if (monitor_config_get()->cctv2->url[0] == 'r')
			rtsp_stream_open(monitor_config_get()->cctv2->url);
#endif
	}
	else
	{
	}

	if (monitor_enter_way_get() != MONITOR_ENTER_TUYA)
	{
		update_local_video_mode();
	}
	else
	{
		extern bool system_bg_fill_color(unsigned int color, int x, int y, int w, int h);
		system_bg_fill_color(0x00, 0, 0, 1024, 600);
	}
}
extern bool video_decode_pause(bool keep);
void monitor_switch(void)
{
	if (monitor_shutdown_busy())
		return;
	// if(monitor_channel != MON_CH_DOOR_1 &&
	// 	monitor_channel != MON_CH_DOOR_2)
	// {
	// 	return ;
	// }
	int curr_eth_p_id = curr_network_video_receive_eth_id_get();
	int slave_id = 0;

	switch (monitor_channel)
	{
	case MON_CH_DOOR_1:
		slave_id = network_get_id_outdoor1(network_local_device_get());
		break;
	case MON_CH_DOOR_2:
		slave_id = network_get_id_outdoor2(network_local_device_get());
		break;
	case MON_CH_CCTV_1:
		slave_id = 0;
		break;
	case MON_CH_CCTV_2:
		slave_id = 0;
		break;

	default:
		break;
	}
	int eth_p_id = network_common_socket_eth_p_get(0, slave_id, 0);
	if (monitor_channel == MON_CH_NONE)
	{
		return;
	}

	Debug_Lib("%s==========================>>>0x%x   0x%x\n", __func__, curr_eth_p_id, eth_p_id);
	if (curr_eth_p_id != eth_p_id)
		network_video_receive_package_close();

	// video_decode_queue_reset();

	extern bool rtsp_stream_close(void);
	rtsp_stream_close();
	// video_raw_clear();

	if (get_video_decode_state() == true && curr_eth_p_id != eth_p_id)
		video_decode_pause(true);

#ifndef DHCP_IPCAMERA
	static char buf[96] = {0};
#endif

	extern bool rtsp_stream_open(char *url);

	// if (!video_decode_resolution_contrast(DECODE_WIDTH, DECODE_HIGHT))
	{
		video_decode_close();
	}

	if (get_video_decode_state() == false && monitor_enter_way_get() != MONITOR_ENTER_TUYA)
	{
		video_decode_open(0, DECODE_WIDTH, DECODE_HIGHT); // 640, 360);
	}
	// ak_sleep_ms(3000);
	Debug_Lib("monitor_channel%d==>>%p,%p\n\n\n\n\n", monitor_channel, monitor_config_get()->cctv1, monitor_config_get()->cctv2);
	if (monitor_channel == MON_CH_DOOR_1 && (device_online_state_get(DEVICE_OUTDOOR_1) || monitor_enter_way_get() == MONITOR_ENTER_CALL))
	{

		int eth_p_id = network_common_socket_eth_p_get(0, network_get_id_outdoor1(network_local_device_get()), 0);
		network_video_receive_package_open(eth_p_id); // while(1);
	}
	else if (monitor_channel == MON_CH_DOOR_2 && (device_online_state_get(DEVICE_OUTDOOR_2) || monitor_enter_way_get() == MONITOR_ENTER_CALL))
	{

		int eth_p_id = network_common_socket_eth_p_get(0, network_get_id_outdoor2(network_local_device_get()), 0);
		network_video_receive_package_open(eth_p_id);
	}
	else if (monitor_channel == MON_CH_CCTV_1 && monitor_config_get()->cctv1 != NULL)
	{
#ifndef DHCP_IPCAMERA
		if (monitor_config_get()->cctv1->model)
		{ // HIK
			sprintf(buf, "rtsp://%s:%s@%s:554/Streaming/Channels/1", monitor_config_get()->cctv1->account, monitor_config_get()->cctv1->pwd, monitor_config_get()->cctv1->ip);

			// sprintf(buf, "rtsp://%s:%s@%s:554/Streaming/Channels/1","admin","Bcom12345", "192.168.170.103");
		}
		else
		{ // DAH
			sprintf(buf, "rtsp://%s:%s@%s:554/cam/realmonitor?channel=1&subtype=1", monitor_config_get()->cctv1->account, monitor_config_get()->cctv1->pwd, monitor_config_get()->cctv1->ip);
		}
		Debug_Lib("==>>%s\n\n\n\n\n", buf);
		rtsp_stream_open(buf);
#else
		if (monitor_config_get()->cctv1->url[0] == 'r')
		{
			Debug_Lib("==>>%s\n\n\n\n\n", monitor_config_get()->cctv1->url);
			rtsp_stream_open(monitor_config_get()->cctv1->url);

			// rtsp_stream_open("rtsp://admin:123456@172.16.0.117:8554/video");
		}
#endif
	}
	else if (monitor_channel == MON_CH_CCTV_2 && monitor_config_get()->cctv2 != NULL)
	{

#ifndef DHCP_IPCAMERA
		if (monitor_config_get()->cctv2->model)
		{ // HIK
			sprintf(buf, "rtsp://%s:%s@%s:554/Streaming/Channels/1", monitor_config_get()->cctv2->account, monitor_config_get()->cctv2->pwd, monitor_config_get()->cctv2->ip);
			// sprintf(buf, "rtsp://%s:%s@%s:554/Streaming/Channels/1","admin","Bcom12345", "192.168.170.103");
		}
		else
		{ // DAH
			sprintf(buf, "rtsp://%s:%s@%s:554/cam/realmonitor?channel=1&subtype=1", monitor_config_get()->cctv2->account, monitor_config_get()->cctv2->pwd, monitor_config_get()->cctv2->ip);
		}
		Debug_Lib("==>>%s\n\n\n\n\n", buf);
		rtsp_stream_open(buf);
#else
		if (monitor_config_get()->cctv2->url[0] == 'r')
		{
			Debug_Lib("==>>%s\n\n\n\n\n", monitor_config_get()->cctv2->url);
			rtsp_stream_open(monitor_config_get()->cctv2->url);
		}

#endif
	}

	Debug_Lib("==>>\n\n\n\n\n");
	extern bool system_bg_fill_color(unsigned int color, int x, int y, int w, int h);
	system_bg_fill_color(0x00, 0, 0, 1024, 600);
	if (monitor_enter_way_get() != MONITOR_ENTER_TUYA)
	{
		update_local_video_mode();
	}
	else
	{
	}
}

void monitor_close(void)
{
	if (monitor_shutdown_busy()) {
		monitor_channel = MON_CH_NONE;
		return;
	}
	monitor_reset(true);

	monitor_channel = MON_CH_NONE;
	extern bool rtsp_stream_close(void);
	rtsp_stream_close();
}

void monitor_close_1(void)
{
	if (monitor_shutdown_busy())
		return;
	monitor_reset(true);
	extern bool rtsp_stream_close(void);
	rtsp_stream_close();
	// video_raw_clear();
}

MONITOR_CH monitor_channel_get(void)
{
	return monitor_channel;
}
void monitor_channel_set(MONITOR_CH ch)
{
	monitor_channel = ch;
	extern void tuya_current_channel_set(int channel);
	tuya_current_channel_set(monitor_channel);
}
static AUDIO_TALK_PATTERN audio_talk_status = AI_AO_C;
static bool audiocast = false;

void audio_send_task_open(audio_talk_ctrl *ctrl)
{
	if (ctrl->option & (1 << AUDIO_SEND_EN))
	{
		int eth_p_id = 0;
		int slave_id = 0;
		slave_id = network_get_id_slave_id(network_local_device_get(), ctrl->user.dev_id);
		eth_p_id = network_common_socket_eth_p_get(1, slave_id, ctrl->user.family_id);
		Debug_Lib("%d ,%d ,%d ,0x%x\n\n\n", ctrl->user.dev_id, ctrl->user.family_id, slave_id, eth_p_id);

		if (network_audio_send_task_eth_id() != eth_p_id)
		{
			network_audio_send_package_close();
			network_audio_send_package_open(eth_p_id);
		}
	}

	return;
}
void audio_receive_task_open(audio_talk_ctrl *ctrl)
{
	if (ctrl->option & (1 << AUDIO_RECEIVE_EN))
	{
		int eth_p_id = 0;
		int slave_id = 0;
		slave_id = network_get_id_slave_id(network_local_device_get(), ctrl->user.dev_id);
		eth_p_id = network_common_socket_eth_p_get(1, slave_id, ctrl->user.family_id);
		Debug_Lib("%d ,%d ,%d ,0x%x\n\n\n", ctrl->user.dev_id, ctrl->user.family_id, slave_id, eth_p_id);

		if (network_audio_receive_task_eth_id() != eth_p_id)
		{
			network_audio_receive_package_close();
			network_audio_receive_package_open(eth_p_id);
		}
	}

	return;
}
void audio_decode_task_open(audio_talk_ctrl *ctrl)
{

	if (ctrl->option & (1 << AUDIO_OUT_EN))
	{
		Debug_Lib("ctrl->vol:%d\n\n\n", ctrl->vol);
		extern void audio_data_decode_power(bool enable);
		audio_decode_open(ctrl->vol);
		audio_data_decode_power(true);
		audio_decode_start();
	}
	else
	{
		Debug_Lib("\n\n\n");
		audio_decode_stop();
	}
}
void audio_input_task_open(audio_talk_ctrl *ctrl)
{
	Debug_Lib("\n\n\n");
	if (ctrl->option & (1 << AUDIO_IN_EN))
	{
		audio_input_open();
		audio_input_start();
	}
	else
	{
		audio_input_stop();
	}
}

static void (*audio_operation_func[])(audio_talk_ctrl *ctrl) =
	{
		audio_send_task_open,
		audio_receive_task_open,
		audio_decode_task_open,
		audio_input_task_open,
};
#if 1
bool audio_talk_open(audio_talk_ctrl ctrl)
{
	ak_thread_mutex_lock(&shutdown_mutex);
	if (shutdown_pending) {
		shutdown_audio = ctrl;
		shutdown_audio_channel = monitor_channel;
		shutdown_audio_pending = true;
		ak_thread_mutex_unlock(&shutdown_mutex);
		return true;
	}
	ak_thread_mutex_unlock(&shutdown_mutex);
	Debug_Lib("%s ----------> [device]:%d   [talk_mode] %d [open_audiocast] :%d   [audio_decode]:%d  [family_id]:%d\n\r", __func__, ctrl.user.dev_id, ctrl.talk_pattern, ctrl.open_audiocast, ctrl.audio_decode, ctrl.user.family_id);

	if (ctrl.user.dev_id == DEVICE_CCTV_1 || ctrl.user.dev_id == DEVICE_CCTV_2)
	{
		return false;
	}

	int audio_operation_num = sizeof(audio_operation_func) / sizeof(audio_operation_func[0]);

	for (int i = 0; i < audio_operation_num; i++)
	{
		if (audio_operation_func[i])
		{
			audio_operation_func[i](&ctrl);
		}
	}
	return true;
}
// talk_mode : 0 -> ai close  ao close
//			  1 -> ai open  ao close
//			  2 -> ai close  ao open
//			  3 -> ai open  ao open
#else
bool audio_talk_open(audio_talk_ctrl ctrl)
{

	Debug_Lib("%s ----------> [device]:%d   [talk_mode] %d [open_audiocast] :%d   [audio_decode]:%d  [family_id]:%d\n\r", __func__, ctrl.user.dev_id, ctrl.talk_pattern, ctrl.open_audiocast, ctrl.audio_decode, ctrl.user.family_id);
	extern void audio_data_decode_power(bool enable);

	if (ctrl.user.dev_id == DEVICE_CCTV_1 || ctrl.user.dev_id == DEVICE_CCTV_2)
	{
		return false;
	}

	if (audiocast == false && ctrl.open_audiocast == true)
	{
		if (ctrl.user.dev_id == network_local_device_get())
		{
			return false;
		}

		audiocast = ctrl.open_audiocast;

		audio_send_task_open(&(ctrl.user));
		audio_receive_task_open(&(ctrl.user));

		audio_decode_open(ctrl.vol);
	}

	audio_data_decode_power(ctrl.audio_decode);
	Debug_Lib("%s ----------> [DEVICE]:%d   [talk_mode] %d [open_audiocast] :%d   [audio_decode]:%d\n\r", __func__, ctrl.user.dev_id, ctrl.talk_pattern, ctrl.open_audiocast, ctrl.audio_decode);
	if (ctrl.talk_pattern == AI_AO_C)
	{
		audio_input_stop();
		audio_decode_stop();
		Debug_Lib("%s=======AI_AO_C=========:::>>\n\r", __func__);
	}
	else if (ctrl.talk_pattern == AI_O_AO_C)
	{
		audio_input_start();
		audio_decode_stop();
		Debug_Lib("%s=======AI_O_AO_C=========:::>>\n\r", __func__);
	}
	else if (ctrl.talk_pattern == AI_C_AO_O)
	{
		audio_decode_start();
		audio_input_stop();
		Debug_Lib("%s=======AI_C_AO_O=========:::>>%d\n\r", __func__, __LINE__);
	}
	else if (ctrl.talk_pattern == AI_AO_O)
	{
		audio_input_open();
		audio_input_start();
		audio_decode_start();
		Debug_Lib("%s==========AI_AO_O======:::>>\n\r", __func__);
	}

	audio_talk_status = ctrl.talk_pattern;
	return true;
}
#endif

bool audio_talk_close(bool all_close)
{
	Debug_Lib("%s <<========================:%d\n", __func__, audiocast);
	// if (audiocast == false)
	// {
	// 	Debug_Lib("device audio not talk \n");
	// 	return false;
	// }
	audiocast = false;
	/* Kick off capture/AEC teardown before touching the network workers. */
	if (all_close)
		audio_input_close();
	network_audio_send_package_close();
	network_audio_receive_package_close();

	if (all_close)
	{
		audio_decode_close();

		audio_talk_status = AI_AO_C;
	}
	return true;
}

AUDIO_TALK_PATTERN is_audio_talk_open(void)
{
	return audio_talk_status;
}

static void *monitor_shutdown_task(void *unused)
{
	(void)unused;
	extern unsigned long long os_get_ms(void);
#if PERF_TRACE_VERBOSE
	unsigned long long start = os_get_ms();
#endif
	bool had_decoder = get_video_decode_state();
	bool closed = video_decode_close();
	extern bool rtsp_stream_close(void);
	rtsp_stream_close();
	bool report_light = tuya_ipc_register_status_get() == E_IPC_ACTIVEATED;
	/* These workers own their buffers and AVI handle until normal finalization.
	 * A slow/full card must not make the UI reuse them or force-free a codec. */
	extern bool rtsp_stream_worker_running(void);
	extern bool video_decode_wait_thread_status(void);
	while (is_video_recording() || audio_input_is_running() || audio_decode_is_running() ||
			video_decode_wait_thread_status() || network_video_workers_running() ||
			network_audio_workers_running() || rtsp_stream_worker_running())
		ak_sleep_ms(10);
	if (had_decoder && !closed) {
		fprintf(stderr, "Monitor shutdown: codec close failed; media remains blocked\n");
		return NULL;
	}
#if PERF_TRACE_VERBOSE
	printf("[PERF] monitor shutdown complete: %llu ms\n", os_get_ms() - start);
#endif
	ak_thread_mutex_lock(&shutdown_mutex);
	shutdown_pending = false;
	ak_thread_mutex_unlock(&shutdown_mutex);
	/* 灯光 DP 上报可能因 MQTT 超时阻塞 2s 以上，但它不持有音视频/解码
	 * 资源；放到释放 shutdown_pending 之后，待机页已可响应重新进入。 */
	if (report_light) {
#if PERF_TRACE_VERBOSE
		unsigned long long report_start = os_get_ms();
#endif
		int result = tuya_dp_138_response_light_switch(false);
#if PERF_TRACE_VERBOSE
		printf("[PERF] monitor shutdown light DP 138: rc=%d, %llu ms\n",
			result, os_get_ms() - report_start);
#else
		(void)result;
#endif
	}
	return NULL;
}

/* Persistent worker created at boot. Creating a thread at monitor exit maps a
 * new stack while recording finalization saturates I/O; that took 0.4-1 s. */
/* Keep the UI handoff on the normal write path. A single counter tick
 * survives a late reader (e.g. while the previous DP report is in flight). */
static int shutdown_event = -1;
static bool shutdown_worker_ready;

#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
/* Access only under shutdown_mutex. The original exit callback timestamp
 * identifies this request across retries, polls and a delayed worker. */
static struct shutdown_ticket {
	long long callback_us;
	int64_t queued_ns, first_signal_ns;
	unsigned signals;
} queued_ticket;
#endif

static void *monitor_shutdown_worker_loop(void *unused)
{
	(void)unused;
	for (;;) {
		struct pollfd pfd = { .fd = shutdown_event, .events = POLLIN };
		int rc = poll(&pfd, 1, -1);
		if (rc < 0 && errno == EINTR)
			continue;
		uint64_t ticks;
		ssize_t n = rc > 0 && (pfd.revents & POLLIN) ?
			read(shutdown_event, &ticks, sizeof(ticks)) : -1;
		if (n < 0 && rc > 0 && (pfd.revents & POLLIN) &&
		    (errno == EINTR || errno == EAGAIN))
			continue;
		ak_thread_mutex_lock(&shutdown_mutex);
		if (n != sizeof(ticks)) {
			/* No other worker can have claimed a pending request. Let the
			 * next UI poll use the existing thread-creation fallback. */
			shutdown_worker_ready = false;
			if (shutdown_pending)
				atomic_store_explicit(&shutdown_worker_request, SHUTDOWN_WORKER_RETRY, memory_order_relaxed);
			close(shutdown_event);
			shutdown_event = -1;
			ak_thread_mutex_unlock(&shutdown_mutex);
			return NULL;
		}
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
		struct shutdown_ticket ticket = queued_ticket;
		int64_t claim_ns = ticket.callback_us >= 0 ? perf_trace_now().wall_ns : -1;
#endif
		ak_thread_mutex_unlock(&shutdown_mutex);
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
		int64_t start_ns = ticket.callback_us >= 0 ? perf_trace_now().wall_ns : -1;
#endif
		monitor_shutdown_task(NULL);
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
		/* No serial output while holding the mutex or starting teardown.
		 * The next request may already be queued. Use only our local copy. */
		if (ticket.callback_us >= 0) {
			int saved_errno = errno;
			printf("[PERF_R25] worker callback_us=%lld path=persistent signals=%u"
			       " queued_us=%lld first_signal_us=%lld claim_us=%lld start_us=%lld"
			       " signal_to_claim_us=%lld\n",
			       ticket.callback_us, ticket.signals, perf_trace_us(0, ticket.queued_ns),
			       perf_trace_us(0, ticket.first_signal_ns), perf_trace_us(0, claim_ns),
			       perf_trace_us(0, start_ns), perf_trace_us(ticket.first_signal_ns, claim_ns));
			errno = saved_errno;
		}
#endif
	}
	return NULL;
}

void monitor_shutdown_worker_init(void)
{
	ak_thread_mutex_lock(&shutdown_mutex);
	if (shutdown_worker_ready) {
		ak_thread_mutex_unlock(&shutdown_mutex);
		return;
	}
	ak_pthread_t worker;
	shutdown_event = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
	if (shutdown_event < 0 || ak_thread_create(&worker, monitor_shutdown_worker_loop, NULL,
			ANYKA_THREAD_NORMAL_STACK_SIZE, -1) != 0) {
		if (shutdown_event >= 0) close(shutdown_event);
		shutdown_event = -1;
		ak_thread_mutex_unlock(&shutdown_mutex);
		fprintf(stderr, "monitor shutdown worker unavailable, using fallback\n");
		return;
	}
	ak_thread_detach(worker);
	shutdown_worker_ready = true;
	ak_thread_mutex_unlock(&shutdown_mutex);
}

typedef struct {
	perf_trace_stamp claim[2];
	perf_trace_stamp create[2];
	perf_trace_stamp finish[2];
	int create_rc;
	int detach_rc;
	bool retry;
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
	bool persistent;
	perf_trace_stamp signaled;
	int signal_rc, unlock_rc;
#endif
#if PERF_TRACE_EXIT_PHASE_USAGE
	struct monitor_usage_point signal_usage[2];
#endif
} shutdown_worker_trace;

#if PERF_TRACE_VERBOSE
/* Preserve the first attempt even if a later poll has to retry. */
static struct shutdown_trace {
	bool queued, attempted;
	perf_trace_stamp enqueue_start, acquired;
	shutdown_worker_trace first;
#if PERF_TRACE_EXIT_HANDOFF
	long long callback_us;
#if PERF_TRACE_EXIT_HANDOFF_USAGE
	struct monitor_usage_point usage[2];
#endif
#endif
} handoff, saved_handoff;

void monitor_shutdown_snapshot(void)
{
	saved_handoff = handoff;
}

static void report_enqueue(perf_trace_stamp start, perf_trace_stamp acquired)
{
	int saved_errno = errno;
	printf("[PERF_R5] shutdown enqueue (wall_us/thread_cpu_us; -1=unavailable): enqueue_lock=%lld/%lld\n",
	       MONITOR_TRACE_PAIR(start, acquired));
	errno = saved_errno;
}

static void monitor_shutdown_report_worker(const shutdown_worker_trace *trace);

void monitor_shutdown_report(long long callback_us)
{
	if (!saved_handoff.queued)
		return;
	report_enqueue(saved_handoff.enqueue_start, saved_handoff.acquired);
	if (saved_handoff.attempted)
		monitor_shutdown_report_worker(&saved_handoff.first);
#if PERF_TRACE_EXIT_HANDOFF
	if (callback_us < 0 || callback_us != saved_handoff.callback_us)
		return;
#if PERF_TRACE_EXIT_HANDOFF_USAGE
	monitor_usage_report(callback_us, "ui", "worker_request", &saved_handoff.usage[0], &saved_handoff.usage[1]);
#endif
	const shutdown_worker_trace *t = &saved_handoff.first;
	if (!saved_handoff.attempted) {
		printf("[PERF_R25] handoff callback_us=%lld path=already_claimed\n", callback_us);
	} else if (t->persistent) {
		printf("[PERF_R25] handoff callback_us=%lld path=persistent attempt=%s"
		       " signal_us=%lld signaled_us=%lld unlocked_us=%lld signal_rc=%d unlock_rc=%d"
		       " (wall_us/thread_cpu_us) signal=%lld/%lld unlock=%lld/%lld\n",
		       callback_us, t->retry ? "retry" : "initial", perf_trace_us(0, t->create[0].wall_ns),
		       perf_trace_us(0, t->signaled.wall_ns), perf_trace_us(0, t->create[1].wall_ns),
		       t->signal_rc, t->unlock_rc, MONITOR_TRACE_PAIR(t->create[0], t->signaled),
		       MONITOR_TRACE_PAIR(t->signaled, t->create[1]));
	} else {
		printf("[PERF_R25] handoff callback_us=%lld path=fallback attempt=%s create_rc=%d"
		       " (wall_us/thread_cpu_us) create=%lld/%lld\n", callback_us,
		       t->retry ? "retry" : "initial", t->create_rc, MONITOR_TRACE_PAIR(t->create[0], t->create[1]));
	}
#if PERF_TRACE_EXIT_PHASE_USAGE
	if (t->persistent)
		monitor_exit_usage_pair_report(callback_us, "shutdown_signal",
			&t->signal_usage[0], &t->signal_usage[1]);
#endif
#else
	(void)callback_us;
#endif
}
#endif

static bool monitor_shutdown_try_start_worker(shutdown_worker_trace *trace)
{
#if PERF_TRACE_EXIT_PHASE_USAGE
	trace->signal_usage[0].present = trace->signal_usage[1].present = false;
#endif
	/* Sample when work appears queued. The mutex still decides the claim. */
	bool time_claim = atomic_load_explicit(&shutdown_worker_request, memory_order_relaxed)
		!= SHUTDOWN_WORKER_NONE;
	if (time_claim)
		trace->claim[0] = perf_trace_now();
	ak_thread_mutex_lock(&shutdown_mutex);
	if (time_claim)
		trace->claim[1] = perf_trace_now();
	int request = atomic_load_explicit(&shutdown_worker_request, memory_order_relaxed);
	bool start = shutdown_pending && request != SHUTDOWN_WORKER_NONE;
	if (start && shutdown_worker_ready) {
		/* Transfer ownership once. Later UI polls must not enqueue a second tick. */
		trace->retry = request == SHUTDOWN_WORKER_RETRY;
		trace->create[0] = perf_trace_now();
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
		trace->persistent = true;
		bool measure = queued_ticket.callback_us >= 0;
		if (measure) {
			if (queued_ticket.signals == 0)
				queued_ticket.first_signal_ns = trace->create[0].wall_ns;
			++queued_ticket.signals;
		}
#if PERF_TRACE_EXIT_PHASE_USAGE
		monitor_usage_capture(&trace->signal_usage[0], perf_trace_now());
#endif
#endif
		const uint64_t tick = 1;
		int signal_rc = write(shutdown_event, &tick, sizeof(tick)) == sizeof(tick) ? 0 : errno;
		atomic_store_explicit(&shutdown_worker_request,
			signal_rc ? SHUTDOWN_WORKER_RETRY : SHUTDOWN_WORKER_NONE, memory_order_relaxed);
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
		trace->signal_rc = signal_rc;
#if PERF_TRACE_EXIT_PHASE_USAGE
		monitor_usage_capture(&trace->signal_usage[1], perf_trace_now());
#endif
		if (measure)
			trace->signaled = perf_trace_now();
		trace->unlock_rc = ak_thread_mutex_unlock(&shutdown_mutex);
#else
		ak_thread_mutex_unlock(&shutdown_mutex);
#endif
		trace->create[1] = perf_trace_now();
		if (!time_claim) {
			trace->claim[0] = (perf_trace_stamp){-1, -1};
			trace->claim[1] = trace->claim[0];
		}
		trace->create_rc = 0;
		trace->finish[0] = trace->finish[1] = perf_trace_now();
		trace->detach_rc = 0;
		return true;
	}
	atomic_store_explicit(&shutdown_worker_request, SHUTDOWN_WORKER_NONE, memory_order_relaxed);
	ak_thread_mutex_unlock(&shutdown_mutex);
	if (!start)
		return false;

	/* An enqueue racing the first read can leave the claim time unavailable. */
	if (!time_claim) {
		trace->claim[0] = (perf_trace_stamp){-1, -1};
		trace->claim[1] = trace->claim[0];
	}
	trace->retry = request == SHUTDOWN_WORKER_RETRY;
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
	trace->persistent = false;
	trace->signaled = (perf_trace_stamp){-1, -1};
	trace->signal_rc = trace->unlock_rc = -1;
#endif
	ak_pthread_t worker;
	trace->create[0] = perf_trace_now();
	trace->create_rc = ak_thread_create(&worker, monitor_shutdown_task, NULL,
		ANYKA_THREAD_NORMAL_STACK_SIZE, -1);
	trace->create[1] = perf_trace_now();
	if (trace->create_rc != 0) {
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
		trace->detach_rc = -1;
#endif
		/* The UI retries on its next event tick. Retain the gate and all media
		 * resources; low memory must not turn this request into a blocking join. */
		trace->finish[0] = perf_trace_now();
		ak_thread_mutex_lock(&shutdown_mutex);
		atomic_store_explicit(&shutdown_worker_request, SHUTDOWN_WORKER_RETRY, memory_order_relaxed);
		ak_thread_mutex_unlock(&shutdown_mutex);
	} else {
		trace->finish[0] = perf_trace_now();
		trace->detach_rc = ak_thread_detach(worker);
	}
	trace->finish[1] = perf_trace_now();
	return true;
}

static void monitor_shutdown_report_worker(const shutdown_worker_trace *trace)
{
#if !PERF_TRACE_VERBOSE
	(void)trace;
	return;
#endif
	int saved_errno = errno;
	char detach_rc[16] = "skipped";
	if (trace->create_rc == 0)
		snprintf(detach_rc, sizeof(detach_rc), "%d", trace->detach_rc);
	printf("[PERF_R5] shutdown worker (wall_us/thread_cpu_us; -1=unavailable): "
		"attempt=%s create_rc=%d detach_rc=%s claim_lock=%lld/%lld create=%lld/%lld %s=%lld/%lld\n",
		trace->retry ? "retry" : "initial", trace->create_rc, detach_rc,
		perf_trace_us(trace->claim[0].wall_ns, trace->claim[1].wall_ns),
		perf_trace_us(trace->claim[0].cpu_ns, trace->claim[1].cpu_ns),
		perf_trace_us(trace->create[0].wall_ns, trace->create[1].wall_ns),
		perf_trace_us(trace->create[0].cpu_ns, trace->create[1].cpu_ns),
		trace->create_rc ? "requeue" : "detach",
		perf_trace_us(trace->finish[0].wall_ns, trace->finish[1].wall_ns),
		perf_trace_us(trace->finish[0].cpu_ns, trace->finish[1].cpu_ns));
	errno = saved_errno;
}

void monitor_shutdown_poll(void)
{
	if (atomic_load_explicit(&shutdown_worker_request, memory_order_relaxed) == SHUTDOWN_WORKER_NONE)
		return;
	shutdown_worker_trace trace;
	if (monitor_shutdown_try_start_worker(&trace))
		monitor_shutdown_report_worker(&trace);
}

bool monitor_close_async(MONITOR_CH channel)
{
#if PERF_TRACE_VERBOSE
	handoff.queued = false;
#endif
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
	const long long callback_us = monitor_exit_armed_us();
#endif
	perf_trace_stamp perf[7];
	perf[0] = perf_trace_now();
	ak_thread_mutex_lock(&shutdown_mutex);
	if (shutdown_pending) {
		ak_thread_mutex_unlock(&shutdown_mutex);
		return false;
	}
	shutdown_pending = true;
	shutdown_audio_pending = false;
	ak_thread_mutex_unlock(&shutdown_mutex);

	perf[1] = perf_trace_now();
	/* Request-only operations: no queue-reset lock, decoder join or SDK call. */
	video_decode_request_stop();
	record_video_stop(0x00);
	perf[2] = perf_trace_now();
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_USAGE
	monitor_exit_usage_mark(MON_EXIT_VIDEO_BEGIN, perf[2]);
#endif
	network_video_receive_package_stop();
	network_video_send_package_close();
	perf[3] = perf_trace_now();
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_USAGE
	monitor_exit_usage_mark(MON_EXIT_VIDEO_END, perf[3]);
#endif
	audio_talk_close(true);
	perf[4] = perf_trace_now();
	monitor_channel = MON_CH_NONE;
	network_cmd_data data = {0};
	data.device = channel == MON_CH_DOOR_1 ? DEVICE_OUTDOOR_1 :
		channel == MON_CH_DOOR_2 ? DEVICE_OUTDOOR_2 : DEVICE_UNKONW;
	data.cmd = NET_COMMON_CMD_LIGHT;
	data.arg1 = 0;
	network_send_cmd_data(&data);
	perf[5] = perf_trace_now();
#if PERF_TRACE_VERBOSE
	perf_trace_stamp enqueue_start = perf[5];
#endif
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_USAGE
	monitor_exit_usage_mark(MON_EXIT_WORKER_BEGIN, perf[5]);
#elif PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF_USAGE
	if (callback_us >= 0) {
		monitor_usage_capture(&handoff.usage[0], perf[5]);
		/* Keep the first probe out of the R5 enqueue_lock interval. */
		enqueue_start = handoff.usage[0].ready;
	}
#endif
	ak_thread_mutex_lock(&shutdown_mutex);
	perf_trace_stamp enqueue_acquired = perf_trace_now();
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF
	queued_ticket = (struct shutdown_ticket){callback_us, enqueue_acquired.wall_ns, -1, 0};
#endif
	atomic_store_explicit(&shutdown_worker_request, SHUTDOWN_WORKER_INITIAL, memory_order_relaxed);
	ak_thread_mutex_unlock(&shutdown_mutex);
	shutdown_worker_trace trace = {.detach_rc = -1};
	bool attempted = monitor_shutdown_try_start_worker(&trace);
	perf[6] = perf_trace_now();
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_USAGE
	monitor_exit_usage_mark(MON_EXIT_WORKER_END, perf[6]);
#elif PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_HANDOFF_USAGE
	if (callback_us >= 0) {
		monitor_usage_capture(&handoff.usage[1], perf[6]);
	}
#endif
	const char *names[] = {"gate", "record_stop", "video_stop", "audio_stop", "light_cmd", "worker"};
	perf_trace_stamp output[2];
	output[0] = perf_trace_now();
	monitor_exit_group("shutdown request", names, perf, 6);
	output[1] = perf_trace_now();
	const char *output_names[] = {"output"};
	monitor_exit_group("shutdown diagnostics", output_names, output, 1);
#if PERF_TRACE_VERBOSE
	if (monitor_exit_collecting()) {
#if PERF_TRACE_EXIT_HANDOFF
		handoff.callback_us = callback_us;
#endif
		handoff.queued = true;
		handoff.enqueue_start = enqueue_start;
		handoff.acquired = enqueue_acquired;
		handoff.attempted = attempted;
		if (attempted)
			handoff.first = trace;
		return true;
	}
	report_enqueue(enqueue_start, enqueue_acquired);
#else
	(void)enqueue_acquired;
#endif
	if (attempted)
		monitor_shutdown_report_worker(&trace);
	return true;
}
