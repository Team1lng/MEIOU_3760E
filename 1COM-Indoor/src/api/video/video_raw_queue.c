#include "video_decode.h"
#include "ak_mem.h"
#include "ak_tde.h"
#include "ak_thread.h"
#include "ak_vdec.h"
#include "../lv_conf.h"
#include <limits.h>
#include <stdint.h>
#include <string.h>
#include <sys/time.h>

enum {
	RAW_WIDTH = LV_HOR_RES_MAX,
	RAW_HEIGHT = LV_VER_RES_MAX,
	RAW_LUMA_BYTES = RAW_WIDTH * RAW_HEIGHT,
	RAW_BYTES = RAW_LUMA_BYTES * 3 / 2,
};

static ak_mutex_t raw_mutex = PTHREAD_MUTEX_INITIALIZER;
static ak_mutex_t color_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned char *raw_pixels;
static unsigned long raw_phys;
static unsigned long long frame_timestamp;
static bool has_video_frame;

static void clear_locked(void)
{
	/* 只丢掉“有有效帧”的标记，不再擦像素。这块是 DMA(uncached) 内存，
	 * 整面 900KB 清一遍在单核上要上百毫秒，而进入/退出监控各要清一次。
	 * 显示层已经改成只在 has_video_frame 时才取这块面，取不到就直接用
	 * TDE 填黑，所以旧内容不会被读出去。 */
	has_video_frame = false;
}

static bool allocate_locked(void)
{
	if (raw_pixels)
		return true;
	unsigned char *p = ak_mem_dma_alloc(MODULE_ID_VI, RAW_BYTES);
	if (!p)
		return false;
	unsigned long phys = 0;
	if (ak_mem_dma_vaddr2paddr(p, &phys) != 0 || !phys) {
		ak_mem_dma_free(p);
		return false;
	}
	raw_pixels = p;
	raw_phys = phys;
	clear_locked();
	return true;
}

void video_raw_init(void)
{
	video_raw_clear();
}

void video_raw_clear(void)
{
	ak_thread_mutex_lock(&raw_mutex);
	clear_locked();
	ak_thread_mutex_unlock(&raw_mutex);
}

unsigned char *video_raw_acquire(void)
{
	ak_thread_mutex_lock(&raw_mutex);
	if (allocate_locked())
		return raw_pixels;
	ak_thread_mutex_unlock(&raw_mutex);
	return NULL;
}

unsigned char *video_raw_acquire_frame(void)
{
	ak_thread_mutex_lock(&raw_mutex);
	if (has_video_frame)
		return raw_pixels;
	ak_thread_mutex_unlock(&raw_mutex);
	return NULL;
}

void video_raw_release(void)
{
	ak_thread_mutex_unlock(&raw_mutex);
}

unsigned char *video_raw_lcd_get(unsigned long long *timestamp)
{
	ak_thread_mutex_lock(&raw_mutex);
	unsigned char *p = NULL;
	if (!timestamp) {
		if (allocate_locked())
			p = raw_pixels;
	} else if (has_video_frame && *timestamp != frame_timestamp) {
		*timestamp = frame_timestamp;
		p = raw_pixels;
	}
	ak_thread_mutex_unlock(&raw_mutex);
	return p;
}

static bool source_geometry_valid(int width, int height, int pitch_width, int pitch_height, AK_GP_FORMAT format)
{
	if (width <= 0 || height <= 0 || pitch_width < width || pitch_height < height ||
			pitch_width > USHRT_MAX || pitch_height > USHRT_MAX || (unsigned int)format > GP_FORMAT_BGRA8888)
		return false;
	return (format != GP_FORMAT_YUV420P && format != GP_FORMAT_YUV420SP) ||
			((width | height | pitch_width | pitch_height) & 1) == 0;
}

bool video_raw_frame_valid(const struct ak_vdec_frame *frame)
{
	if (!frame || frame->data_type != AK_YUV420SP)
		return false;
	const struct ak_vdec_data *data = &frame->frame_obj.data;
	if (!data->data || data->data_size <= 0 || !source_geometry_valid(frame->width, frame->height,
			data->pitch_width, data->pitch_height, GP_FORMAT_YUV420SP))
		return false;
	/* The USR decoder publishes the payload length, including pitch padding.
	 * A luma-only, sliced or larger native JPEG output cannot be read as NV12. */
	uint64_t luma = (uint64_t)data->pitch_width * data->pitch_height;
	return luma + luma / 2 == (uint64_t)data->data_size;
}

bool video_raw_push_frame(const struct ak_vdec_frame *frame)
{
	if (!video_raw_frame_valid(frame))
		return false;
	const struct ak_vdec_data *data = &frame->frame_obj.data;
	return video_raw_lcd_push(data->data, 0, frame->width, frame->height,
			data->pitch_width, data->pitch_height, GP_FORMAT_YUV420SP);
}

bool video_raw_lcd_push(unsigned char *data, unsigned long phys, int width, int height,
		int pitch_width, int pitch_height, AK_GP_FORMAT format)
{
	if ((!data && !phys) || !source_geometry_valid(width, height, pitch_width, pitch_height, format))
		return false;
	if (!phys && (ak_mem_dma_vaddr2paddr(data, &phys) != 0 || !phys))
		return false;

	struct ak_tde_layer src = {
		.format_param = format, .phyaddr = phys,
		.width = pitch_width, .height = pitch_height, .pos_width = width, .pos_height = height
	};
	ak_thread_mutex_lock(&raw_mutex);
	if (!allocate_locked()) {
		ak_thread_mutex_unlock(&raw_mutex);
		return false;
	}
	struct ak_tde_layer dst = {
		.format_param = GP_FORMAT_YUV420P, .phyaddr = raw_phys,
		.width = RAW_WIDTH, .height = RAW_HEIGHT, .pos_width = RAW_WIDTH, .pos_height = RAW_HEIGHT
	};
	int ret = (width == RAW_WIDTH && height == RAW_HEIGHT) ?
			ak_tde_opt_blit(&src, &dst) : ak_tde_opt_scale(&src, &dst);
	if (ret == 0) {
		struct timeval tv;
		unsigned long long now = 0;
		if (gettimeofday(&tv, NULL) == 0 && tv.tv_sec >= 0)
			now = (unsigned long long)tv.tv_sec * 1000 + tv.tv_usec / 1000;
		/* A repeated millisecond or wall-clock correction must still wake a
		 * timestamp-based client for the newly completed frame. */
		frame_timestamp = now > frame_timestamp ? now : frame_timestamp + 1;
		has_video_frame = true;
	} else {
		/* A failed transfer can already have changed part of the only surface. */
		clear_locked();
	}
	ak_thread_mutex_unlock(&raw_mutex);
	return ret == 0;
}

/* Sample the device's RGB565 conversion once in the requested destination
 * layout. The shipping TDE requires both dimensions above 17. Both surfaces
 * fit in a single 3584-byte request regardless of the filled rectangle. */
static bool color_components(enum ak_gp_format format, unsigned int color, unsigned char values[3])
{
	enum { SIDE = 32, AREA = SIDE * SIDE, RGB_BYTES = 2 * AREA };
	unsigned char *p = ak_mem_dma_alloc(MODULE_ID_VO, RGB_BYTES + AREA * 3 / 2);
	if (!p)
		return false;
	unsigned long phys = 0;
	bool ok = ak_mem_dma_vaddr2paddr(p, &phys) == 0 && phys && phys <= ULONG_MAX - RGB_BYTES;
	if (ok) {
		struct ak_tde_layer src = {
			.format_param = GP_FORMAT_RGB565, .phyaddr = phys,
			.width = SIDE, .height = SIDE, .pos_width = SIDE, .pos_height = SIDE
		};
		struct ak_tde_layer dst = src;
		dst.format_param = format;
		dst.phyaddr += RGB_BYTES;
		ok = ak_tde_opt_fillrect(&src, color) == 0 && ak_tde_opt_format(&src, &dst) == 0;
	}
	if (ok) {
		unsigned char *yuv = p + RGB_BYTES;
		values[0] = yuv[0];
		values[1] = yuv[AREA];
		values[2] = yuv[AREA + (format == GP_FORMAT_YUV420P ? AREA / 4 : 1)];
	}
	ak_mem_dma_free(p);
	return ok;
}

bool video_yuv420_fill(unsigned char *pixels, enum ak_gp_format format, unsigned int color,
		int x, int y, int w, int h)
{
	if (!pixels || (format != GP_FORMAT_YUV420P && format != GP_FORMAT_YUV420SP) || w <= 0 || h <= 0)
		return false;
	int left = x > 0 ? x : 0;
	int top = y > 0 ? y : 0;
	int64_t right64 = (int64_t)x + w;
	int64_t bottom64 = (int64_t)y + h;
	int right = right64 < RAW_WIDTH ? (int)right64 : RAW_WIDTH;
	int bottom = bottom64 < RAW_HEIGHT ? (int)bottom64 : RAW_HEIGHT;
	if (right <= left || bottom <= top)
		return false;

	unsigned char values[3] = {0};
	/* Background and raw-video callers can run concurrently. Only one DMA
	 * color sample is live, and CPU rectangle fills can proceed independently. */
	ak_thread_mutex_lock(&color_mutex);
	static bool has_cached_color;
	static enum ak_gp_format cached_format;
	static unsigned int cached_color;
	static unsigned char cached_values[3];
	bool converted = true;
	if (has_cached_color && cached_format == format && cached_color == color) {
		memcpy(values, cached_values, sizeof(values));
	} else {
		converted = color_components(format, color, values);
		if (converted) {
			has_cached_color = true;
			cached_format = format;
			cached_color = color;
			memcpy(cached_values, values, sizeof(values));
		}
	}
	ak_thread_mutex_unlock(&color_mutex);
	if (!converted)
		return false;
	if (left == 0 && right == RAW_WIDTH) {
		memset(pixels + top * RAW_WIDTH, values[0], (size_t)(bottom - top) * RAW_WIDTH);
	} else {
		for (int row = top; row < bottom; ++row)
			memset(pixels + row * RAW_WIDTH + left, values[0], right - left);
	}

	bool planar = format == GP_FORMAT_YUV420P;
	int step = planar ? 1 : 2;
	unsigned char *first = pixels + RAW_LUMA_BYTES;
	unsigned char *second = first + (planar ? RAW_LUMA_BYTES / 4 : 1);
	int first_col = left / 2, end_col = (right + 1) / 2;
	for (int row = top / 2; row < (bottom + 1) / 2; ++row) {
		int base = (row * (RAW_WIDTH / 2) + first_col) * step;
		if (((left | right) & 1) == 0 && 2 * row >= top && 2 * row + 2 <= bottom) {
			int count = end_col - first_col;
			if (planar) {
				memset(first + base, values[1], count);
				memset(second + base, values[2], count);
			} else if (values[1] == values[2]) {
				memset(first + base, values[1], 2 * count);
			} else {
				for (int col = 0; col < count; ++col) {
					first[base + 2 * col] = values[1];
					second[base + 2 * col] = values[2];
				}
			}
			continue;
		}
		/* An edge of an odd or clipped rectangle can share a chroma sample
		 * with pixels outside the rectangle. Weight it by covered luma pixels. */
		int rows = 2 - (2 * row < top) - (2 * row + 2 > bottom);
		for (int col = first_col; col < end_col; ++col, base += step) {
			int cols = 2 - (2 * col < left) - (2 * col + 2 > right);
			int coverage = rows * cols;
			first[base] = (first[base] * (4 - coverage) + values[1] * coverage + 2) / 4;
			second[base] = (second[base] * (4 - coverage) + values[2] * coverage + 2) / 4;
		}
	}
	return true;
}

void video_raw_color_rect(int color, int x, int y, int w, int h)
{
	unsigned char *p = video_raw_acquire();
	if (p) {
		video_yuv420_fill(p, GP_FORMAT_YUV420P, (unsigned int)color, x, y, w, h);
		video_raw_release();
	}
}
