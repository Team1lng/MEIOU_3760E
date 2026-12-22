#include "video_decode.h"
#include "ak_common.h"
#include "ak_thread.h"
#include "ak_venc.h"
#include "file_api.h"
#include "../../include/tuya/tuya_ipc_api.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

#define JPEG_WIDTH 1024
#define JPEG_HEIGHT 600
#define JPEG_FRAME_WAIT_MS 300

extern int tuya_dp_237_response_doorbell(BOOL_T state);
extern IPC_REGISTER_STATUS tuya_ipc_register_status_get(void);
extern bool is_online_tuya_cloud(void);
extern bool record_jpeg_event_push(char record_mode);
extern void detect_sd_free_space(void);

static pthread_mutex_t jpeg_task_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool jpeg_record_task_run;
static bool jpeg_record_canceled;
static bool sent_tuya_task_run;
static bool pending_tuya_push;

static struct
{
	char path[MEDIA_PATH_MAX];
	char mode;
	bool push;
	bool has_index;
	media_record_snapshot record;
} record_job;
static char push_mode;

static int jpeg_encode_open(void)
{
	const struct venc_param params = {
		.width = JPEG_WIDTH,
		.height = JPEG_HEIGHT,
		.fps = 25,
		.goplen = 50,
		.target_kbps = 800,
		.max_kbps = 1024,
		.br_mode = BR_MODE_VBR,
		.minqp = 25,
		.maxqp = 50,
		.initqp = (25 + 50) / 2,
		.jpeg_qlevel = JPEG_QLEVEL_DEFAULT,
		.chroma_mode = CHROMA_4_2_0,
		.enc_level = 50,
		.smart_goplen = 100,
		.smart_quality = 50,
		.enc_out_type = MJPEG_ENC_TYPE,
		.profile = PROFILE_JPEG,
	};
	int handle = -1;
	if (ak_venc_open(&params, &handle) != 0 || handle < 0)
		return -1;
	return handle;
}

/* Check for a decoded frame before opening the encoder, without holding its lock
 * during allocation. Encoding takes the current surface and releases it as
 * soon as the synchronous SDK call completes. */
static int jpeg_capture(struct video_stream *stream)
{
	bool ready = false;
	for (int attempt = 0; attempt < JPEG_FRAME_WAIT_MS; attempt++)
	{
		if (video_raw_acquire_frame() != NULL)
		{
			video_raw_release();
			ready = true;
			break;
		}
		ak_sleep_ms(1);
	}
	if (!ready)
		return -1;

	int handle = jpeg_encode_open();
	if (handle < 0)
		return -1;

	unsigned char *frame = video_raw_acquire_frame();
	if (frame != NULL)
	{
		int result = ak_venc_encode_frame(handle, frame, JPEG_WIDTH * JPEG_HEIGHT * 3 / 2,
			NULL, stream);
		video_raw_release();
		if (result == 0)
		{
			if (stream->data != NULL && stream->len != 0)
				return handle;
			ak_venc_release_stream(handle, stream);
		}
	}
	ak_venc_close(handle);
	return -1;
}

static bool jpeg_stream_write_file(const struct video_stream *stream, const char *path)
{
	char temporary[MEDIA_PATH_MAX + sizeof(".XXXXXX")];
	int length = snprintf(temporary, sizeof(temporary), "%s.XXXXXX", path);
	if (length < 0 || (size_t)length >= sizeof(temporary))
		return false;
	int fd = mkstemp(temporary);
	if (fd < 0)
		return false;

	size_t offset = 0;
	while (offset < stream->len)
	{
		ssize_t written = write(fd, stream->data + offset, stream->len - offset);
		if (written < 0 && errno == EINTR)
			continue;
		if (written <= 0)
			break;
		offset += written;
	}
	bool saved = offset == stream->len && fsync(fd) == 0;
	if (close(fd) != 0)
		saved = false;
	if (saved && rename(temporary, path) == 0)
		return true;
	unlink(temporary);
	return false;
}

static void jpeg_notify_tuya(const struct video_stream *stream, char mode)
{
	if (mode == REC_MODE_MOTION)
	{
		tuya_ipc_notify_motion_detect((const char *)stream->data, stream->len, NOTIFICATION_CONTENT_JPEG);
	}
	else
	{
		tuya_dp_237_response_doorbell(false);
		tuya_ipc_notify_door_bell_press((const char *)stream->data, stream->len, NOTIFICATION_CONTENT_JPEG);
		tuya_dp_237_response_doorbell(true);
	}
}

void jpg_push_to_tuya(int type)
{
	pthread_mutex_lock(&jpeg_task_mutex);
	pending_tuya_push = type != 0;
	pthread_mutex_unlock(&jpeg_task_mutex);
}

static bool jpeg_cancel_requested(void)
{
	pthread_mutex_lock(&jpeg_task_mutex);
	bool canceled = jpeg_record_canceled;
	pthread_mutex_unlock(&jpeg_task_mutex);
	return canceled;
}

static void *jpeg_record_task(void *unused)
{
	(void)unused;
	struct video_stream stream = {0};
	int handle = jpeg_cancel_requested() ? -1 : jpeg_capture(&stream);
	bool saved = false;
	if (handle >= 0)
	{
		saved = !jpeg_cancel_requested() && jpeg_stream_write_file(&stream, record_job.path);
		if (saved && record_job.push && tuya_ipc_register_status_get() == E_IPC_ACTIVEATED &&
			is_online_tuya_cloud())
			jpeg_notify_tuya(&stream, record_job.mode);
		ak_venc_release_stream(handle, &stream);
		ak_venc_close(handle);
	}

	if (saved)
	{
		record_jpeg_event_push(record_job.mode);
	}
	else
	{
		fprintf(stderr, "JPEG capture failed: %s\n", record_job.path);
		if (record_job.has_index)
		{
			int cleanup = media_record_delete(&record_job.record);
			if (cleanup != 0)
				fprintf(stderr, "JPEG record cleanup incomplete: %d\n", cleanup);
		}
	}
	detect_sd_free_space();

	pthread_mutex_lock(&jpeg_task_mutex);
	jpeg_record_task_run = false;
	pthread_mutex_unlock(&jpeg_task_mutex);
	ak_thread_exit();
	return NULL;
}

bool jpg_record_indexed(const char *file_path, char mode, const media_record_snapshot *record)
{
	if (file_path == NULL || file_path[0] == '\0')
		return false;
	size_t length = strnlen(file_path, sizeof(record_job.path));
	if (length == sizeof(record_job.path))
		return false;

	pthread_mutex_lock(&jpeg_task_mutex);
	if (jpeg_record_task_run)
	{
		pthread_mutex_unlock(&jpeg_task_mutex);
		return false;
	}
	memcpy(record_job.path, file_path, length + 1);
	record_job.mode = mode;
	record_job.push = pending_tuya_push;
	record_job.has_index = record != NULL;
	if (record != NULL)
		record_job.record = *record;

	jpeg_record_canceled = false;
	jpeg_record_task_run = true;
	ak_pthread_t thread;
	int result = ak_thread_create(&thread, jpeg_record_task, NULL, ANYKA_THREAD_NORMAL_STACK_SIZE, -1);
	if (result == 0)
		pending_tuya_push = false;
	else
		jpeg_record_task_run = false;
	pthread_mutex_unlock(&jpeg_task_mutex);
	if (result != 0)
		return false;
	ak_thread_detach(thread);
	return true;
}

bool jpg_record(const char *file_path, char mode)
{
	return jpg_record_indexed(file_path, mode, NULL);
}

bool close_jpg_record(void)
{
	pthread_mutex_lock(&jpeg_task_mutex);
	bool running = jpeg_record_task_run && !jpeg_record_canceled;
	if (running)
		jpeg_record_canceled = true;
	pthread_mutex_unlock(&jpeg_task_mutex);
	return running;
}

bool is_jpg_record_ing(void)
{
	pthread_mutex_lock(&jpeg_task_mutex);
	bool running = jpeg_record_task_run;
	pthread_mutex_unlock(&jpeg_task_mutex);
	return running;
}

bool is_send_tuya_jgp(void)
{
	pthread_mutex_lock(&jpeg_task_mutex);
	bool running = sent_tuya_task_run;
	pthread_mutex_unlock(&jpeg_task_mutex);
	return running;
}

static void *sent_tuya_record_task(void *unused)
{
	(void)unused;
	struct video_stream stream = {0};
	int handle = jpeg_capture(&stream);
	if (handle >= 0)
	{
		jpeg_notify_tuya(&stream, push_mode);
		ak_venc_release_stream(handle, &stream);
		ak_venc_close(handle);
	}

	pthread_mutex_lock(&jpeg_task_mutex);
	sent_tuya_task_run = false;
	pthread_mutex_unlock(&jpeg_task_mutex);
	ak_thread_exit();
	return NULL;
}

bool send_tuya_record(char mode)
{
	pthread_mutex_lock(&jpeg_task_mutex);
	if (sent_tuya_task_run)
	{
		pthread_mutex_unlock(&jpeg_task_mutex);
		return false;
	}
	push_mode = mode;
	sent_tuya_task_run = true;
	ak_pthread_t thread;
	int result = ak_thread_create(&thread, sent_tuya_record_task, NULL, ANYKA_THREAD_NORMAL_STACK_SIZE, -1);
	if (result != 0)
		sent_tuya_task_run = false;
	pthread_mutex_unlock(&jpeg_task_mutex);
	if (result != 0)
		return false;
	ak_thread_detach(thread);
	return true;
}
