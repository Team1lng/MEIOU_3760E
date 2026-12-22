#include "video_decode.h"
#include "perf_trace.h"
#include "ak_mem.h"
#include "ak_thread.h"
#include "ak_vdec.h"
#include "ring_buffer.h"
#include "tuya_ipc_p2p.h"
#include <stdatomic.h>
#include <errno.h>
#include <stdio.h>
#include <string.h>
#include <time.h>
#ifdef LINK_LIST_ENABLE
#include "link_list.h"
#endif

enum {
	DECODE_QUEUE_BYTES = 2 * 1024 * 1024,
	DECODE_CHUNK_BYTES = 320 * 1024,
	DECODE_NO_PROGRESS_MS = 500,
	DECODE_DRAIN_MS = 500,
	DECODE_REOPEN_TIMEOUT_MS = 3000,
};

typedef enum {
	DECODER_IDLE, DECODER_STARTING, DECODER_RUNNING, DECODER_STOPPING, DECODER_DRAINING
} decoder_state;

/* The lifecycle mutex serializes SDK open/close and stream control. Queries
 * and network producers use the state mutex, which is released during teardown. */
static ak_mutex_t lifecycle_mutex = PTHREAD_MUTEX_INITIALIZER;
static ak_mutex_t state_mutex = PTHREAD_MUTEX_INITIALIZER;
static ak_mutex_t transfer_mutex = PTHREAD_MUTEX_INITIALIZER;
/* A control waits for any synchronous send before taking this mutex. Never
 * hold it across an SDK call that may need the output thread to release a frame. */
static ak_mutex_t publication_mutex = PTHREAD_MUTEX_INITIALIZER;
static decoder_state state = DECODER_IDLE;
static atomic_bool stop_requested;

void video_decode_request_stop(void)
{
	/* Called on the UI thread. Never wait for a transfer, display or SDK lock. */
	atomic_store_explicit(&stop_requested, true, memory_order_relaxed);
}

static bool decoder_stopping(void)
{
	return atomic_load_explicit(&stop_requested, memory_order_relaxed);
}

static unsigned int session_id;
static int decode_src_width, decode_src_height;
static char video_decode_type;
static ak_pthread_t input_thread, output_thread;
static unsigned int queue_generation;
static bool decode_switch;
static bool waiting_for_new_input;
static bool video_decode_data_null = true;
static int frame_skip_count;
static bool frame_skip_enable;
bool video_normal_falg;

struct {
	int handle_id;
	bool venc_stream_end;
} video_decode = {.handle_id = -1, .venc_stream_end = true};

#ifndef LINK_LIST_ENABLE
static ak_mutex_t queue_mutex = PTHREAD_MUTEX_INITIALIZER;
static ring_buffer video_decode_ring_buffer;
static unsigned char *input_chunk;
#else
static int consumer = -1;
struct video_vdec_stream {
	unsigned char *data;
	int len;
};

/* The queue owns a packet until the input thread takes it. An evicted or
 * cleared packet is freed by the queue. No SDK call borrows a list node. */
static int vdec_stream_buf_in(void *dst, void *src)
{
	*(struct video_vdec_stream *)dst = *(struct video_vdec_stream *)src;
	return AK_SUCCESS;
}

static int vdec_stream_buf_out(void **dst, void *src)
{
	struct video_vdec_stream *packet = src;
	*(struct video_vdec_stream *)*dst = *packet;
	packet->data = NULL;
	return AK_SUCCESS;
}

static int vdec_stream_buf_release(void *src)
{
	struct video_vdec_stream *packet = src;
	if (packet->data)
		ak_mem_free(packet->data);
	return AK_SUCCESS;
}

static list_operations vdec_fops = {
	.read = vdec_stream_buf_out, .wirte = vdec_stream_buf_in,
	.release = vdec_stream_buf_release, .data_struct_size = sizeof(struct video_vdec_stream)
};
#endif

extern void screen_force_refresh(void);
extern INT_T tuya_online_clinet_num_get(void);

static unsigned long long monotonic_ms(void)
{
	struct timespec t;
	clock_gettime(CLOCK_MONOTONIC, &t);
	return (unsigned long long)t.tv_sec * 1000 + t.tv_nsec / 1000000;
}

static bool lock_for_open(void)
{
	unsigned long long deadline = monotonic_ms() + DECODE_REOPEN_TIMEOUT_MS;
	for (;;) {
		int ret = pthread_mutex_trylock(&lifecycle_mutex);
		if (ret == 0)
			return true;
		ak_thread_mutex_lock(&state_mutex);
		bool opening_or_open = state == DECODER_STARTING || state == DECODER_RUNNING;
		ak_thread_mutex_unlock(&state_mutex);
		if (ret != EBUSY || opening_or_open || monotonic_ms() >= deadline)
			return false;
		ak_sleep_ms(10);
	}
}

/* A late close/pause targeting the old handle must not operate on a newer
 * session that completed startup while this caller waited for the mutex. */
static bool lock_current_session(bool include_starting)
{
	ak_thread_mutex_lock(&state_mutex);
	unsigned int requested = session_id;
	bool active = state == DECODER_RUNNING || (include_starting && state == DECODER_STARTING);
	ak_thread_mutex_unlock(&state_mutex);
	if (!active)
		return false;
	ak_thread_mutex_lock(&lifecycle_mutex);
	ak_thread_mutex_lock(&state_mutex);
	active = state == DECODER_RUNNING && session_id == requested;
	ak_thread_mutex_unlock(&state_mutex);
	if (!active)
		ak_thread_mutex_unlock(&lifecycle_mutex);
	return active;
}

static bool input_queue_open(void)
{
#ifdef LINK_LIST_ENABLE
	list_init();
	if (list_create(NET_VDEC_LIST, vdec_fops, false) != AK_SUCCESS)
		return false;
	consumer = list_consumer_register(NET_VDEC_LIST);
	if (consumer < 0)
		list_dsetroy(NET_VDEC_LIST);
	return consumer >= 0;
#else
	return ring_buffer_init(&video_decode_ring_buffer, DECODE_QUEUE_BYTES, &queue_mutex);
#endif
}

static void input_queue_close(void)
{
#ifdef LINK_LIST_ENABLE
	if (consumer >= 0) {
		list_dsetroy(NET_VDEC_LIST);
		consumer = -1;
	}
#else
	ring_buffer_release(&video_decode_ring_buffer);
#endif
}

static bool input_queue_reset(void)
{
#ifdef LINK_LIST_ENABLE
	++queue_generation;
	input_queue_close();
	return input_queue_open();
#else
	return ring_buffer_reset(&video_decode_ring_buffer, &queue_generation);
#endif
}

/* The caller holds lifecycle_mutex and transfer_mutex. Once this returns,
 * even a writer that had already entered TDE has finished and been cleared. */
static bool reset_stream(bool pause_for_switch)
{
	ak_thread_mutex_lock(&publication_mutex);
	ak_thread_mutex_lock(&state_mutex);
	bool reset = input_queue_reset();
	if (pause_for_switch)
		decode_switch = true;
	waiting_for_new_input = true;
	video_normal_falg = false;
	video_decode_data_null = true;
	frame_skip_count = 5;
	frame_skip_enable = true;
	ak_thread_mutex_unlock(&state_mutex);
	video_raw_clear();
	ak_thread_mutex_unlock(&publication_mutex);
	return reset;
}

bool get_video_decode_state(void)
{
	ak_thread_mutex_lock(&state_mutex);
	bool running = state == DECODER_RUNNING;
	ak_thread_mutex_unlock(&state_mutex);
	return running;
}

bool video_decode_wait_thread_status(void)
{
	ak_thread_mutex_lock(&state_mutex);
	bool busy = state != DECODER_IDLE;
	ak_thread_mutex_unlock(&state_mutex);
	return busy;
}

bool video_decode_wait_thread_quit(void)
{
	for (int i = 0; i < DECODE_REOPEN_TIMEOUT_MS / 10; i++) {
		if (!video_decode_wait_thread_status())
			return true;
		ak_sleep_ms(10);
	}
	return !video_decode_wait_thread_status();
}

bool video_decode_resolution_contrast(int width, int height)
{
	ak_thread_mutex_lock(&state_mutex);
	bool match = decode_src_width == width && decode_src_height == height;
	ak_thread_mutex_unlock(&state_mutex);
	return match;
}

bool video_decode_data_status(void)
{
	ak_thread_mutex_lock(&state_mutex);
	bool no_data = video_decode_data_null;
	ak_thread_mutex_unlock(&state_mutex);
	return no_data;
}

bool get_video_data_display_state(void)
{
	if (tuya_online_clinet_num_get() > 0)
		return false;
	ak_thread_mutex_lock(&state_mutex);
	bool displaying = video_normal_falg;
	ak_thread_mutex_unlock(&state_mutex);
	return displaying;
}

void frame_skip_count_set(int count)
{
	ak_thread_mutex_lock(&state_mutex);
	frame_skip_count = count > 0 ? count : 0;
	frame_skip_enable = frame_skip_count > 0;
	ak_thread_mutex_unlock(&state_mutex);
}

bool frame_skip_enable_status(void)
{
	ak_thread_mutex_lock(&state_mutex);
	bool skipping = frame_skip_enable;
	ak_thread_mutex_unlock(&state_mutex);
	return skipping;
}

bool video_decode_push(char type, unsigned char *data, int len)
{
	if (!data || len <= 0 || decoder_stopping())
		return false;
	ak_thread_mutex_lock(&state_mutex);
	bool accepted = false;
	if (state == DECODER_RUNNING && !decoder_stopping() && type == video_decode_type) {
#ifdef LINK_LIST_ENABLE
		struct video_vdec_stream packet = {.len = len};
		if (consumer >= 0 && (packet.data = ak_mem_alloc(MODULE_ID_VDEC, len)) != NULL) {
			memcpy(packet.data, data, len);
			accepted = list_node_in(NET_VDEC_LIST, &packet) == AK_SUCCESS;
			if (!accepted)
				ak_mem_free(packet.data);
		}
#else
		accepted = ring_buffer_write(&video_decode_ring_buffer, (char *)data, len);
#endif
	}
	ak_thread_mutex_unlock(&state_mutex);
	return accepted;
}

#ifdef LINK_LIST_ENABLE
void video_vdec_push(unsigned char *data, int len)
{
	video_decode_push(0, data, len);
}
#endif

static void video_data_stream_send(unsigned char *data, int len, unsigned int generation)
{
	unsigned long long last_progress = monotonic_ms();
	while (len > 0) {
		int consumed = 0;
		ak_thread_mutex_lock(&transfer_mutex);
		ak_thread_mutex_lock(&state_mutex);
		bool active = !decoder_stopping() && state == DECODER_RUNNING && queue_generation == generation;
		bool paused = decode_switch;
		bool first_new_input = waiting_for_new_input;
		ak_thread_mutex_unlock(&state_mutex);
		if (!active || paused) {
			ak_thread_mutex_unlock(&transfer_mutex);
			if (!active)
				return;
			/* A read can wake after pause/reset and already contain bytes for
			 * the new generation. Keep those bytes until the previous EOS drains. */
			ak_sleep_ms(10);
			last_progress = monotonic_ms();
			continue;
		}
		int ret = ak_vdec_send_stream(video_decode.handle_id, data, len, NONBLOCK, &consumed);
		if (first_new_input && ret == 0 && consumed > 0 && consumed <= len) {
			ak_thread_mutex_lock(&state_mutex);
			if (state == DECODER_RUNNING && generation == queue_generation)
				waiting_for_new_input = false;
			ak_thread_mutex_unlock(&state_mutex);
		}
		ak_thread_mutex_unlock(&transfer_mutex);
		if (ret != 0 || consumed < 0 || consumed > len)
			return;
		if (!consumed) {
			if (monotonic_ms() - last_progress >= DECODE_NO_PROGRESS_MS)
				return;
			ak_sleep_ms(10);
			continue;
		}
		data += consumed;
		len -= consumed;
		last_progress = monotonic_ms();
	}
}

static void *video_decode_input_task(void *unused)
{
	(void)unused;
	for (;;) {
		ak_thread_mutex_lock(&state_mutex);
		bool running = state == DECODER_RUNNING && !decoder_stopping();
		bool paused = decode_switch;
		unsigned int generation = queue_generation;
#ifdef LINK_LIST_ENABLE
		struct video_vdec_stream packet = {0};
		void *dst = &packet;
		if (running && !paused && consumer >= 0)
			list_node_out(NET_VDEC_LIST, consumer, &dst);
#endif
		ak_thread_mutex_unlock(&state_mutex);
		if (!running)
			break;
		if (paused) {
			ak_sleep_ms(10);
			continue;
		}
#ifdef LINK_LIST_ENABLE
		if (packet.data) {
			video_data_stream_send(packet.data, packet.len, generation);
			ak_mem_free(packet.data);
		} else {
			ak_sleep_ms(10);
		}
#else
		int len = ring_buffer_read_generation(&video_decode_ring_buffer, (char *)input_chunk,
				DECODE_CHUNK_BYTES, &queue_generation, &generation);
		if (len > 0)
			video_data_stream_send(input_chunk, len, generation);
#endif
	}
	ak_thread_exit();
	return NULL;
}

static void *video_decode_output_task(void *unused)
{
	(void)unused;
	unsigned long long last_display = monotonic_ms();
	unsigned long long drain_start = 0;
	unsigned int misses = 0;

	/* FPS monitoring */
	unsigned long long fps_check_time = monotonic_ms();
	unsigned int frame_count = 0;
	unsigned int skip_count = 0;

	for (;;) {
		ak_thread_mutex_lock(&state_mutex);
		bool draining = state == DECODER_DRAINING;
		bool ended = video_decode.venc_stream_end;
		bool switching = decode_switch;
		bool can_publish = state == DECODER_RUNNING && !switching && !waiting_for_new_input;
		unsigned int generation = queue_generation;
		ak_thread_mutex_unlock(&state_mutex);
		unsigned long long now = monotonic_ms();
		if (draining && !drain_start)
			drain_start = now;
		if (draining && now - drain_start >= DECODE_DRAIN_MS)
			break;

		struct ak_vdec_frame frame = {0};
		if (ak_vdec_get_frame(video_decode.handle_id, &frame) == 0) {
			misses = 0;
			/* A send already inside the SDK may still need its frame back. */
			if (decoder_stopping()) {
				ak_vdec_release_frame(video_decode.handle_id, &frame);
				continue;
			}
			bool valid = video_raw_frame_valid(&frame);
			ak_thread_mutex_lock(&publication_mutex);
			ak_thread_mutex_lock(&state_mutex);
			bool current_frame = can_publish && !decoder_stopping() && state == DECODER_RUNNING && !decode_switch &&
					!waiting_for_new_input && generation == queue_generation;
			if (current_frame) {
				video_decode_data_null = !valid;
				if (!valid)
					video_normal_falg = false;
			}
			bool display = current_frame && valid && !frame_skip_count && now - last_display > 45;
			if (current_frame && valid && frame_skip_count > 0) {
				frame_skip_count--;
				frame_skip_enable = frame_skip_count > 0;
			}
			ak_thread_mutex_unlock(&state_mutex);
			if (current_frame && !valid)
				video_raw_clear();
			bool copied = display && video_raw_push_frame(&frame);
			if (display) {
				frame_count++;
				ak_thread_mutex_lock(&state_mutex);
				video_normal_falg = copied;
				video_decode_data_null = !copied;
				ak_thread_mutex_unlock(&state_mutex);
				if (copied) {
					last_display = now;
					screen_force_refresh();
				}
			}

			/* Print FPS every 1 second */
			if (now - fps_check_time >= 1000) {
				// printf("[VIDEO_DECODE_FPS] frames_displayed: %u, frames_skipped: %u, actual_fps: %.1f\n",
				// 	frame_count, skip_count, (float)frame_count);
				frame_count = 0;
				skip_count = 0;
				fps_check_time = now;
			}
			ak_thread_mutex_unlock(&publication_mutex);
			ak_vdec_release_frame(video_decode.handle_id, &frame);
		} else {
			if (misses < 100)
				misses++;
			if (!decoder_stopping() && misses >= 50) {
				ak_thread_mutex_lock(&state_mutex);
				video_normal_falg = false;
				if (misses >= 100)
					video_decode_data_null = true;
				ak_thread_mutex_unlock(&state_mutex);
			}
			int finished = 0;
			if (ended && (draining || switching) &&
					ak_vdec_get_decode_finish(video_decode.handle_id, &finished) == 0 && finished) {
				if (draining)
					break;
				ak_thread_mutex_lock(&state_mutex);
				bool current = state == DECODER_RUNNING && decode_switch && generation == queue_generation;
				if (current) {
					decode_switch = false;
					video_decode.venc_stream_end = false;
				}
				ak_thread_mutex_unlock(&state_mutex);
			}
			ak_sleep_ms(decoder_stopping() && !draining ? 4 : 1);
		}
	}
	ak_thread_exit();
	return NULL;
}

/* The input worker has joined and STOPPING excludes all new producers.
 * Reclaim the 2 MiB queue and 320 KiB scratch before the SDK drains. */
static void release_decoder_input(void)
{
	input_queue_close();
#ifndef LINK_LIST_ENABLE
	if (input_chunk) {
		ak_mem_free(input_chunk);
		input_chunk = NULL;
	}
#endif
}

static bool decoder_release(void)
{
	/* No worker or producer can hold a queue pointer or a frame here. */
	bool closed = true;
	if (video_decode.handle_id >= 0) {
		closed = ak_vdec_close(video_decode.handle_id) == 0;
		video_decode.handle_id = -1;
	}
	ak_thread_mutex_lock(&state_mutex);
	state = DECODER_IDLE;
	video_decode.venc_stream_end = true;
	video_decode_data_null = true;
	video_normal_falg = false;
	frame_skip_count = 0;
	frame_skip_enable = false;
	decode_switch = false;
	waiting_for_new_input = false;
	ak_thread_mutex_unlock(&state_mutex);
	return closed;
}

bool video_decode_open(char type, int width, int height)
{
	if (monitor_shutdown_busy())
		return false;
	if (width <= 0 || height <= 0 ||
			(tuya_ipc_get_client_online_num() > 0 && tuya_event_state_get() == TRANS_LIVE_VIDEO_START))
		return false;
	if (!lock_for_open())
		return false;
	ak_thread_mutex_lock(&state_mutex);
	if (state != DECODER_IDLE) {
		ak_thread_mutex_unlock(&state_mutex);
		ak_thread_mutex_unlock(&lifecycle_mutex);
		return false;
	}
	atomic_store_explicit(&stop_requested, false, memory_order_relaxed);
	state = DECODER_STARTING;
	++session_id;
	ak_thread_mutex_unlock(&state_mutex);
	/* A new handle (including a failed startup) cannot inherit a capture
	 * left by an earlier playback session. No decoder worker exists yet. */
	video_raw_clear();

	struct ak_vdec_param param = {0};
	param.vdec_type = type == 1 ? MJPEG_ENC_TYPE : type == 2 ? HEVC_ENC_TYPE : H264_ENC_TYPE;
	param.output_type = AK_YUV420SP;
	param.sc_width = width;
	param.sc_height = height;
	param.stream_buf_size = 3 * 1024 * 600 / 2;
	param.frame_buf_num = 4;

	int handle = -1;
	/* Place the persistent display surface before transient codec allocations. */
	const char *step = "allocate display buffer";
	if (!video_raw_acquire())
		goto fail;
	video_raw_release();
	step = "open codec";
	if (ak_vdec_open(&param, &handle) != 0 || handle < 0)
		goto fail;
	video_decode.handle_id = handle;
	step = "clear codec";
	if (ak_vdec_clear_buff(handle) != 0)
		goto fail;
	step = "allocate input queue";
	if (!input_queue_open())
		goto fail;
#ifndef LINK_LIST_ENABLE
	step = "allocate input buffer";
	input_chunk = ak_mem_alloc(MODULE_ID_VDEC, DECODE_CHUNK_BYTES);
	if (!input_chunk)
		goto fail;
#endif
	/* Workers acquire state_mutex before using the handle or queue. Publish
	 * RUNNING only after both creates succeed, including an immediate close. */
	ak_thread_mutex_lock(&state_mutex);
	step = "start input thread";
	if (ak_thread_create(&input_thread, video_decode_input_task, NULL,
			ANYKA_THREAD_NORMAL_STACK_SIZE, -1) != 0) {
		ak_thread_mutex_unlock(&state_mutex);
		goto fail;
	}
	step = "start output thread";
	if (ak_thread_create(&output_thread, video_decode_output_task, NULL,
			ANYKA_THREAD_NORMAL_STACK_SIZE, -1) != 0) {
		state = DECODER_STOPPING;
		ak_thread_mutex_unlock(&state_mutex);
		ak_thread_join(input_thread);
		goto fail;
	}
	decode_src_width = width;
	decode_src_height = height;
	video_decode_type = type;
	queue_generation = 0;
	video_decode.venc_stream_end = false;
	state = DECODER_RUNNING;
	ak_thread_mutex_unlock(&state_mutex);
	ak_thread_mutex_unlock(&lifecycle_mutex);
	return true;

fail:
	fprintf(stderr, "Video decoder %dx%d codec %d failed to %s\n", width, height, type, step);
	release_decoder_input();
	decoder_release();
	ak_thread_mutex_unlock(&lifecycle_mutex);
	return false;
}

void video_decode_init(void)
{
	/* Statically initialized mutexes also permit retries before opening a codec. */
}

bool video_decode_queue_reset(void)
{
	if (!lock_current_session(false))
		return false;
	ak_thread_mutex_lock(&transfer_mutex);
	bool reset = reset_stream(false);
	ak_thread_mutex_unlock(&transfer_mutex);
	ak_thread_mutex_unlock(&lifecycle_mutex);
	return reset;
}

bool video_decode_queue_clear(void)
{
	if (!lock_current_session(false))
		return false;
	ak_thread_mutex_lock(&transfer_mutex);
	bool cleared = reset_stream(false);
	if (cleared)
		cleared = ak_vdec_clear_buff(video_decode.handle_id) == 0;
	ak_thread_mutex_unlock(&transfer_mutex);
	ak_thread_mutex_unlock(&lifecycle_mutex);
	return cleared;
}

bool video_decode_pause(bool keep)
{
	if (!lock_current_session(false))
		return false;
	ak_thread_mutex_lock(&transfer_mutex);
	bool reset = !keep || reset_stream(true);
	ak_thread_mutex_lock(&state_mutex);
	bool need_end = keep && !video_decode.venc_stream_end;
	if (!keep) {
		decode_switch = false;
		video_decode.venc_stream_end = false;
	}
	ak_thread_mutex_unlock(&state_mutex);
	bool ok = !need_end || ak_vdec_end_stream(video_decode.handle_id) == 0;
	if (need_end) {
		ak_thread_mutex_lock(&state_mutex);
		video_decode.venc_stream_end = ok;
		if (!ok)
			decode_switch = false;
		ak_thread_mutex_unlock(&state_mutex);
	}
	ak_thread_mutex_unlock(&transfer_mutex);
	ak_thread_mutex_unlock(&lifecycle_mutex);
	return reset && ok;
}

bool video_decode_close(void)
{
	unsigned long long start = monotonic_ms();
	if (!lock_current_session(true))
		return false;
	video_decode_request_stop();
#ifndef LINK_LIST_ENABLE
	ring_buffer_wake(&video_decode_ring_buffer);
#endif
	unsigned long long locked = monotonic_ms();
	ak_thread_mutex_lock(&publication_mutex);
	ak_thread_mutex_lock(&state_mutex);
	state = DECODER_STOPPING;
	video_normal_falg = false;
	video_decode_data_null = true;
	bool need_end = !video_decode.venc_stream_end;
	ak_thread_mutex_unlock(&state_mutex);
	video_raw_clear();
	ak_thread_mutex_unlock(&publication_mutex);
	unsigned long long cleared = monotonic_ms();
	/* A send already inside the SDK can depend on the output thread releasing
	 * frames. Keep pulling them until the last send and end_stream return. */
	ak_thread_join(input_thread);
	unsigned long long joined = monotonic_ms();
	release_decoder_input();
	unsigned long long freed = monotonic_ms();
	bool ended = !need_end || ak_vdec_end_stream(video_decode.handle_id) == 0;
	unsigned long long eos = monotonic_ms();
	ak_thread_mutex_lock(&state_mutex);
	video_decode.venc_stream_end = ended;
	state = DECODER_DRAINING;
	ak_thread_mutex_unlock(&state_mutex);
	ak_thread_join(output_thread);
	unsigned long long drained = monotonic_ms();
	bool closed = decoder_release();
	ak_thread_mutex_unlock(&lifecycle_mutex);
	unsigned long long done = monotonic_ms();
	if (PERF_TRACE_VERBOSE || done - start >= 100 || !closed || !ended)
		printf("[PERF] vdec_close: lock=%llu clear=%llu input=%llu free=%llu eos=%llu drain=%llu release=%llu ms ended=%d closed=%d\n",
		       locked - start, cleared - locked, joined - cleared, freed - joined,
		       eos - freed, drained - eos, done - drained, ended, closed);
	return closed;
}
