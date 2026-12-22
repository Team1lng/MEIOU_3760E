#ifndef MEIOU_VIDEO_RAW_H
#define MEIOU_VIDEO_RAW_H

#include <stdbool.h>
#include "../../include/anyka/ak_common_graphics.h"

void video_raw_color_rect(int color, int x, int y, int w, int h);

/* Fill a rectangle in a screen-sized, tightly packed YUV420P or YUV420SP surface. */
bool video_yuv420_fill(unsigned char *pixels, enum ak_gp_format format, unsigned int color,
		int x, int y, int w, int h);

void video_raw_clear(void);

void video_raw_init(void);

bool video_raw_lcd_push(unsigned char *addres, unsigned long phy, int width, int height, int pixel_width, int pixel_height, AK_GP_FORMAT format);

struct ak_vdec_frame;
/* Only an entire, pitched YUV420SP decoder output is accepted for display. */
bool video_raw_frame_valid(const struct ak_vdec_frame *frame);
bool video_raw_push_frame(const struct ak_vdec_frame *frame);

// bool video_raw_push(unsigned char* addres,unsigned long phy,int width,int height);

unsigned char *video_raw_lcd_get(unsigned long long *timestamp);

/* Hold a successfully acquired frame across its synchronous hardware read.
 * A NULL return leaves the lock free. Each successful acquire needs one release. */
unsigned char *video_raw_acquire(void);
/* Capture consumers require a completed video frame, even when a cleared
 * surface is available for the display. Uses the same release function. */
unsigned char *video_raw_acquire_frame(void);
void video_raw_release(void);

void video_raw_release_all(void);

#endif
