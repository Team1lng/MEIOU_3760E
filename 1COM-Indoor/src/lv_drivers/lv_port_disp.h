/**
 * @file lv_port_disp_templ.h
 *
 */

/*Copy this file as "lv_port_disp.h" and set this value to "1" to enable content*/
#if 1

#ifndef LV_PORT_DISP_TEMPL_H
#define LV_PORT_DISP_TEMPL_H

#ifdef __cplusplus
extern "C"
{
#endif

/*********************
 *      INCLUDES
 *********************/
#include "../lvgl/lvgl.h"
#include <time.h>

	/*********************
	 *      DEFINES
	 *********************/

	/**********************
	 *      TYPEDEFS
	 **********************/

	/**********************
	 * GLOBAL PROTOTYPES
	 **********************/

	/**********************
	 *      MACROS
	 **********************/
	extern bool lv_port_disp_init(void);
	/* True after the current layout's completed GUI flush is flipped to the panel. */
	extern bool disp_layout_first_flip_done(void);
	/* evdev uses monotonic timestamps when available, realtime on older kernels.
	 * 0 before navigation begins, -1 while the new layout is not yet visible. */
	extern int64_t disp_layout_first_flip_us(clockid_t clock_id);

	extern void gui_draw_area_set(const lv_area_t *area_t, int count);

	extern void fb_background_enable(bool en);

	extern void fb_video_mode_enable(bool en);

	extern bool is_fb_video_mode_enable(void);
	
	extern bool system_bg_loading(rom_bin_info *info,bool extern_src);

	struct ak_vdec_frame;
	extern bool system_bg_draw_frame(const struct ak_vdec_frame *frame, int x, int y, int w, int h);

	extern bool system_bg_fill_color(unsigned int color, int x, int y, int w, int h);

	extern void system_bg_enable_set(bool en);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /*LV_PORT_DISP_TEMPL_H*/

#endif /*Disable/Enable content*/
