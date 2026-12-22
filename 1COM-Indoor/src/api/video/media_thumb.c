#include "video_decode.h"
#include "ak_thread.h"
#include "ak_mem.h"
#include "ak_vdec.h"
#include "avilib.h"
#include <errno.h>
#include <fcntl.h>
#include <stdio.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>
#include <time.h>
#include <unistd.h>

extern bool system_bg_draw_frame(const struct ak_vdec_frame *frame, int x, int y, int w, int h);

#define THUMB_SEND_IDLE_MS 500
#define THUMB_FRAME_WAIT_MS 1000
#define THUMB_WORK_MS (THUMB_FRAME_WAIT_MS + THUMB_SEND_IDLE_MS)
#define THUMB_READ_BYTES (32 * 1024)

static int media_mjpeg_handle_id = -1;
static int media_h264_handle_id = -1;
static int media_playback_handle_id = -1;
static bool jpeg_handle_invalid;
static bool h264_handle_invalid;
static int media_thumb_width = 0;
static int media_thumb_height = 0;

static bool madia_thumb_task_run = false;
static bool media_thumb_thread = false;

static bool media_decode_device_ready = false;

static ak_mutex_t media_thumb_mutex = PTHREAD_MUTEX_INITIALIZER;

static bool thumb_decode_drain(int handle)
{
	if (handle < 0)
	{
		return false;
	}

	struct ak_vdec_frame frame = {0};
	int frames = 0;
	while (ak_vdec_get_frame(handle, &frame) == 0)
	{
		if (ak_vdec_release_frame(handle, &frame) != 0)
			return false;
		/* A corrupt producer must not keep this drain loop running forever. */
		if (++frames >= 500)
		{
			return false;
		}
	}
	if (ak_vdec_end_stream(handle) != 0)
	{
		return false;
	}
	for (int elapsed = 0; elapsed < 500; elapsed++)
	{
		int status = 0;
		if (ak_vdec_get_frame(handle, &frame) == 0 &&
			ak_vdec_release_frame(handle, &frame) != 0)
			return false;
		if (ak_vdec_get_decode_finish(handle, &status) != 0)
		{
			return false;
		}
		if (status)
		{
			return ak_vdec_clear_buff(handle) == 0;
		}
		ak_sleep_ms(1);
	}
	fprintf(stderr, "Thumbnail decoder drain timed out, handle=%d\n", handle);
	return false;
}

static void thumb_invalidate_locked(int handle)
{
	if (handle == media_mjpeg_handle_id)
		jpeg_handle_invalid = true;
	if (handle == media_h264_handle_id)
		h264_handle_invalid = true;
}

static bool thumb_prepare_locked(int handle)
{
	if (thumb_decode_drain(handle))
		return true;
	thumb_invalidate_locked(handle);
	return false;
}

bool media_thumb_decode_clear(int handle)
{
	if (handle < 0)
		return false;
	ak_thread_mutex_lock(&media_thumb_mutex);
	bool cleared = handle != media_playback_handle_id && thumb_prepare_locked(handle);
	ak_thread_mutex_unlock(&media_thumb_mutex);
	return cleared;
}

bool media_thumb_decode_refresh(int handle)
{
	return media_thumb_decode_clear(handle);
}

static void media_thumb_decode_close(int handle)
{
	if (handle >= 0)
	{
		thumb_decode_drain(handle);
		ak_vdec_close(handle);
	}
}

/* Caller holds media_thumb_mutex. A browsing session only allocates codecs
 * it actually uses; already-open handles stay valid for playback callers. */
static int media_thumb_decoder_get_locked(enum encode_output_type type)
{
	if (monitor_shutdown_busy())
		return -1;
	if (!madia_thumb_task_run || !media_decode_device_ready)
	{
		return -1;
	}
	int *handle = type == MJPEG_ENC_TYPE ? &media_mjpeg_handle_id : &media_h264_handle_id;
	bool invalid = type == MJPEG_ENC_TYPE ? jpeg_handle_invalid : h264_handle_invalid;
	if (*handle >= 0)
		return invalid || *handle == media_playback_handle_id ? -1 : *handle;
	/* Reserve the shared display surface before playback allocates its frames. */
	if (!video_raw_acquire())
	{
		fprintf(stderr, "Unable to allocate thumbnail display buffer\n");
		return -1;
	}
	video_raw_release();
	struct ak_vdec_param param = {0};
	param.vdec_type = type;
	param.output_type = AK_YUV420SP;
	param.sc_width = media_thumb_width;
	param.sc_height = media_thumb_height;
	param.frame_buf_num = type == MJPEG_ENC_TYPE ? 2 : 3;
	/* The shipping JPEG decoder checks each new input against this buffer. */
	param.stream_buf_size = type == MJPEG_ENC_TYPE ? MEDIA_MJPEG_STREAM_BYTES : MEDIA_H264_STREAM_BYTES;
	int opened = -1;
	if (ak_vdec_open(&param, &opened) != 0 || opened < 0)
	{
		fprintf(stderr, "Unable to open thumbnail decoder, codec=%d\n", type);
		return -1;
	}
	*handle = opened;
	return *handle;
}

static void *media_thumb_open_task(void *arg)
{
	(void)arg;
	ak_thread_mutex_lock(&media_thumb_mutex);
	media_decode_device_ready = madia_thumb_task_run;
	ak_thread_mutex_unlock(&media_thumb_mutex);
	for (;;)
	{
		ak_thread_mutex_lock(&media_thumb_mutex);
		if (!madia_thumb_task_run && media_playback_handle_id < 0)
		{
			media_decode_device_ready = false;
			int jpeg_handle = media_mjpeg_handle_id;
			int h264_handle = media_h264_handle_id;
			media_mjpeg_handle_id = -1;
			media_h264_handle_id = -1;
			jpeg_handle_invalid = h264_handle_invalid = false;
			ak_thread_mutex_unlock(&media_thumb_mutex);
			/* Keep state queries and their timeouts responsive while SDK teardown
			 * runs. A new session still waits for media_thumb_thread to clear. */
			media_thumb_decode_close(jpeg_handle);
			media_thumb_decode_close(h264_handle);
			ak_thread_mutex_lock(&media_thumb_mutex);
			media_thumb_thread = false;
			ak_thread_mutex_unlock(&media_thumb_mutex);
			break;
		}
		ak_thread_mutex_unlock(&media_thumb_mutex);
		ak_sleep_ms(10);
	}
	ak_thread_exit();
	return NULL;
}

bool media_thumb_wait_thread_quit(void)
{
	int timeout = 300;
	while (timeout--)
	{
		ak_thread_mutex_lock(&media_thumb_mutex);
		bool running = media_thumb_thread;
		ak_thread_mutex_unlock(&media_thumb_mutex);
		if (!running)
		{
			return true;
		}
		usleep(10 * 1000);
	}
	return false;
}

static bool video_thumb_wait_ready(void);

bool media_thumb_device_open(int width, int height)
{
	if (monitor_shutdown_busy())
		return false;
	ak_thread_mutex_lock(&media_thumb_mutex);
	bool running = madia_thumb_task_run;
	ak_thread_mutex_unlock(&media_thumb_mutex);
	if (running || width <= 0 || height <= 0 || !media_thumb_wait_thread_quit())
	{
		return false;
	}
	ak_thread_mutex_lock(&media_thumb_mutex);
	if (madia_thumb_task_run || media_thumb_thread)
	{
		ak_thread_mutex_unlock(&media_thumb_mutex);
		return false;
	}
	media_thumb_width = width;
	media_thumb_height = height;
	media_decode_device_ready = false;
	madia_thumb_task_run = true;
	/* Publish before creating the thread so a quick close/reopen waits for it. */
	media_thumb_thread = true;
	ak_pthread_t thread_id;
	int ret = ak_thread_create(&thread_id, media_thumb_open_task, NULL, ANYKA_THREAD_NORMAL_STACK_SIZE, -1);
	if (ret != 0)
	{
		madia_thumb_task_run = false;
		media_thumb_thread = false;
		ak_thread_mutex_unlock(&media_thumb_mutex);
		return false;
	}
	ak_thread_detach(thread_id);
	ak_thread_mutex_unlock(&media_thumb_mutex);
	return true;
}

static int media_thumb_decoder_get(enum encode_output_type type)
{
	if (!video_thumb_wait_ready())
	{
		return -1;
	}
	ak_thread_mutex_lock(&media_thumb_mutex);
	int handle = media_thumb_decoder_get_locked(type);
	ak_thread_mutex_unlock(&media_thumb_mutex);
	return handle;
}

int media_h264_decode_handle_id_get(void)
{
	return media_thumb_decoder_get(H264_ENC_TYPE);
}

int media_mjpeg_decode_handle_id_get(void)
{
	return media_thumb_decoder_get(MJPEG_ENC_TYPE);
}

int media_thumb_playback_acquire(enum encode_output_type type)
{
	if ((type != H264_ENC_TYPE && type != MJPEG_ENC_TYPE) || !video_thumb_wait_ready())
		return -1;

	ak_thread_mutex_lock(&media_thumb_mutex);
	int handle = -1;
	if (media_playback_handle_id < 0)
	{
		handle = media_thumb_decoder_get_locked(type);
		if (handle >= 0)
		{
			if (thumb_prepare_locked(handle))
				media_playback_handle_id = handle;
			else
				handle = -1;
		}
	}
	ak_thread_mutex_unlock(&media_thumb_mutex);
	return handle;
}

void media_thumb_playback_invalidate(int handle)
{
	ak_thread_mutex_lock(&media_thumb_mutex);
	if (handle >= 0 && handle == media_playback_handle_id)
		thumb_invalidate_locked(handle);
	ak_thread_mutex_unlock(&media_thumb_mutex);
}

void media_thumb_playback_release(int handle)
{
	ak_thread_mutex_lock(&media_thumb_mutex);
	if (handle >= 0 && handle == media_playback_handle_id)
	{
		bool invalid = handle == media_mjpeg_handle_id ? jpeg_handle_invalid : h264_handle_invalid;
		if (!invalid && madia_thumb_task_run)
			thumb_prepare_locked(handle);
		media_playback_handle_id = -1;
	}
	ak_thread_mutex_unlock(&media_thumb_mutex);
}

bool media_thumb_device_close(void)
{
	ak_thread_mutex_lock(&media_thumb_mutex);
	if (!madia_thumb_task_run)
	{
		ak_thread_mutex_unlock(&media_thumb_mutex);
		return false;
	}
	madia_thumb_task_run = false;
	media_decode_device_ready = false;
	ak_thread_mutex_unlock(&media_thumb_mutex);
	return true;
}

static unsigned long long thumb_clock_ms(void)
{
	struct timespec now;
	if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
		return 0;
	return (unsigned long long)now.tv_sec * 1000 + now.tv_nsec / 1000000;
}

static bool thumb_work_remaining(unsigned long long deadline)
{
	unsigned long long now = thumb_clock_ms();
	return now != 0 && now < deadline;
}

static bool thumb_read_full(int fd, off_t start, unsigned char *data, size_t size,
		unsigned long long deadline)
{
	size_t read_bytes = 0;
	while (read_bytes < size && thumb_work_remaining(deadline))
	{
		size_t chunk = size - read_bytes;
		if (chunk > THUMB_READ_BYTES)
			chunk = THUMB_READ_BYTES;
		ssize_t received = pread(fd, data + read_bytes, chunk, start + read_bytes);
		if (received < 0 && errno == EINTR)
			continue;
		if (received <= 0)
			return false;
		read_bytes += received;
	}
	return read_bytes == size;
}

static bool thumb_stream_send_checked(int handle, const unsigned char *data, int len,
		bool complete_packet, unsigned long long deadline)
{
	if (handle < 0 || data == NULL || len <= 0)
		return false;

	int idle_ms = 0;
	while (len > 0 && thumb_work_remaining(deadline))
	{
		int consumed = 0;
		if (ak_vdec_send_stream(handle, data, len, NONBLOCK, &consumed) != 0 ||
			consumed < 0 || consumed > len)
			return false;

		if (consumed == 0)
		{
			if (++idle_ms >= THUMB_SEND_IDLE_MS)
				return false;
			ak_sleep_ms(1);
			continue;
		}
		if (complete_packet)
			return consumed == len;
		data += consumed;
		len -= consumed;
		idle_ms = 0;
	}
	return len == 0;
}

/* Preserve the existing playback feeder contract. */
void thumb_stream_send(int handle, unsigned char *data, int len)
{
	(void)thumb_stream_send_checked(handle, data, len, false, thumb_clock_ms() + THUMB_WORK_MS);
}

static bool thumb_draw_frame(int handle, struct ak_vdec_frame *frame, int x, int y, int w, int h)
{
	bool shown = system_bg_draw_frame(frame, x, y, w, h);
	if (ak_vdec_release_frame(handle, frame) != 0)
	{
		thumb_invalidate_locked(handle);
		return false;
	}
	return shown;
}

static bool thumb_wait_draw(int handle, int x, int y, int w, int h, unsigned long long deadline)
{
	struct ak_vdec_frame frame = {0};
	for (int elapsed = 0; elapsed < THUMB_FRAME_WAIT_MS && thumb_work_remaining(deadline); elapsed++)
	{
		if (ak_vdec_get_frame(handle, &frame) == 0)
			return thumb_draw_frame(handle, &frame, x, y, w, h);
		ak_sleep_ms(1);
	}
	return false;
}

static bool jpeg_thumb_load(int x, int y, int w, int h, const char *path, unsigned long long deadline)
{
	int fd = open(path, O_RDONLY | O_CLOEXEC | O_NONBLOCK);
	if (fd < 0)
		return false;

	struct stat info;
	unsigned char *buffer = NULL;
	bool read_frame = false;
	if (fstat(fd, &info) == 0 && S_ISREG(info.st_mode) && info.st_size > 0 &&
		info.st_size <= MEDIA_MJPEG_STREAM_BYTES)
	{
		buffer = ak_mem_alloc(MODULE_ID_VDEC, info.st_size);
		read_frame = buffer != NULL && thumb_read_full(fd, 0, buffer, info.st_size, deadline);
	}
	close(fd);

	bool submitted = false;
	int handle = -1;
	if (read_frame && thumb_work_remaining(deadline))
	{
		handle = media_thumb_decoder_get_locked(MJPEG_ENC_TYPE);
		submitted = handle >= 0 && thumb_prepare_locked(handle) &&
			thumb_stream_send_checked(handle, buffer, info.st_size, true, deadline);
	}
	if (buffer != NULL)
		ak_mem_free(buffer);
	return submitted && thumb_wait_draw(handle, x, y, w, h, deadline);
}

static bool video_thumb_wait_ready(void)
{
	int timeout = 1000;
	while (timeout--)
	{
		ak_thread_mutex_lock(&media_thumb_mutex);
		bool ready = media_decode_device_ready;
		bool running = madia_thumb_task_run;
		ak_thread_mutex_unlock(&media_thumb_mutex);
		if (!running) return false;
		if (ready) return true;
		ak_sleep_ms(1);
	}
	return false;
}

/* Recorded H264 uses Annex B. Prime the decoder with SPS/PPS, then wait for
 * the first IDR before presenting an output. Both start code sizes occur. */
enum { H264_PARAMETERS = 1, H264_IDR = 2 };

static unsigned int h264_packet_roles(const unsigned char *buffer, size_t length)
{
	unsigned int roles = 0;
	for (size_t i = 0; i + 3 < length; i++)
	{
		if (buffer[i] != 0 || buffer[i + 1] != 0 || buffer[i + 2] != 1)
			continue;
		unsigned int nal = buffer[i + 3] & 31;
		if (nal == 5)
			return roles | H264_IDR;
		if (nal == 7 || nal == 8)
			roles |= H264_PARAMETERS;
	}
	return roles;
}

static bool video_thumb_load(int x, int y, int w, int h, const char *path, unsigned long long deadline)
{
	avi_t *avi = AVI_open_input_file(path, 0);
	if (avi == NULL)
		return false;

	int handle = -1;
	size_t limit = 0;
	bool started = false;
	const char *format = AVI_video_compressor(avi);
	if (format != NULL && strcmp(format, "H264") == 0)
	{
		handle = media_thumb_decoder_get_locked(H264_ENC_TYPE);
		limit = MEDIA_H264_STREAM_BYTES;
	}
	else if (format != NULL && strcmp(format, "MJPG") == 0)
	{
		handle = media_thumb_decoder_get_locked(MJPEG_ENC_TYPE);
		limit = MEDIA_MJPEG_STREAM_BYTES;
		started = true;
	}

	bool shown = false;
	unsigned char *buffer = NULL;
	size_t capacity = 0;
	if (handle < 0 || !thumb_work_remaining(deadline) || !thumb_prepare_locked(handle))
		goto finish;

	struct ak_vdec_frame frame = {0};
	while (thumb_work_remaining(deadline))
	{
		off_t offset;
		size_t length;
		int chunk = AVI_next_video_chunk(avi, &offset, &length);
		if (chunk < 0)
			break;
		if (chunk == 0)
		{
			if (started && ak_vdec_end_stream(handle) == 0)
				shown = thumb_wait_draw(handle, x, y, w, h, deadline);
			break;
		}
		if (chunk != 1 || length == 0)
			continue;
		if (length > limit)
			break;

		if (capacity < length)
		{
			if (buffer != NULL)
				ak_mem_free(buffer);
			buffer = ak_mem_alloc(MODULE_ID_VDEC, length);
			if (buffer == NULL)
				break;
			capacity = length;
		}
		if (!thumb_read_full(avi->fdes, offset, buffer, length, deadline))
			break;

		if (!started)
		{
			unsigned int roles = h264_packet_roles(buffer, length);
			if (roles == 0)
				continue;
			started = (roles & H264_IDR) != 0;
		}
		if (!thumb_stream_send_checked(handle, buffer, length, true, deadline))
			break;
		if (started && ak_vdec_get_frame(handle, &frame) == 0)
		{
			shown = thumb_draw_frame(handle, &frame, x, y, w, h);
			break;
		}
	}

finish:
	if (buffer != NULL)
		ak_mem_free(buffer);
	AVI_close(avi);
	return shown;
}

bool media_thumb_load(int x, int y, int w, int h, const char *file_path)
{
	const char *suffix = file_path ? strrchr(file_path, '.') : NULL;
	if (suffix == NULL)
		return false;
	bool jpeg = strcasecmp(suffix, ".jpg") == 0;
	if ((!jpeg && strcasecmp(suffix, ".avi") != 0) || !video_thumb_wait_ready())
		return false;

	ak_thread_mutex_lock(&media_thumb_mutex);
	bool shown = false;
	if (media_decode_device_ready && madia_thumb_task_run)
	{
		unsigned long long deadline = thumb_clock_ms() + THUMB_WORK_MS;
		shown = jpeg ? jpeg_thumb_load(x, y, w, h, file_path, deadline) :
			video_thumb_load(x, y, w, h, file_path, deadline);
	}
	ak_thread_mutex_unlock(&media_thumb_mutex);
	return shown;
}
