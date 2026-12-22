/* LVGL and Anyka RGB888 framebuffer adapter for the indoor panel. */
#include "lv_port_disp.h"
#include "../include/anyka/ak_common.h"
#include "../include/anyka/ak_common_graphics.h"
#include "../include/anyka/ak_mem.h"
#include "../include/anyka/ak_tde.h"
#include "../include/anyka/ak_thread.h"
#include "../include/anyka/ak_vdec.h"
#include "../api/video/video_raw.h"
#if PERF_TRACE_VERBOSE
#include "../include/api/monitor_exit_trace.h"
#include <stdatomic.h>
#endif

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <linux/fb.h>
#include <semaphore.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#define FBDEV_PATH "/dev/fb0"
/* ak_fb.c exposes the RGB parameter-update IRQ through this private ioctl. */
#define FBIOGET_CUS_LCDBUSY 0x4680
enum {
	PANEL_WIDTH = LV_HOR_RES_MAX, PANEL_HEIGHT = LV_VER_RES_MAX,
	PANEL_PIXELS = PANEL_WIDTH * PANEL_HEIGHT,
	FB_PAGE_BYTES = PANEL_PIXELS * 3, FB_MAP_BYTES = 2 * FB_PAGE_BYTES,
	WALL_BYTES = PANEL_PIXELS * 3 / 2,
	GUI_DRAW_LINES = 128, GUI_DRAW_PIXELS = PANEL_WIDTH * GUI_DRAW_LINES,
	/* The shipping TDE rejects pos_width or pos_height below 18. */
	TDE_MIN_SIDE = 18, GUI_TILE_WIDTH = 512, GUI_TILE_LINES = 32,
	STAGING_BYTES = GUI_TILE_WIDTH * GUI_TILE_LINES * 4,
	WALL_STRIP_LINES = (STAGING_BYTES / (PANEL_WIDTH * 3 / 2)) & ~1
};
_Static_assert(sizeof(lv_color_t) == 4, "The panel uses a 32-bit LVGL composition surface");
_Static_assert((PANEL_WIDTH | PANEL_HEIGHT) % 2 == 0 && WALL_STRIP_LINES >= 2 * TDE_MIN_SIDE,
	       "YUV420 staging must support two minimum-height strips");

extern void *osal_fb_mmap_viraddr(int len, int fd);
extern int osal_fb_munmap_viraddr(void *addr, int len);
extern const unsigned char *get_rom_bin_base(void);
extern unsigned int get_rom_bin_size(void);

static int fbfd = -1;
static unsigned char *fbp, *gui_buffer, *lv_gui_addres, *staging, *system_bg_addres;
static unsigned long fb_phys, staging_phys;
/* The LVGL thread owns this lock from its first flush through its last strip. */
static ak_mutex_t gui_buffer_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool gui_frame_locked;
/* Protect wallpaper, layer settings, staging and framebuffer access. Refresh
 * takes the GUI lock first. Background writers never need the LVGL lock. */
static ak_mutex_t composition_mutex = PTHREAD_MUTEX_INITIALIZER;
static bool is_video_mode_enable;
static bool is_bg_mode_enable = true, is_gui_mode_enable = true, system_bg_enable = true;
static bool system_bg_is_black;
enum layout_frame_phase { FRAME_IDLE, FRAME_WAIT_FLUSH, FRAME_WAIT_FLIP, FRAME_PRESENTED };
/* The UI polls this lock without waiting for composition or framebuffer I/O. */
static ak_mutex_t layout_frame_mutex = PTHREAD_MUTEX_INITIALIZER;
static enum layout_frame_phase layout_frame_phase;
static unsigned long long layout_enter_done_ms;
static int64_t first_flip_mono_us, first_flip_real_us;
static bool scanout_pending; /* Owned by the framebuffer refresh thread. */
static lv_area_t gui_area_group[32];
static int gui_area_count;
static sem_t lv_fb_sem_t;
static bool refresh_stop;

#if PERF_TRACE_VERBOSE
/* The UI owns the render stamps. The FB worker publishes one successful
 * attempt under layout_frame_mutex, together with FRAME_PRESENTED. */
static const perf_trace_stamp missing_stamp = {-1, -1};
static perf_trace_stamp frame_enter, frame_render, frame_flush;
static bool trace_before_flush, have_submission;
static atomic_bool trace_until_flip;
struct fb_timing {
	perf_trace_stamp woke, start, gui_locked, composition_locked, put, submitted;
#if PERF_TRACE_EXIT_USAGE
	struct monitor_usage_point prepare_begin, prepare_end;
#endif
};
static struct fb_timing first_submission;
static struct {
	bool valid;
	perf_trace_stamp enter, render, flush;
	struct fb_timing fb;
} frame_report;

/* Independent of the first frame and of the panel scanout check. Only the
 * cheap PUT timestamp request is read outside layout_frame_mutex. */
static enum layout_frame_phase widgets_phase;
static long long widgets_flush_us, widgets_submit_us;
static atomic_bool trace_widgets_put;
static struct fb_timing worker_attempt = {.woke = {-1, -1}};

/* The UI toggles the low bit on entering/leaving manual monitor. Only the
 * generation crosses threads without gui_buffer_mutex. */
static atomic_uint worker_watch;
enum { WORKER_HOLDS = 8 };
struct worker_hold { perf_trace_stamp start, end; };
static struct {
	unsigned generation, next, count;
	int64_t evicted_end_ns;
	struct worker_hold holds[WORKER_HOLDS];
} worker_history;
#endif

void screen_force_refresh(void);
static void disp_flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *pixels);
static void *platform_refresh_screen_task(void *arg);

static struct ak_tde_layer full_layer(enum ak_gp_format fmt, unsigned long phys, int w, int h)
{
	struct ak_tde_layer layer = {.format_param = fmt, .phyaddr = phys,
		.width = w, .height = h, .pos_width = w, .pos_height = h};
	return layer;
}

static bool framebuffer_open(void)
{
	fbfd = open(FBDEV_PATH, O_RDWR | O_EXCL);
	struct fb_var_screeninfo var;
	struct fb_fix_screeninfo fix;
	if (fbfd < 0 || ioctl(fbfd, FBIOGET_VSCREENINFO, &var) < 0)
		return false;
	var.xres = PANEL_WIDTH;
	var.yres = PANEL_HEIGHT;
	var.xoffset = var.yoffset = var.reserved[0] = 0;
	var.bits_per_pixel = 24;
	var.red = (struct fb_bitfield){.offset = 16, .length = 8};
	var.green = (struct fb_bitfield){.offset = 8, .length = 8};
	var.blue = (struct fb_bitfield){.length = 8};
	var.transp = (struct fb_bitfield){0};
	if (ioctl(fbfd, FBIOPUT_VSCREENINFO, &var) < 0 ||
	    ioctl(fbfd, FBIOGET_VSCREENINFO, &var) < 0 ||
	    ioctl(fbfd, FBIOGET_FSCREENINFO, &fix) < 0)
		return false;
	/* ak_fb flips via var.reserved[0]. Its virtual height describes one
	 * page. The physical page offset is panel width * height * RGB bytes. */
	if (var.xres != PANEL_WIDTH || var.yres != PANEL_HEIGHT ||
	    var.xres_virtual != PANEL_WIDTH || var.yres_virtual != PANEL_HEIGHT ||
	    var.bits_per_pixel != 24 || var.red.offset != 16 || var.green.offset != 8 ||
	    var.blue.offset != 0 || var.red.length != 8 || var.green.length != 8 || var.blue.length != 8 ||
	    var.xoffset || var.yoffset || var.reserved[0] || !fix.reserved[0] ||
	    fix.line_length != PANEL_WIDTH * 3 || fix.smem_len < FB_MAP_BYTES ||
	    !fix.smem_start || fix.smem_start > ULONG_MAX - (FB_MAP_BYTES - 1))
		return false;
	fbp = osal_fb_mmap_viraddr(FB_MAP_BYTES, fbfd);
	if (fbp == MAP_FAILED || !fbp) {
		fbp = NULL;
		return false;
	}
	fb_phys = fix.smem_start;
	struct ak_tde_layer layer = full_layer(GP_FORMAT_RGB888, fb_phys, PANEL_WIDTH, PANEL_HEIGHT);
	return ak_tde_opt_fillrect(&layer, 0) == 0;
}

bool lv_port_disp_init(void)
{
	static lv_disp_buf_t draw_buf;
	if (access(FBDEV_PATH, F_OK) != 0) {
		system("rmmod /usr/modules/ak_fb.ko");
		system("insmod /usr/modules/ak_fb.ko");
		system("insmod /usr/modules/ak_gui.ko");
	}
	sdk_run_config config = {.mem_trace_flag = SDK_RUN_NORMAL};
	const char *stage = "SDK";
	if (ak_sdk_init(&config) != 0)
		goto failed;
	stage = "TDE";
	if (ak_tde_open() != 0)
		goto exit_sdk;
	stage = "RGB888 double framebuffer";
	if (!framebuffer_open())
		goto free_buffers;
	stage = "GUI surface";
	/* 整屏 ARGB8888 合成面（2.4MB）不能放进 ION DMA 区。这块 16MiB 是
	 * VI/VO/AO/AI 和 H264 硬解共用的：合成面一旦占掉 2.4MB，解码器再要
	 * 3.4MB 帧缓冲就分配失败，akv_h264_decode.c 直接 assert 掉进程。
	 * 所以合成面固定走普通内存，由 staging 分块搬到 TDE。 */
	gui_buffer = ak_mem_alloc(MODULE_ID_VO, PANEL_PIXELS * sizeof(lv_color_t));
	if (!gui_buffer)
		goto free_buffers;
	memset(gui_buffer, 0, PANEL_PIXELS * sizeof(lv_color_t));
	unsigned long dma_reserved = 0;
	if (ak_mem_dma_get_reserved_size(&dma_reserved) == 0)
		printf("[GUI] compositor: staging tiles, %u bytes, dma carveout %lu\n",
		       (unsigned)(PANEL_PIXELS * sizeof(lv_color_t)), dma_reserved);
	stage = "LVGL draw buffer";
	lv_gui_addres = ak_mem_alloc(MODULE_ID_VO, GUI_DRAW_PIXELS * sizeof(lv_color_t));
	if (!lv_gui_addres)
		goto free_buffers;
	stage = "TDE staging";
	staging = ak_mem_dma_alloc(MODULE_ID_VO, STAGING_BYTES);
	if (!staging || ak_mem_dma_vaddr2paddr(staging, &staging_phys) != 0 ||
	    !staging_phys || staging_phys > ULONG_MAX - (STAGING_BYTES - 1))
		goto free_buffers;
	stage = "refresh semaphore";
	if (sem_init(&lv_fb_sem_t, 0, 0) != 0)
		goto free_buffers;
	stage = "refresh thread";
	refresh_stop = false;
	ak_pthread_t worker;
	if (ak_thread_create(&worker, platform_refresh_screen_task, NULL, 200 * 1024, -1) != 0)
		goto destroy_sem;

	lv_disp_buf_init(&draw_buf, lv_gui_addres, NULL, GUI_DRAW_PIXELS);
	lv_disp_drv_t drv;
	lv_disp_drv_init(&drv);
	drv.hor_res = PANEL_WIDTH;
	drv.ver_res = PANEL_HEIGHT;
	drv.flush_cb = disp_flush;
	drv.buffer = &draw_buf;
	if (lv_disp_drv_register(&drv))
		return true;
	stage = "LVGL registration";
	/* A newly created worker blocks on the semaphore until the application
	 * starts flushing. Wake and join it before freeing shared resources. */
	ak_thread_mutex_lock(&composition_mutex);
	refresh_stop = true;
	ak_thread_mutex_unlock(&composition_mutex);
	sem_post(&lv_fb_sem_t);
	ak_thread_join(worker);
destroy_sem:
	sem_destroy(&lv_fb_sem_t);
free_buffers:
	if (staging) ak_mem_dma_free(staging);
	if (lv_gui_addres) ak_mem_free(lv_gui_addres);
	if (gui_buffer) ak_mem_free(gui_buffer);
	if (fbp) osal_fb_munmap_viraddr(fbp, FB_MAP_BYTES);
	if (fbfd >= 0) close(fbfd);
	staging = lv_gui_addres = gui_buffer = fbp = NULL;
	staging_phys = fb_phys = 0;
	fbfd = -1;
	ak_tde_close();
exit_sdk:
	ak_sdk_exit();
failed:
	fprintf(stderr, "Display initialization failed at %s\n", stage);
	return false;
}

static bool wallpaper_get_locked(void)
{
	if (!system_bg_addres) {
		system_bg_addres = ak_mem_alloc(MODULE_ID_VO, WALL_BYTES);
		if (!system_bg_addres)
			return false;
		memset(system_bg_addres, 0, PANEL_PIXELS);
		memset(system_bg_addres + PANEL_PIXELS, 128, PANEL_PIXELS / 2);
		system_bg_is_black = true;
	}
	return true;
}

struct bg_rect {
	int x, y, w, h;
	int left, top, right, bottom;
};

static bool clip_bg_rect(struct bg_rect *r)
{
	if (r->w <= 0 || r->h <= 0 || r->x >= PANEL_WIDTH || r->y >= PANEL_HEIGHT)
		return false;
	int64_t right = (int64_t)r->x + r->w, bottom = (int64_t)r->y + r->h;
	if (right <= 0 || bottom <= 0)
		return false;
	r->left = r->x < 0 ? 0 : r->x;
	r->top = r->y < 0 ? 0 : r->y;
	r->right = right < PANEL_WIDTH ? (int)right : PANEL_WIDTH;
	r->bottom = bottom < PANEL_HEIGHT ? (int)bottom : PANEL_HEIGHT;
	return true;
}

struct axis_sample {
	unsigned short first, second, fraction, coverage;
};

/* Map the center of the visible destination sample onto pixel centers in the
 * source plane. Odd YUV edges share a chroma pair with untouched pixels. */
static struct axis_sample axis_sample(int cell, int step, int origin, int length, int src_length)
{
	int64_t start = (int64_t)cell * step - origin, end = start + step;
	if (start < 0) start = 0;
	if (end > length) end = length;
	int64_t dst_length = ((int64_t)length + step - 1) / step;
	int64_t centers = start / step + (end - 1) / step + 1;
	int64_t pos = centers * src_length * 128 / dst_length - 128;
	int max_pos = (src_length - 1) * 256;
	if (pos < 0) pos = 0;
	if (pos > max_pos) pos = max_pos;
	int first = (int)(pos / 256);
	struct axis_sample s = {first, first + (first + 1 < src_length), pos % 256, end - start};
	return s;
}

/* Limit the column table to 512 bytes on the calling thread. Process a small
 * band of columns at a time without allocating a scaled frame. */
static void draw_plane(const unsigned char *src, int pitch, int frame_w, int frame_h,
		unsigned char *dst, int step, const struct bg_rect *r)
{
	int left = r->left / step, right = (r->right + step - 1) / step;
	int top = r->top / step, bottom = (r->bottom + step - 1) / step;
	if (frame_w == r->w && frame_h == r->h &&
	    (step == 1 || ((r->x | r->y | r->left | r->right | r->top | r->bottom) & 1) == 0)) {
		for (int row = top; row < bottom; ++row) {
			size_t source_row = row - r->y / step;
			memcpy(dst + row * PANEL_WIDTH + left * step,
			       src + source_row * pitch + (r->left - r->x), (right - left) * step);
		}
		return;
	}

	enum { COLS_PER_BAND = 64 };
	struct axis_sample cols[COLS_PER_BAND];
	int src_cols = (frame_w + step - 1) / step, src_rows = (frame_h + step - 1) / step;
	for (int band = left; band < right; band += COLS_PER_BAND) {
		int count = right - band < COLS_PER_BAND ? right - band : COLS_PER_BAND;
		for (int col = 0; col < count; ++col)
			cols[col] = axis_sample(band + col, step, r->x, r->w, src_cols);
		for (int row = top; row < bottom; ++row) {
			struct axis_sample sy = axis_sample(row, step, r->y, r->h, src_rows);
			const unsigned char *a = src + (size_t)sy.first * pitch;
			const unsigned char *b = src + (size_t)sy.second * pitch;
			unsigned char *out = dst + row * PANEL_WIDTH + band * step;
			for (int col = 0; col < count; ++col) {
				struct axis_sample sx = cols[col];
				int x0 = sx.first * step, x1 = sx.second * step;
				for (int k = 0; k < step; ++k) {
					int upper = a[x0+k] * (256 - sx.fraction) + a[x1+k] * sx.fraction;
					int lower = b[x0+k] * (256 - sx.fraction) + b[x1+k] * sx.fraction;
					int v = (upper * (256 - sy.fraction) + lower * sy.fraction + 32768) >> 16;
					int covered = sx.coverage * sy.coverage;
					if (step == 2 && covered < 4)
						v = (v * covered + *out * (4 - covered) + 2) / 4;
					*out++ = v;
				}
			}
		}
	}
}

/* A byte count alone cannot distinguish a gray JPEG from a truncated color
 * frame. Only the ROM loader has both the encoded JPEG and its decoded frame.
 * Check a single-component SOF and its first scan without entering entropy data. */
static bool jpeg_is_monochrome(const unsigned char *jpeg, size_t len, int w, int h)
{
	if (!jpeg || len < 2 || jpeg[0] != 0xff || jpeg[1] != 0xd8)
		return false;
	int component = -1;
	size_t off = 2;
	while (off < len) {
		if (jpeg[off++] != 0xff)
			return false;
		while (off < len && jpeg[off] == 0xff)
			++off;
		if (len - off < 3)
			return false;
		unsigned int marker = jpeg[off++];
		const unsigned char *seg = jpeg + off;
		size_t bytes = ((unsigned int)seg[0] << 8) | seg[1];
		if (bytes < 2 || bytes > len - off)
			return false;
		if (marker == 0xda)
			return component >= 0 && bytes == 8 && bytes < len - off &&
			       seg[2] == 1 && seg[3] == component;
		if (marker >= 0xc0 && marker <= 0xc2) {
			if (component >= 0 || bytes != 11 || seg[2] != 8 || seg[7] != 1 ||
			    (seg[3] * 256 + seg[4]) != h || (seg[5] * 256 + seg[6]) != w ||
			    !(seg[9] >> 4) || (seg[9] >> 4) > 4 ||
			    !(seg[9] & 15) || (seg[9] & 15) > 4 || seg[10] > 3)
				return false;
			component = seg[8];
		} else if (marker != 0xc4 && marker != 0xcc && marker != 0xdb && marker != 0xdd &&
			   marker != 0xfe && !(marker >= 0xe0 && marker <= 0xef)) {
			return false;
		}
		off += bytes;
	}
	return false;
}

static bool draw_bg_frame(const struct ak_vdec_frame *frame, const struct bg_rect *region,
		const unsigned char *jpeg, size_t jpeg_size)
{
	struct bg_rect rect = {.w = PANEL_WIDTH, .h = PANEL_HEIGHT};
	if (region)
		rect = *region;
	if (!frame || frame->data_type != AK_YUV420SP || !clip_bg_rect(&rect))
		return false;
	const struct ak_vdec_data *data = &frame->frame_obj.data;
	if (!data->data || frame->width <= 0 || frame->height <= 0 ||
	    data->pitch_width < frame->width || data->pitch_height < frame->height ||
	    data->pitch_width > USHRT_MAX || data->pitch_height > USHRT_MAX ||
	    ((data->pitch_width | data->pitch_height) & 1) || data->data_size <= 0)
		return false;
	uint64_t y_bytes = (uint64_t)data->pitch_width * data->pitch_height;
	bool gray = !region && y_bytes == (unsigned int)data->data_size &&
		jpeg_is_monochrome(jpeg, jpeg_size, frame->width, frame->height);
	if (!gray && y_bytes + y_bytes / 2 != (unsigned int)data->data_size)
		return false;
	ak_thread_mutex_lock(&composition_mutex);
	bool ok = wallpaper_get_locked();
	if (ok) {
		draw_plane(data->data, data->pitch_width, frame->width, frame->height,
			   system_bg_addres, 1, &rect);
		if (gray) {
			/* Only the full-screen ROM loader passes compressed JPEG bytes. */
			memset(system_bg_addres + PANEL_PIXELS, 128, PANEL_PIXELS / 2);
		} else {
			draw_plane(data->data + (size_t)y_bytes, data->pitch_width, frame->width, frame->height,
				   system_bg_addres + PANEL_PIXELS, 2, &rect);
		}
		system_bg_is_black = false;
	}
	ak_thread_mutex_unlock(&composition_mutex);
	return ok;
}

bool system_bg_draw_frame(const struct ak_vdec_frame *frame, int x, int y, int w, int h)
{
	struct bg_rect rect = {.x = x, .y = y, .w = w, .h = h};
	return draw_bg_frame(frame, &rect, NULL, 0);
}

static bool system_bg_resource_load(rom_bin_info *info)
{
	if (info == NULL || info->size == 0)
	{
		return false;
	}
	const unsigned char *rom = get_rom_bin_base();
	unsigned int rom_size = get_rom_bin_size();
	if (rom == NULL || info->offset > rom_size || info->size > rom_size - info->offset)
	{
		return false;
	}
	int handle_id = -1;
	bool loaded = false;
	struct ak_vdec_param param;
	memset(&param, 0, sizeof(struct ak_vdec_param));
	param.vdec_type = MJPEG_ENC_TYPE;
	param.output_type = AK_YUV420SP;
	param.sc_width = LV_HOR_RES_MAX;
	param.sc_height = LV_VER_RES_MAX;
	param.frame_buf_num = 0;

	if (ak_vdec_open(&param, &handle_id) != 0)
	{
		return false;
	}
	const unsigned char *pdata = rom + info->offset;
	unsigned int read_len = info->size;
	unsigned int send_len = 0;
	int timeout = 500;
	while (read_len > 0)
	{
		int dec_len = 0;
		if (ak_vdec_send_stream(handle_id, &pdata[send_len], read_len, NONBLOCK, &dec_len) != 0 ||
			dec_len < 0 || (unsigned int)dec_len > read_len)
		{
			goto close_decoder;
		}
		if (dec_len == 0)
		{
			if (--timeout == 0)
			{
				goto close_decoder;
			}
			ak_sleep_ms(1);
			continue;
		}
		read_len -= dec_len;
		send_len += dec_len;
	}

	struct ak_vdec_frame frame = {0};

	timeout = 500;
	while (timeout--)
	{
		memset(&frame, 0, sizeof(frame));
		if (ak_vdec_get_frame(handle_id, &frame) == 0)
		{
			loaded = draw_bg_frame(&frame, NULL, pdata, info->size);
			ak_vdec_release_frame(handle_id, &frame);
			break;
		}
		ak_sleep_ms(1);
	}

close_decoder:
	/* The copied YUV background survives; the decoder's working memory need not. */
	ak_vdec_close(handle_id);
	return loaded;
}

void system_bg_enable_set(bool en)
{
	ak_thread_mutex_lock(&composition_mutex);
	system_bg_enable = en;
	ak_thread_mutex_unlock(&composition_mutex);
}

bool system_bg_loading(rom_bin_info *info, bool extern_src)
{
	if (extern_src) {
		lv_disp_set_bg_opa(lv_disp_get_default(), LV_OPA_COVER);
		lv_disp_set_bg_image(lv_disp_get_default(), info);
	} else {
		lv_disp_set_bg_opa(lv_disp_get_default(), LV_OPA_TRANSP);
		if (!system_bg_resource_load(info))
			return false;
	}
	system_bg_enable_set(true);
	return true;
}

bool system_bg_fill_color(unsigned int color, int x, int y, int w, int h)
{
	struct bg_rect r = {.x = x, .y = y, .w = w, .h = h};
	if (!clip_bg_rect(&r))
		return false;
	bool full_black = (color & 0xFFFFFFU) == 0 &&
		r.left == 0 && r.top == 0 && r.right == PANEL_WIDTH && r.bottom == PANEL_HEIGHT;
	ak_thread_mutex_lock(&composition_mutex);
	bool new_wallpaper = !system_bg_addres;
	bool ok = wallpaper_get_locked();
	if (ok && !(full_black && system_bg_is_black))
		ok = video_yuv420_fill(system_bg_addres, GP_FORMAT_YUV420SP, color, x, y, w, h);
	if (ok)
		system_bg_is_black = full_black;
	if (!ok && new_wallpaper && system_bg_addres) {
		ak_mem_free(system_bg_addres);
		system_bg_addres = NULL;
		system_bg_is_black = false;
	}
	ak_thread_mutex_unlock(&composition_mutex);
	return ok;
}

void fb_background_enable(bool en)
{
	lv_obj_set_style_local_bg_opa(lv_scr_act(), LV_LABEL_PART_MAIN, LV_STATE_DEFAULT,
				      en ? LV_OPA_TRANSP : LV_OPA_COVER);
}

void fb_video_mode_enable(bool en)
{
	ak_thread_mutex_lock(&composition_mutex);
	bool changed = is_video_mode_enable != en;
	is_video_mode_enable = en;
	bool transparent = en || system_bg_addres != NULL;
	ak_thread_mutex_unlock(&composition_mutex);
	if (changed)
		fb_background_enable(transparent);
}

bool is_fb_video_mode_enable(void)
{
	ak_thread_mutex_lock(&composition_mutex);
	bool en = is_video_mode_enable;
	ak_thread_mutex_unlock(&composition_mutex);
	return en;
}

void fb_bg_mode_enable(bool en)
{
	ak_thread_mutex_lock(&composition_mutex);
	is_bg_mode_enable = en;
	ak_thread_mutex_unlock(&composition_mutex);
}

void fb_gui_mode_enable(bool en)
{
	ak_thread_mutex_lock(&composition_mutex);
	is_gui_mode_enable = en;
	ak_thread_mutex_unlock(&composition_mutex);
}

static int tile_size(int remaining, int maximum)
{
	if (remaining <= maximum)
		return remaining;
	/* Leave enough for a legal final hardware operation whenever possible. */
	if (remaining - maximum < TDE_MIN_SIDE && remaining >= 2 * TDE_MIN_SIDE)
		return remaining - TDE_MIN_SIDE;
	return maximum;
}

/* All composition helpers run with composition_mutex held. */
static bool bg_flush_to_fb(struct ak_tde_layer dst)
{
	if (!is_bg_mode_enable)
		return true;
	if (is_video_mode_enable) {
		/* 只有真正解出过一帧时才拿这块面；否则旧内容已经被丢弃，
		 * 直接硬件填黑，别把上一路的残影贴到屏上。 */
		unsigned char *raw = video_raw_acquire_frame();
		if (!raw)
			return ak_tde_opt_fillrect(&dst, 0) == 0;
		unsigned long phys = 0;
		bool ok = ak_mem_dma_vaddr2paddr(raw, &phys) == 0 && phys != 0;
		if (ok) {
			struct ak_tde_layer src = full_layer(GP_FORMAT_YUV420P, phys, PANEL_WIDTH, PANEL_HEIGHT);
			ok = ak_tde_opt_format(&src, &dst) == 0;
		}
		video_raw_release();
		return ok;
	}
	if (!system_bg_enable || !system_bg_addres || system_bg_is_black)
		return ak_tde_opt_fillrect(&dst, 0) == 0;

	for (int y = 0; y < PANEL_HEIGHT;) {
		int h = tile_size(PANEL_HEIGHT - y, WALL_STRIP_LINES);
		size_t y_bytes = (size_t)h * PANEL_WIDTH;
		memcpy(staging, system_bg_addres + y * PANEL_WIDTH, y_bytes);
		memcpy(staging + y_bytes, system_bg_addres + PANEL_PIXELS + (y / 2) * PANEL_WIDTH, y_bytes / 2);
		struct ak_tde_layer src = full_layer(GP_FORMAT_YUV420SP, staging_phys, PANEL_WIDTH, h);
		dst.pos_top = y;
		dst.pos_height = h;
		if (ak_tde_opt_format(&src, &dst) != 0)
			return false;
		y += h;
	}
	return true;
}

void gui_draw_area_set(const lv_area_t *areas, int count)
{
	ak_thread_mutex_lock(&composition_mutex);
	int limit = sizeof(gui_area_group) / sizeof(gui_area_group[0]);
	if (!areas || count < 0)
		count = 0;
	gui_area_count = count < limit ? count : limit;
	if (gui_area_count)
		memcpy(gui_area_group, areas, gui_area_count * sizeof(*areas));
	ak_thread_mutex_unlock(&composition_mutex);
}

static bool gui_blit_tile(struct ak_tde_layer fb, unsigned char *page, int x, int y, int w, int h)
{
	int sw = w < TDE_MIN_SIDE ? TDE_MIN_SIDE : w;
	int sh = h < TDE_MIN_SIDE ? TDE_MIN_SIDE : h;
	struct ak_tde_layer src = full_layer(GP_FORMAT_ARGB8888, staging_phys, sw, sh);
	struct ak_tde_layer dst = fb;
	const unsigned char *gui = gui_buffer + (y * PANEL_WIDTH + x) * sizeof(lv_color_t);
	unsigned char *rgb = page + (y * PANEL_WIDTH + x) * 3;
	bool small = sw != w || sh != h;
	/* For tiny ROIs blend against the existing RGB pixels in private staging.
	 * The 512 x 18 worst case needs 64,512 bytes for both surfaces. No LCD
	 * pixels outside the actual GUI rectangle are touched, even at the edges. */
	size_t rgb_offset = ((size_t)sw * sh * sizeof(lv_color_t) + 63) & ~(size_t)63;
	if (small) {
		memset(staging, 0, rgb_offset + (size_t)sw * sh * 3);
		dst = full_layer(GP_FORMAT_RGB888, staging_phys + rgb_offset, sw, sh);
	} else {
		dst.pos_left = x;
		dst.pos_top = y;
		dst.pos_width = w;
		dst.pos_height = h;
	}
	for (int row = 0; row < h; ++row) {
		memcpy(staging + row * sw * sizeof(lv_color_t), gui + row * PANEL_WIDTH * sizeof(lv_color_t),
		       w * sizeof(lv_color_t));
		if (small)
			memcpy(staging + rgb_offset + row * sw * 3, rgb + row * PANEL_WIDTH * 3, w * 3);
	}
	if (ak_tde_opt_blit(&src, &dst) != 0)
		return false;
	if (small) {
		for (int row = 0; row < h; ++row)
			memcpy(rgb + row * PANEL_WIDTH * 3, staging + rgb_offset + row * sw * 3, w * 3);
	}
	return true;
}

static bool gui_flush_to_fb(struct ak_tde_layer fb, unsigned char *page)
{
	if (!is_gui_mode_enable)
		return true;
	for (int i = 0; i < gui_area_count; ++i) {
		/* Layout regions use exclusive right/bottom, unlike LVGL flushes. */
		const lv_area_t *a = &gui_area_group[i];
		int left = a->x1 < 0 ? 0 : a->x1, right = a->x2 > PANEL_WIDTH ? PANEL_WIDTH : a->x2;
		int top = a->y1 < 0 ? 0 : a->y1, bottom = a->y2 > PANEL_HEIGHT ? PANEL_HEIGHT : a->y2;
		if (left >= right || top >= bottom)
			continue;
		for (int y = top; y < bottom;) {
			int h = tile_size(bottom - y, GUI_TILE_LINES);
			for (int x = left; x < right;) {
				int w = tile_size(right - x, GUI_TILE_WIDTH);
				if (!gui_blit_tile(fb, page, x, y, w, h))
					return false;
				x += w;
			}
			y += h;
		}
	}
	return true;
}

static int64_t clock_us(clockid_t clock_id)
{
	struct timespec ts;
	if (clock_gettime(clock_id, &ts) < 0)
		return -1;
	return (int64_t)ts.tv_sec * 1000000 + ts.tv_nsec / 1000;
}

#if PERF_TRACE_VERBOSE
void monitor_refresh_watch_workers(bool enable)
{
	unsigned current = atomic_load_explicit(&worker_watch, memory_order_relaxed);
	if ((bool)(current & 1u) != enable)
		atomic_store_explicit(&worker_watch, current + 1, memory_order_relaxed);
}

/* Called by the FB thread just before releasing gui_buffer_mutex, including
 * failed submissions. A watch started during this hold has no start stamp. */
static void finish_worker_hold_locked(unsigned generation, perf_trace_stamp start)
{
	unsigned current = atomic_load_explicit(&worker_watch, memory_order_relaxed);
	if (!(current & 1u))
		return;
	if (worker_history.generation != current) {
		worker_history.generation = current;
		worker_history.count = worker_history.next = 0;
		worker_history.evicted_end_ns = 0;
	}
	struct worker_hold *slot = &worker_history.holds[worker_history.next];
	if (worker_history.count == WORKER_HOLDS)
		worker_history.evicted_end_ns = slot->end.wall_ns;
	else
		++worker_history.count;
	worker_history.next = (worker_history.next + 1) % WORKER_HOLDS;
	slot->start = current == generation ? start : missing_stamp;
	slot->end = perf_trace_now();
}

/* Only monotonic wall intervals cross threads. Walk newest first so an old
 * missing timestamp or an overwritten entry cannot taint a later disjoint wait. */
static void match_worker_holds_locked(struct monitor_refresh_gui *sample)
{
	int64_t from = sample->wait_start.wall_ns, to = sample->acquired.wall_ns;
	unsigned current = atomic_load_explicit(&worker_watch, memory_order_relaxed);
	if (from < 0 || to < from || !(current & 1u)) {
		sample->truncated = true;
		return;
	}
	if (from == to || worker_history.generation != current)
		return;
	int64_t longest = 0;
	unsigned index = worker_history.next;
	for (unsigned i = 0; i < worker_history.count; ++i) {
		index = (index + WORKER_HOLDS - 1) % WORKER_HOLDS;
		const struct worker_hold *hold = &worker_history.holds[index];
		int64_t start = hold->start.wall_ns, end = hold->end.wall_ns;
		if (end >= 0 && end <= from)
			return;
		if (start >= to)
			continue;
		if (start < 0 || end < start) {
			sample->truncated = true;
		} else {
			int64_t overlap = (end < to ? end : to) - (start > from ? start : from);
			if (overlap > 0) {
				++sample->holds;
				sample->overlap_ns += overlap;
				if (overlap > longest) {
					longest = overlap;
					sample->worker_start = hold->start;
					sample->worker_end = hold->end;
				}
			}
		}
		if (start >= 0 && start <= from)
			return;
	}
	if (worker_history.evicted_end_ns < 0 || worker_history.evicted_end_ns > from)
		sample->truncated = true;
}

void monitor_frame_trace_render_start(lv_disp_drv_t *drv)
{
	if (trace_before_flush && drv->flush_cb == disp_flush) {
		frame_render = perf_trace_now();
#if PERF_TRACE_EXIT_USAGE
		monitor_exit_usage_mark(MON_EXIT_RENDER, frame_render);
#endif
	}
}

long long monitor_frame_snapshot(void)
{
	ak_thread_mutex_lock(&layout_frame_mutex);
	frame_report.valid = have_submission;
	if (have_submission) {
		frame_report.enter = frame_enter;
		frame_report.render = frame_render;
		frame_report.flush = frame_flush;
		frame_report.fb = first_submission;
		have_submission = false;
	}
	ak_thread_mutex_unlock(&layout_frame_mutex);
	return frame_report.valid ? perf_trace_us(0, frame_report.fb.submitted.wall_ns) : -1;
}

void monitor_widgets_frame_arm(void)
{
	ak_thread_mutex_lock(&layout_frame_mutex);
	widgets_flush_us = widgets_submit_us = -1;
	widgets_phase = FRAME_WAIT_FLUSH;
	ak_thread_mutex_unlock(&layout_frame_mutex);
}

bool monitor_widgets_frame_get(long long *flush_us, long long *submit_us, bool cancel)
{
	ak_thread_mutex_lock(&layout_frame_mutex);
	bool submitted = widgets_phase == FRAME_PRESENTED;
	if (widgets_phase != FRAME_IDLE) {
		*flush_us = widgets_flush_us;
		*submit_us = widgets_submit_us;
		if (submitted || cancel) {
			widgets_phase = FRAME_IDLE;
			atomic_store_explicit(&trace_widgets_put, false, memory_order_relaxed);
		}
	}
	ak_thread_mutex_unlock(&layout_frame_mutex);
	return submitted;
}

void monitor_frame_trace_report(perf_trace_stamp callback)
{
	if (!frame_report.valid)
		return;
	const struct fb_timing fb = frame_report.fb;
	int saved_errno = errno;
	long long callback_us = perf_trace_us(0, callback.wall_ns);
	printf("[PERF_R9] render callback_us=%lld enter_us=%lld refresh_us=%lld flush_us=%lld"
	       " (wall_us/thread_cpu_us) wait_refresh=%lld/%lld draw_flush=%lld/%lld\n", callback_us,
	       perf_trace_us(0, frame_report.enter.wall_ns), perf_trace_us(0, frame_report.render.wall_ns),
	       perf_trace_us(0, frame_report.flush.wall_ns), MONITOR_TRACE_PAIR(frame_report.enter, frame_report.render),
	       MONITOR_TRACE_PAIR(frame_report.render, frame_report.flush));
	/* A worker may already be waiting on the GUI lock at the last flush.
	 * Compare wall times across threads. CPU pairs stay on one thread. */
	printf("[PERF_R9] fb callback_us=%lld worker_start_us=%lld submit_us=%lld"
	       " flush_to_gui_us=%lld callback_to_submit_us=%lld wake_us=%lld"
	       " (wall_us/thread_cpu_us) wake_to_start=%lld/%lld gui_lock=%lld/%lld"
	       " composition_lock=%lld/%lld prepare_put=%lld/%lld put=%lld/%lld\n",
	       callback_us, perf_trace_us(0, fb.start.wall_ns), perf_trace_us(0, fb.submitted.wall_ns),
	       perf_trace_us(frame_report.flush.wall_ns, fb.gui_locked.wall_ns),
	       perf_trace_us(callback.wall_ns, fb.submitted.wall_ns),
	       perf_trace_us(0, fb.woke.wall_ns), MONITOR_TRACE_PAIR(fb.woke, fb.start),
	       MONITOR_TRACE_PAIR(fb.start, fb.gui_locked), MONITOR_TRACE_PAIR(fb.gui_locked, fb.composition_locked),
	       MONITOR_TRACE_PAIR(fb.composition_locked, fb.put), MONITOR_TRACE_PAIR(fb.put, fb.submitted));
#if PERF_TRACE_EXIT_USAGE
	monitor_usage_report(callback_us, "fb", "prepare_put", &fb.prepare_begin, &fb.prepare_end);
#endif
	errno = saved_errno;
}
#endif

/* Both rendering transitions run with gui_buffer_mutex held, so a flip of an
 * older buffer cannot acknowledge a flush that completed after that flip. */
static bool advance_layout_frame(enum layout_frame_phase from, enum layout_frame_phase to,
                                 unsigned long long *elapsed)
{
	extern unsigned long long os_get_ms(void);
	ak_thread_mutex_lock(&layout_frame_mutex);
#if PERF_TRACE_VERBOSE
	/* A video-only PUT cannot complete the widget measurement. Wait for
	 * the last valid LVGL strip after the status callback, then a good PUT. */
	if (widgets_phase == from) {
		widgets_phase = to;
		if (to == FRAME_WAIT_FLIP) {
			widgets_flush_us = clock_us(CLOCK_MONOTONIC);
			atomic_store_explicit(&trace_widgets_put, true, memory_order_relaxed);
		} else {
			widgets_submit_us = perf_trace_us(0, worker_attempt.submitted.wall_ns);
			atomic_store_explicit(&trace_widgets_put, false, memory_order_relaxed);
		}
	}
#endif
	bool changed = layout_frame_phase == from;
	if (changed) {
		layout_frame_phase = to;
		*elapsed = os_get_ms() - layout_enter_done_ms;
#if PERF_TRACE_VERBOSE
		if (atomic_load_explicit(&trace_until_flip, memory_order_relaxed)) {
			if (to == FRAME_WAIT_FLIP) {
				frame_flush = perf_trace_now();
				trace_before_flush = false;
			} else if (to == FRAME_PRESENTED) {
				first_submission = worker_attempt;
				have_submission = true;
				atomic_store_explicit(&trace_until_flip, false, memory_order_relaxed);
			}
		}
#endif
	}
	ak_thread_mutex_unlock(&layout_frame_mutex);
	return changed;
}

static void disp_flush(lv_disp_drv_t *drv, const lv_area_t *area, lv_color_t *pixels)
{
#if PERF_TRACE_VERBOSE
	struct monitor_refresh_gui *sample = monitor_refresh_gui_sample();
	if (sample && sample->expected_driver == drv && !sample->copied_strips &&
	    ++sample->initial_flush_calls == 1)
		sample->first_driver_entry = perf_trace_now();
#endif
	if (area && pixels && gui_buffer) {
		int src_w = (int)area->x2 - area->x1 + 1, src_h = (int)area->y2 - area->y1 + 1;
		struct bg_rect r = {.x = area->x1, .y = area->y1, .w = src_w, .h = src_h};
		if (clip_bg_rect(&r) && src_w <= GUI_DRAW_PIXELS / src_h) {
#if PERF_TRACE_VERBOSE
			perf_trace_stamp copy_start;
			bool first_strip = sample && !sample->copied_strips;
			if (first_strip && gui_frame_locked) sample->truncated = true;
#endif
			if (!gui_frame_locked) {
#if PERF_TRACE_VERBOSE
				if (first_strip) {
					if (sample->expected_driver == drv)
						sample->first_lock_call = sample->initial_flush_calls;
					sample->wait_start = perf_trace_now();
				}
#endif
				ak_thread_mutex_lock(&gui_buffer_mutex);
#if PERF_TRACE_VERBOSE
				if (first_strip) {
					sample->acquired = perf_trace_now();
					match_worker_holds_locked(sample);
				}
#endif
				gui_frame_locked = true;
			}
#if PERF_TRACE_VERBOSE
			if (sample) copy_start = perf_trace_now();
#endif
			for (int row = r.top; row < r.bottom; ++row) {
				memcpy(gui_buffer + (row * PANEL_WIDTH + r.left) * sizeof(*pixels),
				       pixels + (row - r.y) * src_w + (r.left - r.x),
				       (r.right - r.left) * sizeof(*pixels));
			}
#if PERF_TRACE_VERBOSE
			if (sample) {
				monitor_trace_add_duration(&sample->copy, copy_start, perf_trace_now());
				++sample->copied_strips;
				sample->copied_pixels += (r.right - r.left) * (r.bottom - r.top);
			}
#endif
		}
	}
	if (lv_disp_flush_is_last(drv)) {
		if (gui_frame_locked) {
			unsigned long long elapsed;
			bool first = advance_layout_frame(FRAME_WAIT_FLUSH, FRAME_WAIT_FLIP, &elapsed);
			gui_frame_locked = false;
			ak_thread_mutex_unlock(&gui_buffer_mutex);
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_USAGE
			if (first && monitor_exit_trace_pending())
				monitor_exit_usage_mark(MON_EXIT_FLUSH, frame_flush);
#endif
#if PERF_TRACE_VERBOSE
			if (first)
				printf("[PERF] lvgl first flush after goto_layout: +%llu ms\n", elapsed);
#else
			(void)first;
#endif
		}
		screen_force_refresh();
	}
#if PERF_TRACE_VERBOSE
	perf_trace_stamp ready_start;
	if (sample) ready_start = perf_trace_now();
#endif
	lv_disp_flush_ready(drv);
#if PERF_TRACE_VERBOSE
	if (sample) {
		monitor_trace_add_duration(&sample->ready, ready_start, perf_trace_now());
#if LV_COLOR_SCREEN_TRANSP
		if (drv && drv->screen_transp && drv->buffer && drv->buffer->buf_act) {
			/* The HAL clears the entire active draw buffer using a size_t byte count. */
			size_t bytes = (size_t)((uint64_t)drv->buffer->size * sizeof(lv_color32_t));
			if (bytes > ULLONG_MAX - sample->cleared_bytes)
				sample->cleared_bytes = ULLONG_MAX;
			else
				sample->cleared_bytes += bytes;
		}
#endif
	}
#endif
}

void disp_mark_layout_switched(unsigned long long enter_done_ms)
{
#if PERF_TRACE_VERBOSE
	trace_before_flush = monitor_exit_trace_pending();
	if (trace_before_flush) {
		frame_enter = perf_trace_now();
#if PERF_TRACE_EXIT_USAGE
		monitor_exit_usage_mark(MON_EXIT_FRAME_ENTER, frame_enter);
#endif
		frame_render = missing_stamp;
	}
#endif
	ak_thread_mutex_lock(&layout_frame_mutex);
	layout_enter_done_ms = enter_done_ms;
	layout_frame_phase = FRAME_WAIT_FLUSH;
	first_flip_mono_us = first_flip_real_us = -1;
#if PERF_TRACE_VERBOSE
	have_submission = false;
	widgets_phase = FRAME_IDLE;
	atomic_store_explicit(&trace_widgets_put, false, memory_order_relaxed);
	atomic_store_explicit(&trace_until_flip, trace_before_flush, memory_order_relaxed);
#endif
	ak_thread_mutex_unlock(&layout_frame_mutex);
}

bool disp_layout_first_flip_done(void)
{
	ak_thread_mutex_lock(&layout_frame_mutex);
	bool presented = layout_frame_phase == FRAME_PRESENTED;
	ak_thread_mutex_unlock(&layout_frame_mutex);
	return presented;
}

int64_t disp_layout_first_flip_us(clockid_t clock_id)
{
	ak_thread_mutex_lock(&layout_frame_mutex);
	int64_t stamp = clock_id == CLOCK_MONOTONIC ? first_flip_mono_us : first_flip_real_us;
	ak_thread_mutex_unlock(&layout_frame_mutex);
	return stamp;
}

/* A successful PUT can precede the RGB update IRQ. Only this thread submits
 * flips, so a superseding layout cannot reach FRAME_PRESENTED during the query.
 * The UI may mark/flush it meanwhile; in that case discard the old completion. */
static void check_first_scanout(void)
{
	if (!scanout_pending)
		return;
	unsigned long busy = 0;
	if (ioctl(fbfd, FBIOGET_CUS_LCDBUSY, &busy) < 0) {
		if (errno != ENOTTY)
			return;
		/* Older framebuffers expose only the successful PUT. */
	} else if (busy) {
		return;
	}
	int64_t mono = clock_us(CLOCK_MONOTONIC), real = clock_us(CLOCK_REALTIME);
	if (mono < 0 || real < 0)
		return;
	ak_thread_mutex_lock(&layout_frame_mutex);
	if (layout_frame_phase == FRAME_PRESENTED) {
		first_flip_mono_us = mono;
		first_flip_real_us = real;
	}
	ak_thread_mutex_unlock(&layout_frame_mutex);
	scanout_pending = false;
}

void gui_raw_clear(void)
{
	ak_thread_mutex_lock(&gui_buffer_mutex);
	if (gui_buffer)
		memset(gui_buffer, 0, PANEL_PIXELS * sizeof(lv_color_t));
	ak_thread_mutex_unlock(&gui_buffer_mutex);
}

static bool refresh_frame(void)
{
	struct fb_var_screeninfo var;
#if PERF_TRACE_VERBOSE
	/* The worker can enter before navigation and acquire GUI after the
	 * first flush. Its start is then unavailable, but its PUT is timed. */
	worker_attempt.start = atomic_load_explicit(&trace_until_flip, memory_order_relaxed)
		? perf_trace_now() : missing_stamp;
#endif
	ak_thread_mutex_lock(&gui_buffer_mutex);
#if PERF_TRACE_VERBOSE
	bool trace = atomic_load_explicit(&trace_until_flip, memory_order_relaxed);
	unsigned watch = atomic_load_explicit(&worker_watch, memory_order_relaxed);
	perf_trace_stamp held = (trace || (watch & 1u)) ? perf_trace_now() : missing_stamp;
	if (trace) worker_attempt.gui_locked = held;
#endif
	ak_thread_mutex_lock(&composition_mutex);
#if PERF_TRACE_VERBOSE
	if (trace) {
		worker_attempt.composition_locked = perf_trace_now();
#if PERF_TRACE_EXIT_USAGE
		monitor_usage_capture(&worker_attempt.prepare_begin, worker_attempt.composition_locked);
#endif
	}
#endif
	bool ok = ioctl(fbfd, FBIOGET_VSCREENINFO, &var) == 0 && var.reserved[0] <= 1;
	if (ok) {
		var.reserved[0] ^= 1;
		int offset = var.reserved[0] * FB_PAGE_BYTES;
		struct ak_tde_layer fb = full_layer(GP_FORMAT_RGB888, fb_phys + offset, PANEL_WIDTH, PANEL_HEIGHT);
		ok = bg_flush_to_fb(fb) && gui_flush_to_fb(fb, fbp + offset);
		if (ok) {
			/* An earlier first frame may have reached the panel during composition.
			 * Read its completion before PUT sets the driver's busy bit again. */
			check_first_scanout();
#if PERF_TRACE_VERBOSE
			if (trace) {
#if PERF_TRACE_EXIT_USAGE
				monitor_usage_capture(&worker_attempt.prepare_end, perf_trace_now());
#endif
				worker_attempt.put = perf_trace_now();
			}
#endif
			ok = ioctl(fbfd, FBIOPUT_VSCREENINFO, &var) == 0;
#if PERF_TRACE_VERBOSE
			if (ok && (trace || atomic_load_explicit(&trace_widgets_put, memory_order_relaxed)))
				worker_attempt.submitted = perf_trace_now();
#endif
		}
	}
	unsigned long long elapsed;
	bool first = ok && advance_layout_frame(FRAME_WAIT_FLIP, FRAME_PRESENTED, &elapsed);
	ak_thread_mutex_unlock(&composition_mutex);
#if PERF_TRACE_VERBOSE
	finish_worker_hold_locked(watch, held);
#endif
	ak_thread_mutex_unlock(&gui_buffer_mutex);
	if (first) {
		scanout_pending = true;
		check_first_scanout();
#if PERF_TRACE_VERBOSE
		printf("[PERF] fb first flip after goto_layout: +%llu ms\n", elapsed);
#endif
	}
	return ok;
}

static void *platform_refresh_screen_task(void *arg)
{
	(void)arg;
	for (;;) {
		check_first_scanout();
		int rc = scanout_pending ? sem_trywait(&lv_fb_sem_t) : sem_wait(&lv_fb_sem_t);
		if (rc != 0) {
			if (errno == EINTR) continue;
			if (errno == EAGAIN) {
				/* A static page may never post another refresh. */
				usleep(1000);
				continue;
			}
			break;
		}
#if PERF_TRACE_VERBOSE
		worker_attempt.woke = atomic_load_explicit(&trace_until_flip, memory_order_relaxed)
			? perf_trace_now() : missing_stamp;
#endif
		ak_thread_mutex_lock(&composition_mutex);
		bool stop = refresh_stop;
		ak_thread_mutex_unlock(&composition_mutex);
		if (stop)
			break;
		refresh_frame();
		/* Keep the normal 10 ms gap between draws. Observe a pending first
		 * update during that gap, before a new-page tap can queue for long. */
		for (int remaining_ms = 10; remaining_ms > 0;) {
			int sleep_ms = scanout_pending ? 1 : remaining_ms;
			usleep(sleep_ms * 1000);
			remaining_ms -= sleep_ms;
			check_first_scanout();
		}
	}
	return NULL;
}

void screen_capture(void)
{
	static unsigned int capture;
	char path[48];
	snprintf(path, sizeof(path), "/mnt/tf/%u.rgb", capture++);
	FILE *fp = fopen(path, "wb");
	if (!fp)
		return;
	ak_thread_mutex_lock(&composition_mutex);
	struct fb_var_screeninfo var;
	if (ioctl(fbfd, FBIOGET_VSCREENINFO, &var) == 0 && var.reserved[0] <= 1)
		fwrite(fbp + var.reserved[0] * FB_PAGE_BYTES, 1, FB_PAGE_BYTES, fp);
	ak_thread_mutex_unlock(&composition_mutex);
	fclose(fp);
	system("sync");
}

void screen_force_refresh(void)
{
	int value;
	if (sem_getvalue(&lv_fb_sem_t, &value) == 0 && value == 0)
		sem_post(&lv_fb_sem_t);
}
