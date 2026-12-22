#include "avilib.h"
#include "ak_thread.h"
#include "stdio.h"
#include "ak_mem.h"
#include "ak_ao.h"
#include "queue.h"
#include "stdbool.h"
#include "ak_vdec.h"
#include "video_decode.h"
#include "leo_api.h"
#include "audio_output.h"
#include "file_api.h"
#include <errno.h>
#include <stdatomic.h>
#include <unistd.h>
#define AVI_AUDIO_FRAME_SIZE 4096 // 1024
#define VIDEO_PLAY_QUEUE_MAX 5

/* Open and stop own the joinable session. Workers never take the control
 * mutex, so the owner can join them while status queries keep responding. */
static pthread_mutex_t playback_control = PTHREAD_MUTEX_INITIALIZER;
static pthread_mutex_t playback_state = PTHREAD_MUTEX_INITIALIZER;
static atomic_bool video_play_task_run;
static atomic_bool video_play_thread_run;
static atomic_bool playback_decode_failed;
static enum video_play_update pending_update;
static char video_play_file_path[MEDIA_PATH_MAX];
static ak_pthread_t thread_id;

extern int media_thumb_playback_acquire(enum encode_output_type type);
extern void media_thumb_playback_invalidate(int handle);
extern void media_thumb_playback_release(int handle);
extern void audio_output_restart(void);
extern void thumb_stream_send(int handle, unsigned char *data, int len);

typedef struct
{
	void *prev;
	void *next;

	unsigned char *data;
	unsigned int len;
} video_play_queue;

typedef struct
{
	atomic_bool run;
	int handle_id;
	ak_pthread_t thread_id;
} video_play_info;

static ak_mutex_t video_play_video_head_mutex;
static ak_mutex_t video_play_video_free_mutex;

static ak_mutex_t video_play_audio_head_mutex;
static ak_mutex_t video_play_audio_free_mutex;

static queue_s video_play_video_queue_head;
static queue_s video_play_audio_queue_head;

static queue_s video_play_video_queue_free;
static queue_s video_play_audio_queue_free;

static video_play_queue video_play_video_queue_buffer[VIDEO_PLAY_QUEUE_MAX];
static video_play_queue video_play_audio_queue_buffer[VIDEO_PLAY_QUEUE_MAX];

static int video_play_video_frame_index = 0;
static int video_play_audio_frame_index = 0;
static int video_play_video_frame_total = 0;
static double video_play_video_frame_duration = 0;

static bool video_play_video_frame_eof = false;

static unsigned long long video_play_clock_base = 0;

#define PLAY_VIDEO_STATE_IDLE 0X00
#define PLAY_VIDEO_STATE_PLAY 0X02
#define PLAY_VIDEO_STATE_PAUSE 0X03
static atomic_uchar video_play_state = PLAY_VIDEO_STATE_IDLE;

static void video_play_queue_node_del(char type, video_play_queue *node)
{
	if (node != NULL)
	{
		if (node->data != NULL)
		{
			ak_mem_free(node->data);
			node->data = NULL;
		}

		queue_s *queue_free = type == 0 ? (&video_play_video_queue_free) : (&video_play_audio_queue_free);

		ak_mutex_t *pmutex = type == 0 ? (&video_play_video_free_mutex) : (&video_play_audio_free_mutex);

		ak_thread_mutex_lock(pmutex);
		queue_insert((queue_s *)node, queue_free);
		ak_thread_mutex_unlock(pmutex);
	}
}

/* An empty free list applies backpressure; an allocation failure ends this
 * session and returns the reserved queue node to its owner immediately. */
static int reserve_packet(char type, int size, video_play_queue **packet)
{
	queue_s *free_nodes = type == 0 ? &video_play_video_queue_free : &video_play_audio_queue_free;
	ak_mutex_t *mutex = type == 0 ? &video_play_video_free_mutex : &video_play_audio_free_mutex;
	ak_thread_mutex_lock(mutex);
	video_play_queue *node = queue_empty(free_nodes) ? NULL : (video_play_queue *)queue_delete_next(free_nodes);
	ak_thread_mutex_unlock(mutex);
	*packet = NULL;
	if (!node)
		return -EAGAIN;
	node->data = ak_mem_alloc(MODULE_ID_VDEC, size);
	if (!node->data) {
		video_play_queue_node_del(type, node);
		return -ENOMEM;
	}
	node->len = size;
	*packet = node;
	return 0;
}

bool video_play_wait_thread_quit(void)
{
	int timeout = 300;
	while (timeout--)
	{
		if (video_play_thread_run == false)
		{
			return true;
		}
		usleep(10 * 1000);
	}
	return false;
}

static double video_frame_duration_get(avi_t *handle)
{
	double fps = AVI_frame_rate(handle);
	return 1000.0 / (fps > 0 ? fps : 0.1);
}

static double audio_frame_duration_get(long sample, int ch, int byte)
{
	return (AVI_AUDIO_FRAME_SIZE /* * 8  */ * 1000.0) / (sample * byte * ch /* + 0.0001 */);
}

extern void screen_force_refresh(void);

static void wait_playback_time(video_play_info *worker, unsigned long long delay)
{
	while (worker->run && video_play_task_run && !playback_decode_failed && delay) {
		unsigned int pause = delay < 10 ? (unsigned int)delay : 10;
		ak_sleep_ms(pause);
		delay -= pause;
	}
}

static void *video_play_decode_frame_task(void *arg)
{
	video_play_info *frame_info = arg;
	bool first = true;
	while (frame_info->run) {
		struct ak_vdec_frame frame = {0};
		if (ak_vdec_get_frame(frame_info->handle_id, &frame) == 0) {
			pthread_mutex_lock(&playback_state);
			if (video_play_video_frame_index == 0) {
				first = true;
				video_play_clock_base = get_sys_ms();
			}
			double duration = video_play_video_frame_duration;
			unsigned long long pts = video_play_clock_base +
				(unsigned long long)(video_play_video_frame_index++ * duration);
			pthread_mutex_unlock(&playback_state);

			unsigned long long now = get_sys_ms();
			bool due = now < pts || now - pts < duration;
			if (now < pts)
				wait_playback_time(frame_info, pts - now);
			bool copied = due && frame_info->run && video_play_task_run && !playback_decode_failed && video_raw_push_frame(&frame);
			if (ak_vdec_release_frame(frame_info->handle_id, &frame) != 0) {
				if (!playback_decode_failed)
					media_thumb_playback_invalidate(frame_info->handle_id);
				playback_decode_failed = true;
				/* Continue returning any other frames until the old synchronous
				 * send has completed. The owner then stops this worker. */
				copied = false;
			}
			if (copied) {
				if (first) {
					pthread_mutex_lock(&playback_state);
					pending_update = VIDEO_PLAY_FIRST_FRAME;
					pthread_mutex_unlock(&playback_state);
					first = false;
				}
				screen_force_refresh();
			}
		}
		ak_sleep_ms(1);
	}
	ak_thread_exit();
	return NULL;
}

static void *video_play_decode_video_task(void *arg)
{
	video_play_info *decode_info = arg;

	while (decode_info->run && !playback_decode_failed)
	{
		video_play_queue *node = NULL;
		ak_thread_mutex_lock(&video_play_video_head_mutex);
		if (queue_empty(&video_play_video_queue_head) == 0)
		{
			node = (video_play_queue *)queue_delete_next(&video_play_video_queue_head);
		}
		ak_thread_mutex_unlock(&video_play_video_head_mutex);
		if (node != NULL)
		{
			thumb_stream_send(decode_info->handle_id, node->data, node->len);
			video_play_queue_node_del(0, node);
		}

		ak_sleep_ms(1);
	}

	ak_thread_exit();
	return NULL;
}

static void *video_play_audio_decode_task(void *arg)
{
	video_play_info *decode_info = (video_play_info *)arg;

	double frame_duration = audio_frame_duration_get(AK_AUDIO_SAMPLE_RATE_16000, 1, 2);
	printf("audio play duration:%lf \n", frame_duration);

	while (decode_info->run == true)
	{
		if (video_play_state == PLAY_VIDEO_STATE_PAUSE)
		{
			ak_sleep_ms(10);
			continue;
		}
		video_play_queue *node = NULL;
		ak_thread_mutex_lock(&video_play_audio_head_mutex);
		if (queue_empty(&video_play_audio_queue_head) == 0)
		{
			node = (video_play_queue *)queue_delete_next(&video_play_audio_queue_head);
		}
		ak_thread_mutex_unlock(&video_play_audio_head_mutex);

		if (node != NULL)
		{
			if (audio_output_volume_get() != 100)
			{
				audio_output_volume_set(100);
			}

			pthread_mutex_lock(&playback_state);
			if (video_play_audio_frame_index == 0)
			{
				video_play_clock_base = get_sys_ms();
			}
			unsigned long long cur_pts = get_sys_ms();
			unsigned long long a_pts = video_play_clock_base + (unsigned long long)(video_play_audio_frame_index * frame_duration);
			video_play_audio_frame_index++;
			pthread_mutex_unlock(&playback_state);
			if (cur_pts < a_pts && a_pts - cur_pts > (unsigned int)frame_duration)
				wait_playback_time(decode_info, (a_pts - cur_pts) / 3 * 2);
			if (decode_info->run)
				audio_output_write(node->data, node->len, false, NULL);
			video_play_queue_node_del(1, node);
		}

		ak_sleep_ms(1);
	}
	printf("===========<<< audio frame thread finish >>>===========\n");
	audio_output_restart();
	ak_thread_exit();
	return NULL;
}

static void video_play_queue_realease(void)
{
	ak_thread_mutex_lock(&video_play_video_head_mutex);
	while (!queue_empty(&video_play_video_queue_head))
	{
		video_play_queue *node = (video_play_queue *)queue_delete_next(&video_play_video_queue_head);
		if (node != NULL)
		{
			video_play_queue_node_del(0, node);
		}
	}
	ak_thread_mutex_unlock(&video_play_video_head_mutex);

	ak_thread_mutex_lock(&video_play_audio_head_mutex);
	while (!queue_empty(&video_play_audio_queue_head))
	{
		video_play_queue *node = (video_play_queue *)queue_delete_next(&video_play_audio_queue_head);
		if (node != NULL)
		{
			video_play_queue_node_del(1, node);
		}
	}
	ak_thread_mutex_unlock(&video_play_audio_head_mutex);

	// video_raw_release_all();
}

/* The browsing session owns the codec. The playback lease covers the packet
 * and output threads and is returned exactly once after both have joined. */
static int video_play_decoder_get(const char *format, int *packet_limit)
{
	if (format && strcmp(format, "H264") == 0) {
		*packet_limit = MEDIA_H264_STREAM_BYTES;
		return media_thumb_playback_acquire(H264_ENC_TYPE);
	}
	if (format && strcmp(format, "MJPG") == 0) {
		*packet_limit = MEDIA_MJPEG_STREAM_BYTES;
		return media_thumb_playback_acquire(MJPEG_ENC_TYPE);
	}
	*packet_limit = 0;
	return -1;
}

static bool start_worker(video_play_info *worker, thread_func function)
{
	worker->run = true;
	if (ak_thread_create(&worker->thread_id, function, worker, ANYKA_THREAD_NORMAL_STACK_SIZE, -1) == 0)
		return true;
	worker->run = false;
	return false;
}

static void stop_worker(video_play_info *worker)
{
	if (worker->run) {
		worker->run = false;
		ak_thread_join(worker->thread_id);
	}
}

static bool playback_queues_empty(void)
{
	ak_thread_mutex_lock(&video_play_video_head_mutex);
	bool no_video = queue_empty(&video_play_video_queue_head);
	ak_thread_mutex_unlock(&video_play_video_head_mutex);
	ak_thread_mutex_lock(&video_play_audio_head_mutex);
	bool no_audio = queue_empty(&video_play_audio_queue_head);
	ak_thread_mutex_unlock(&video_play_audio_head_mutex);
	return no_video && no_audio;
}

static void *video_play_task(void *arg)
{
	(void)arg;
	avi_t *avi_handle = AVI_open_input_file(video_play_file_path, 1);
	video_play_info video_info = {.handle_id = -1};
	video_play_info frame_info = {.handle_id = -1};
	video_play_info audio_info = {.handle_id = -1};
	enum video_play_update failure = VIDEO_PLAY_INVALID_FILE;
	int packet_limit = 0;
	if (!avi_handle || !video_play_task_run)
		goto finish;
	video_info.handle_id = video_play_decoder_get(AVI_video_compressor(avi_handle), &packet_limit);
	if (packet_limit == 0)
		goto finish;
	failure = VIDEO_PLAY_UNAVAILABLE;
	if (video_info.handle_id < 0)
		goto finish;

	pthread_mutex_lock(&playback_state);
	video_play_video_frame_eof = false;
	video_play_video_frame_index = 0;
	video_play_audio_frame_index = 0;
	video_play_video_frame_total = AVI_video_frames(avi_handle);
	video_play_video_frame_duration = video_frame_duration_get(avi_handle);
	pthread_mutex_unlock(&playback_state);

	frame_info.handle_id = video_info.handle_id;
	if (!video_play_task_run || !start_worker(&frame_info, video_play_decode_frame_task) ||
	    !start_worker(&video_info, video_play_decode_video_task))
		goto finish;
	if (AVI_audio_channels(avi_handle) == 1 && AVI_audio_rate(avi_handle) == 16000 && AVI_audio_bits(avi_handle) == 16) {
		audio_output_restart();
		if (!audio_output_open(AUDIO_CHANNEL_MONO, AK_AUDIO_SAMPLE_RATE_16000, 60, 5) ||
		    !start_worker(&audio_info, video_play_audio_decode_task))
			goto finish;
	}
	failure = VIDEO_PLAY_NO_UPDATE;
	/*用于判断帧是否已经取完*/
	int video_get_frame_index = 0;

	int data_len = 0;
	int key = 0;

	if (video_play_task_run && !playback_decode_failed)
		video_play_state = PLAY_VIDEO_STATE_PLAY;

	while (video_play_task_run && !playback_decode_failed)
	{
		if (video_play_state == PLAY_VIDEO_STATE_PAUSE)
		{
			ak_sleep_ms(10);
			continue;
		}
		if (video_get_frame_index < video_play_video_frame_total)
		{
			long size = AVI_cur_frame_size(avi_handle);
			if (size < 0 || size > packet_limit) {
				failure = VIDEO_PLAY_INVALID_FILE;
				break;
			}
			if (size == 0) {
				/* AVI permits zero-length dropped video frames. */
				if (AVI_set_video_position(avi_handle, ++video_get_frame_index) != 0) {
					failure = VIDEO_PLAY_INVALID_FILE;
					break;
				}
			} else {
				video_play_queue *node;
				if (reserve_packet(0, (int)size, &node) == -ENOMEM) {
					failure = VIDEO_PLAY_UNAVAILABLE;
					break;
				}
				if (node) {
					if (AVI_read_frame(avi_handle, (char *)node->data, &key) != size) {
						video_play_queue_node_del(0, node);
						failure = VIDEO_PLAY_INVALID_FILE;
						break;
					}
					ak_thread_mutex_lock(&video_play_video_head_mutex);
					queue_insert((queue_s *)node, &video_play_video_queue_head);
					ak_thread_mutex_unlock(&video_play_video_head_mutex);
					video_get_frame_index++;
				}
			}
		}

		if (audio_info.run == true)
		{
			video_play_queue *node;
			if (reserve_packet(1, AVI_AUDIO_FRAME_SIZE, &node) == -ENOMEM) {
				failure = VIDEO_PLAY_UNAVAILABLE;
				break;
			}
			if (node != NULL)
			{
				if ((data_len = (int)AVI_read_audio(avi_handle, (char *)node->data, AVI_AUDIO_FRAME_SIZE)) > 0)
				{
					node->len = data_len;
					ak_thread_mutex_lock(&video_play_audio_head_mutex);
					queue_insert((queue_s *)node, &video_play_audio_queue_head);
					ak_thread_mutex_unlock(&video_play_audio_head_mutex);
				}
				else
				{
					video_play_queue_node_del(1, node);
				}
			}
		}

		if ((video_get_frame_index >= video_play_video_frame_total) && playback_queues_empty())
		{
			pthread_mutex_lock(&playback_state);
			video_play_video_frame_eof = true;
			video_play_state = PLAY_VIDEO_STATE_PAUSE;
			video_play_video_frame_index = 0;
			video_play_audio_frame_index = 0;
			pthread_mutex_unlock(&playback_state);
			video_get_frame_index = 0;

			AVI_set_video_position(avi_handle, 0);
			AVI_set_audio_position(avi_handle, 0);
			printf("video play eof \n\r");
		}

		ak_sleep_ms(1);
	}

finish:
	if (playback_decode_failed)
		failure = VIDEO_PLAY_UNAVAILABLE;
	if (!video_play_task_run)
		failure = VIDEO_PLAY_NO_UPDATE;
	video_play_task_run = false;
	/* A synchronous send can wait for an output frame to be returned. Keep
	 * the output worker running while the feeder finishes its last call. */
	stop_worker(&video_info);
	stop_worker(&frame_info);
	stop_worker(&audio_info);
	if (video_info.handle_id >= 0)
		media_thumb_playback_release(video_info.handle_id);
	if (avi_handle)
		AVI_close(avi_handle);
	video_play_queue_realease();
	pthread_mutex_lock(&playback_state);
	pending_update = failure;
	video_play_state = PLAY_VIDEO_STATE_IDLE;
	video_play_task_run = false;
	video_play_thread_run = false;
	pthread_mutex_unlock(&playback_state);
	ak_thread_exit();
	return NULL;
}

void video_play_init(void)
{
	queue_initialize(&video_play_video_queue_head);
	queue_initialize(&video_play_audio_queue_head);

	queue_initialize(&video_play_video_queue_free);
	queue_initialize(&video_play_audio_queue_free);

	memset(video_play_video_queue_buffer, 0, sizeof(video_play_queue) * VIDEO_PLAY_QUEUE_MAX);
	memset(video_play_audio_queue_buffer, 0, sizeof(video_play_queue) * VIDEO_PLAY_QUEUE_MAX);
	for (int i = 0; i < VIDEO_PLAY_QUEUE_MAX; i++)
	{
		queue_insert((queue_s *)&video_play_video_queue_buffer[i], &video_play_video_queue_free);
		queue_insert((queue_s *)&video_play_audio_queue_buffer[i], &video_play_audio_queue_free);
	}

	ak_thread_mutex_init(&video_play_video_head_mutex, NULL);
	ak_thread_mutex_init(&video_play_audio_head_mutex, NULL);

	ak_thread_mutex_init(&video_play_video_free_mutex, NULL);
	ak_thread_mutex_init(&video_play_audio_free_mutex, NULL);
}

bool video_play_open(const char *file)
{
	if (!file)
		return false;
	size_t len = strnlen(file, sizeof(video_play_file_path));
	if (!len || len == sizeof(video_play_file_path))
		return false;
	pthread_mutex_lock(&playback_control);
	if (video_play_task_run || !video_play_wait_thread_quit()) {
		pthread_mutex_unlock(&playback_control);
		return false;
	}
	if (thread_id)
		ak_thread_join(thread_id);
	thread_id = 0;
	memcpy(video_play_file_path, file, len + 1);
	pthread_mutex_lock(&playback_state);
	pending_update = VIDEO_PLAY_NO_UPDATE;
	playback_decode_failed = false;
	video_play_task_run = true;
	video_play_thread_run = true;
	pthread_mutex_unlock(&playback_state);
	bool started = ak_thread_create(&thread_id, video_play_task, NULL, ANYKA_THREAD_NORMAL_STACK_SIZE, -1) == 0;
	if (!started) {
		video_play_task_run = false;
		video_play_thread_run = false;
		thread_id = 0;
	}
	pthread_mutex_unlock(&playback_control);
	return started;
}

bool video_play_stop(void)
{
	pthread_mutex_lock(&playback_control);
	bool had_thread = thread_id != 0;
	if (had_thread) {
		video_play_task_run = false;
		ak_thread_join(thread_id);
		thread_id = 0;
	}
	pthread_mutex_lock(&playback_state);
	pending_update = VIDEO_PLAY_NO_UPDATE;
	video_play_state = PLAY_VIDEO_STATE_IDLE;
	pthread_mutex_unlock(&playback_state);
	pthread_mutex_unlock(&playback_control);
	return had_thread;
}

/* Consumed by the active LVGL playback timer; opening or stopping a session
 * clears notifications belonging to the previous file. */
enum video_play_update video_play_take_update(void)
{
	pthread_mutex_lock(&playback_state);
	enum video_play_update update = pending_update;
	if (update == VIDEO_PLAY_FIRST_FRAME && (video_play_state == PLAY_VIDEO_STATE_IDLE || playback_decode_failed))
		update = VIDEO_PLAY_NO_UPDATE;
	else
		pending_update = VIDEO_PLAY_NO_UPDATE;
	pthread_mutex_unlock(&playback_state);
	return update;
}

bool video_play_pause(void)
{
	pthread_mutex_lock(&playback_state);
	if (video_play_state == PLAY_VIDEO_STATE_IDLE)
	{
		pthread_mutex_unlock(&playback_state);
		return false;
	}

	if (video_play_state == PLAY_VIDEO_STATE_PAUSE)
	{
		video_play_video_frame_eof = false;
		video_play_clock_base = get_sys_ms() - (unsigned long long)(video_play_video_frame_index * video_play_video_frame_duration);
		video_play_state = PLAY_VIDEO_STATE_PLAY;
	}
	else if (video_play_state == PLAY_VIDEO_STATE_PLAY)
	{
		video_play_state = PLAY_VIDEO_STATE_PAUSE;
	}
	pthread_mutex_unlock(&playback_state);
	return true;
}

char video_play_get_status(void)
{
	unsigned char state = video_play_state;
	return state == PLAY_VIDEO_STATE_PLAY ? 1 : state == PLAY_VIDEO_STATE_PAUSE ? 2 : 0;
}

bool video_play_duration_get(int *cur, int *total)
{
	pthread_mutex_lock(&playback_state);
	if (video_play_state == PLAY_VIDEO_STATE_IDLE)
	{
		pthread_mutex_unlock(&playback_state);
		return false;
	}

	*total = (unsigned long long)(video_play_video_frame_total * video_play_video_frame_duration);
	if (video_play_video_frame_eof == true)
	{
		*cur = *total;
	}
	else
	{
		*cur = (unsigned long long)(video_play_video_frame_index * video_play_video_frame_duration);
	}
	pthread_mutex_unlock(&playback_state);
	return true;
}
