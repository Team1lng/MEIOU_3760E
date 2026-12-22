/**
 * @file lv_png.c
 *
 */

/*********************
 *      INCLUDES
 *********************/
#if defined(LV_LVGL_H_INCLUDE_SIMPLE)
#include "lvgl.h"
#include "../../lvgl/src/lv_misc/lv_ll.h"
#include "../../lvgl/src/lv_misc/lv_gc.h"

#else
#include "lvgl/lvgl.h"
#endif

#include "lv_png.h"
#include "lodepng.h"
#include "../../lv_drivers/monitor_button_draw_trace.h"
#include <stdlib.h>
#include <stdio.h>
#include <string.h>

/*********************
 *      DEFINES
 *********************/
static const unsigned char *png_bin_base = NULL;
static unsigned int png_bin_size = 0;
/**********************
 *      TYPEDEFS
 **********************/

/**********************
 *  STATIC PROTOTYPES
 **********************/
static lv_res_t decoder_info(struct _lv_img_decoder *decoder, const void *src, lv_img_header_t *header);
static lv_res_t decoder_open(lv_img_decoder_t *dec, lv_img_decoder_dsc_t *dsc);
static void decoder_close(lv_img_decoder_t *dec, lv_img_decoder_dsc_t *dsc);
static void convert_color_depth(uint8_t *img, uint32_t px_cnt);
static uint32_t png_read_be32(const unsigned char *data);
static bool png_pixel_bytes(uint32_t width, uint32_t height, uint32_t *bytes);

/**********************
 *  STATIC VARIABLES
 **********************/

/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/

/**
 * Register the PNG decoder functions in LittlevGL
 */
void lv_png_init(const unsigned char *rom_bin, unsigned int size)
{
	_lv_ll_init(&LV_GC_ROOT(_lv_img_defoder_ll), sizeof(lv_img_decoder_t));

	lv_img_decoder_t *dec = lv_img_decoder_create();
	lv_img_decoder_set_info_cb(dec, decoder_info);
	lv_img_decoder_set_open_cb(dec, decoder_open);
	lv_img_decoder_set_close_cb(dec, decoder_close);

	png_bin_base = rom_bin;
	png_bin_size = size;
}

/**********************
 *   STATIC FUNCTIONS
 **********************/

/**
 * Get info about a PNG image
 * @param src can be file name or pointer to a C array
 * @param header store the info here
 * @return LV_RES_OK: no error; LV_RES_INV: can't get the info
 */
static lv_res_t decoder_info(struct _lv_img_decoder *decoder, const void *src, lv_img_header_t *header)
{
#if PERF_TRACE_VERBOSE
	struct monitor_header_query *query = monitor_header_png(decoder, src, header, decoder_info);
#endif
	(void)decoder; /*Unused*/
	if (src == NULL || header == NULL)
		return LV_RES_INV;
	const rom_bin_info *png_info = src;
	uint32_t width;
	uint32_t height;

	if (png_info->type == 0)
	{
		/*Check the entire resource before reading the 33-byte PNG/IHDR header.
		 * Subtract only after checking the offset, avoiding wraparound on short ROMs.*/
		if (png_bin_base == NULL || png_info->offset > png_bin_size ||
			png_info->size > png_bin_size - png_info->offset || png_info->size < 33)
		{
			return LV_RES_INV;
		}
		const unsigned char *png_data = png_bin_base + png_info->offset;
		static const unsigned char signature[8] = {137, 80, 78, 71, 13, 10, 26, 10};
		MONITOR_HEADER_PHASE(query, HEADER_SIGNATURE);
		if (memcmp(png_data, signature, sizeof(signature)) != 0)
			return LV_RES_INV;
		MONITOR_HEADER_PHASE(query, HEADER_IHDR);
		if (png_read_be32(png_data + 8) != 13 || memcmp(png_data + 12, "IHDR", 4) != 0)
			return LV_RES_INV;

		/*Read all 32 bits before assigning the 11-bit LVGL header fields.*/
		width = png_read_be32(png_data + 16);
		height = png_read_be32(png_data + 20);
		MONITOR_HEADER_PHASE(query, HEADER_VALIDATE);
		uint32_t bytes;
		if (width > LV_HOR_RES_MAX || height > LV_VER_RES_MAX ||
			width > 0x7FFU || height > 0x7FFU || !png_pixel_bytes(width, height, &bytes))
			return LV_RES_INV;
	}
	else if (png_info->type == 1)
	{
		width = png_info->size & 0xFFFU;
		height = (png_info->size >> 12) & 0xFFFU;
		if (png_info->offset == 0 || png_info->size > 0xFFFFFFUL ||
			width == 0 || height == 0 || width > 0x7FFU || height > 0x7FFU)
			return LV_RES_INV;
	}
	else
		return LV_RES_INV;

	_lv_memset_00(header, sizeof(*header));
	header->cf = png_info->type == 0 ? LV_IMG_CF_RAW_ALPHA : LV_IMG_CF_RAW;
	header->w = width;
	header->h = height;
#if PERF_TRACE_VERBOSE
	/* Only a validated ROM/RAW descriptor can supply resource metadata. */
	struct monitor_image_scope *scope = monitor_button_image_scope_current();
	if (scope && scope->timing && scope->cache_seen && scope->src == src && !scope->timing->has_resource)
		monitor_button_image_resource(scope->timing, png_info->type, png_info->offset, png_info->size, width, height);
#endif
	//	printf("decode start %dx%d\n",header->w,header->h);
	MONITOR_HEADER_PHASE(query, HEADER_RETURN);
	return LV_RES_OK;
#if 0	
     lv_img_src_t src_type = lv_img_src_get_type(src);          /*Get the source type*/

     /*If it's a PNG file...*/
     if(src_type == LV_IMG_SRC_FILE)
	 {
         const char * fn = src;
         if(!strcmp(&fn[strlen(fn) - 3], "png"))
		 {              /*Check the extension*/

             /* Read the width and height from the file. They have a constant location:
              * [16..23]: width
              * [24..27]: height
              */
             uint32_t size[2];
#if LV_PNG_USE_LV_FILESYSTEM
             lv_fs_file_t f;
             lv_fs_res_t res = lv_fs_open(&f, fn, LV_FS_MODE_RD);
             if(res != LV_FS_RES_OK) return LV_RES_INV;
             lv_fs_seek(&f, 16, LV_FS_SEEK_SET);
             uint32_t rn;
             lv_fs_read(&f, &size, 8, &rn);
             if(rn != 8) return LV_RES_INV;
             lv_fs_close(&f);
#else
             FILE* file;
             file = fopen(fn, "rb" );
             if(!file) return LV_RES_INV;
             fseek(file, 16, SEEK_SET);
             size_t rn = fread(size, 1 , 8, file);
             fclose(file);
             if(rn != 8) return LV_RES_INV;
#endif
             /*Save the data in the header*/
             header->always_zero = 0;
             header->cf = LV_IMG_CF_RAW_ALPHA;
             /*The width and height are stored in Big endian format so convert them to little endian*/
             header->w = (lv_coord_t) ((size[0] & 0xff000000) >> 24) +  ((size[0] & 0x00ff0000) >> 8);
             header->h = (lv_coord_t) ((size[1] & 0xff000000) >> 24) +  ((size[1] & 0x00ff0000) >> 8);

             return LV_RES_OK;
         }
     }
     /*If it's a PNG file in a  C array...*/
     else if(src_type == LV_IMG_SRC_VARIABLE)
	 {
         const lv_img_dsc_t * img_dsc = src;
         header->always_zero = 0;
         header->cf = img_dsc->header.cf;       /*Save the color format*/
         header->w = img_dsc->header.w;         /*Save the color width*/
         header->h = img_dsc->header.h;         /*Save the color height*/
         return LV_RES_OK;
     }
     return LV_RES_INV;         /*If didn't succeeded earlier then it's an error*/
#endif
}

/**
 * Open a PNG image and return the decided image
 * @param src can be file name or pointer to a C array
 * @param style style of the image object (unused now but certain formats might use it)
 * @return pointer to the decoded image or  `LV_IMG_DECODER_OPEN_FAIL` if failed
 */
static int png_decode_count = 0;
static lv_res_t decoder_open(lv_img_decoder_t *decoder, lv_img_decoder_dsc_t *dsc)
{
	uint32_t error; /*For the return values of PNG decoder functions*/

	if (dsc->img_data)
	{
		return LV_RES_OK;
	}
	dsc->cache_bytes = 0;
	lv_img_header_t header;
	if (decoder_info(decoder, dsc->src, &header) != LV_RES_OK ||
		header.w != dsc->header.w || header.h != dsc->header.h || header.cf != dsc->header.cf)
		return LV_RES_INV;
	const rom_bin_info *png_info = dsc->src;

	if (png_info->type == 0)
	{
		uint32_t bytes;
		if (!png_pixel_bytes(header.w, header.h, &bytes) || bytes > (uint64_t)LV_IMG_CACHE_MAX_BYTES)
			return LV_RES_INV;
		const unsigned char *png_data = (png_bin_base + png_info->offset);
		size_t png_data_size = png_info->size;

		uint32_t png_width;
		uint32_t png_height;
		uint8_t *img_data = NULL;
#if PERF_TRACE_VERBOSE
		struct monitor_image_scope *scope = monitor_button_image_scope_current();
		struct monitor_image_timing *trace = scope && scope->decoder == dsc ? scope->timing : NULL;
		perf_trace_stamp started;
		if (trace) started = perf_trace_now();
#endif
		error = lodepng_decode32(&img_data, &png_width, &png_height, png_data, png_data_size);
#if PERF_TRACE_VERBOSE
		if (trace) {
			monitor_trace_add_duration(&trace->decode, started, perf_trace_now());
			trace->decode_n++;
		}
#endif
		if (error || img_data == NULL || png_width != header.w || png_height != header.h)
		{
			/*lodepng can return an allocated partial output on failure.*/
			free(img_data);
			if (error)
				printf("error %u: %s\n", error, lodepng_error_text(error));
			return LV_RES_INV;
		}
		//	printf("%s:%d decode ing. %dx%d \n",__func__,__LINE__,png_width,png_height);
		/*Convert the image to the system's color depth*/
#if PERF_TRACE_VERBOSE
		if (trace) started = perf_trace_now();
#endif
		convert_color_depth(img_data, png_width * png_height);
#if PERF_TRACE_VERBOSE
		if (trace) {
			monitor_trace_add_duration(&trace->convert, started, perf_trace_now());
			trace->convert_n++;
		}
#endif
		dsc->img_data = img_data;
		/*Conversion shrinks the used pixel format in place, not the allocation.*/
		dsc->cache_bytes = bytes;
	}
	else if (png_info->type == 1)
	{
		dsc->img_data = ((unsigned char *)png_info->offset);
	}
	png_decode_count++;
	// printf("decode png :%d type:%d\n", png_decode_count, png_info->type);
	return LV_RES_OK; /*Return with its pointer*/
#if 0

    uint8_t * img_data = NULL;

    /*If it's a PNG file...*/
    if(dsc->src_type == LV_IMG_SRC_FILE) {
        const char * fn = dsc->src;

        if(!strcmp(&fn[strlen(fn) - 3], "png")) {              /*Check the extension*/

            /*Load the PNG file into buffer. It's still compressed (not decoded)*/
            unsigned char * png_data;      /*Pointer to the loaded data. Same as the original file just loaded into the RAM*/
            size_t png_data_size;          /*Size of `png_data` in bytes*/

            error = lodepng_load_file(&png_data, &png_data_size, fn);   /*Load the file*/
            if(error) {
                printf("error %u: %s\n", error, lodepng_error_text(error));
                return LV_RES_INV;
            }

            /*Decode the PNG image*/
            uint32_t png_width;             /*Will be the width of the decoded image*/
            uint32_t png_height;            /*Will be the width of the decoded image*/

            /*Decode the loaded image in ARGB8888 */
            error = lodepng_decode32(&img_data, &png_width, &png_height, png_data, png_data_size);
            free(png_data); /*Free the loaded file*/
            if(error) {
                printf("error %u: %s\n", error, lodepng_error_text(error));
                return LV_RES_INV;
            }

            /*Convert the image to the system's color depth*/
            convert_color_depth(img_data,  png_width * png_height);
            dsc->img_data = img_data;
            return LV_RES_OK;     /*The image is fully decoded. Return with its pointer*/
        }
    }
    /*If it's a PNG file in a  C array...*/
    else if(dsc->src_type == LV_IMG_SRC_VARIABLE) {
        const lv_img_dsc_t * img_dsc = dsc->src;
        uint32_t png_width;             /*No used, just required by he decoder*/
        uint32_t png_height;            /*No used, just required by he decoder*/

        /*Decode the image in ARGB8888 */
        error = lodepng_decode32(&img_data, &png_width, &png_height, img_dsc->data, img_dsc->data_size);

        if(error) {
            return LV_RES_INV;
        }

        /*Convert the image to the system's color depth*/
        convert_color_depth(img_data,  png_width * png_height);

        dsc->img_data = img_data;
        return LV_RES_OK;     /*Return with its pointer*/
    }

    return LV_RES_INV;    /*If not returned earlier then it failed*/
#endif
}

/**
 * Free the allocated resources
 */
static void decoder_close(lv_img_decoder_t *decoder, lv_img_decoder_dsc_t *dsc)
{
	(void)decoder; /*Unused*/
	if (dsc->img_data)
	{
		if (dsc->cache_bytes != 0)
		{
			free((uint8_t *)dsc->img_data);
		}
		dsc->img_data = NULL;
		png_decode_count--;
	}
	dsc->cache_bytes = 0;
}

static uint32_t png_read_be32(const unsigned char *data)
{
	return ((uint32_t)data[0] << 24) | ((uint32_t)data[1] << 16) |
		((uint32_t)data[2] << 8) | data[3];
}

static bool png_pixel_bytes(uint32_t width, uint32_t height, uint32_t *bytes)
{
	if (width == 0 || height == 0 || width > UINT32_MAX / 4U / height)
		return false;
	*bytes = width * height * 4U;
	return true;
}

/**
 * If the display is not in 32 bit format (ARGB888) then covert the image to the current color depth
 * @param img the ARGB888 image
 * @param px_cnt number of pixels in `img`
 */
static void convert_color_depth(uint8_t *img, uint32_t px_cnt)
{
#if LV_COLOR_DEPTH == 32
	lv_color32_t *img_argb = (lv_color32_t *)img;
	lv_color_t c;
	lv_color_t *img_c = (lv_color_t *)img;
	uint32_t i;
	for (i = 0; i < px_cnt; i++)
	{
		c = lv_color_make(img_argb[i].ch.red, img_argb[i].ch.green, img_argb[i].ch.blue);
		img_c[i].ch.red = c.ch.blue;
		img_c[i].ch.blue = c.ch.red;
	}
#elif LV_COLOR_DEPTH == 16
	lv_color32_t *img_argb = (lv_color32_t *)img;
	lv_color_t c;
	uint32_t i;
	for (i = 0; i < px_cnt; i++)
	{
		c = lv_color_make(img_argb[i].ch.blue, img_argb[i].ch.green, img_argb[i].ch.red);
		img[i * 3 + 2] = img_argb[i].ch.alpha;
		img[i * 3 + 1] = c.full >> 8;
		img[i * 3 + 0] = c.full & 0xFF;
	}
#elif LV_COLOR_DEPTH == 8
	lv_color32_t *img_argb = (lv_color32_t *)img;
	lv_color_t c;
	uint32_t i;
	for (i = 0; i < px_cnt; i++)
	{
		c = lv_color_make(img_argb[i].red, img_argb[i].green, img_argb[i].blue);
		img[i * 2 + 1] = img_argb[i].alpha;
		img[i * 2 + 0] = c.full
	}
#endif
}
