/**
 * @file lv_img_cache.c
 *
 */

/*********************
 *      INCLUDES
 *********************/
#include "../lv_misc/lv_debug.h"
#include "lv_img_cache.h"
#include "lv_img_decoder.h"
#include "lv_draw_img.h"
#include "../lv_hal/lv_hal_tick.h"
#include "../lv_misc/lv_gc.h"
#include "../lv_widgets/lv_img.h"
#if PERF_TRACE_VERBOSE
#include "../../../lv_drivers/monitor_button_draw_trace.h"
#endif
/*********************
 *      DEFINES
 *********************/
/*Decrement life with this value on every open*/
#define LV_IMG_CACHE_AGING 1

/*Boost life by this factor (multiply time_to_open with this value)*/
#define LV_IMG_CACHE_LIFE_GAIN 1

/*Don't let life to be greater than this limit because it would require a lot of time to
 * "die" from very high values */
#define LV_IMG_CACHE_LIFE_LIMIT 1000

/**********************
 *      TYPEDEFS
 **********************/

/**********************
 *  STATIC PROTOTYPES
 **********************/
static bool lv_img_cache_match(const void *src1, const void *src2);
static void lv_img_cache_close_entry(lv_img_cache_entry_t *entry);
static bool lv_img_cache_estimate(const void *src, uint32_t *bytes);
static bool lv_img_cache_make_room(uint32_t bytes, const lv_img_cache_entry_t *reserved);

#if LV_IMG_CACHE_DEF_SIZE == 0
static lv_img_cache_entry_t cache_temp;
#endif

/**********************
 *  STATIC VARIABLES
 **********************/
#if LV_IMG_CACHE_DEF_SIZE
static uint16_t entry_cnt;
#endif

/**********************
 *      MACROS
 **********************/

/**********************
 *   GLOBAL FUNCTIONS
 **********************/

#if LV_USE_PATTERN && LV_IMG_CACHE_DEF_SIZE
bool _lv_img_cache_peek_rom_header(const void *src, lv_color_t color, lv_img_header_t *header)
{
	const rom_bin_info *wanted = src;
	if (header == NULL || lv_img_src_get_type(src) != LV_IMG_SRC_FILE || wanted->type != 0)
		return false;

	const lv_img_cache_entry_t *cache = LV_GC_ROOT(_lv_img_cache_array);
	if (!cache)
		return false;
	for (uint16_t i = 0; i < entry_cnt; ++i) {
		const lv_img_decoder_dsc_t *dsc = &cache[i].dec_dsc;
		if (!dsc->src || dsc->color.full != color.full)
			continue;
		/* Paint chooses the first color/offset match. Only FILE entries own
		 * a rom_bin_info copy we can safely inspect for that decision. */
		if (dsc->src_type != LV_IMG_SRC_FILE)
			return false;
		if (!lv_img_cache_match(src, dsc->src))
			continue;
		const rom_bin_info *stored = dsc->src;
		if (stored->name != wanted->name || stored->type != wanted->type || stored->size != wanted->size ||
		    !dsc->decoder || !dsc->img_data || dsc->error_msg || !dsc->cache_bytes ||
		    dsc->header.cf != LV_IMG_CF_RAW_ALPHA || !dsc->header.w || !dsc->header.h)
			return false;
		*header = dsc->header;
		return true;
	}
	return false;
}
#endif

/**
 * Open an image using the image decoder interface and cache it.
 * The image will be left open meaning if the image decoder open callback allocated memory then it will remain.
 * The image is closed if a new image is opened and the new image takes its place in the cache.
 * @param src source of the image. Path to file or pointer to an `lv_img_dsc_t` variable
 * @param color color The color of the image with `LV_IMG_CF_ALPHA_...`
 * @return pointer to the cache entry or NULL if can open the image
 */
lv_img_cache_entry_t *_lv_img_cache_open(const void *src, lv_color_t color)
{
#if PERF_TRACE_VERBOSE
	struct monitor_image_scope *scope = monitor_button_image_scope_current();
	struct monitor_image_timing *trace = scope && scope->src == src && !scope->cache_seen ? scope->timing : NULL;
	if (trace) scope->cache_seen = true;
#endif
	/*Is the image cached?*/
	lv_img_cache_entry_t *cached_src = NULL;
	if (src == NULL)
		return NULL;

#if LV_IMG_CACHE_DEF_SIZE
	if (entry_cnt == 0)
	{
		LV_LOG_WARN("lv_img_cache_open: the cache size is 0");
		return NULL;
	}

	lv_img_cache_entry_t *cache = LV_GC_ROOT(_lv_img_cache_array);

	/*Decrement all lifes. Make the entries older*/
	uint16_t i;
	for (i = 0; i < entry_cnt; i++)
	{
		if (cache[i].life > INT32_MIN + LV_IMG_CACHE_AGING)
		{
			cache[i].life -= LV_IMG_CACHE_AGING;
		}
	}

	for (i = 0; i < entry_cnt; i++)
	{
		if (color.full == cache[i].dec_dsc.color.full && lv_img_cache_match(src, cache[i].dec_dsc.src))
		{
			/* If opened increment its life.
			 * Image difficult to open should live longer to keep avoid frequent their recaching.
			 * Therefore increase `life` with `time_to_open`*/
			cached_src = &cache[i];
			int64_t life = (int64_t)cached_src->life +
				(int64_t)cached_src->dec_dsc.time_to_open * LV_IMG_CACHE_LIFE_GAIN;
			cached_src->life = life > LV_IMG_CACHE_LIFE_LIMIT ? LV_IMG_CACHE_LIFE_LIMIT : (int32_t)life;
			LV_LOG_TRACE("image draw: image found in the cache");
#if PERF_TRACE_VERBOSE
			if (trace) {
				trace->hits++;
				const lv_img_decoder_dsc_t *dsc = &cached_src->dec_dsc;
				/* The file-source decoder owns a complete rom_bin_info copy. */
				if (dsc->src_type == LV_IMG_SRC_FILE) {
					const rom_bin_info *info = dsc->src;
					if ((info->type == 0 && dsc->header.cf == LV_IMG_CF_RAW_ALPHA) ||
					    (info->type == 1 && dsc->header.cf == LV_IMG_CF_RAW))
						monitor_button_image_resource(trace, info->type, info->offset, info->size,
									      dsc->header.w, dsc->header.h);
				}
			}
#endif
			break;
		}
	}

	/*The image is not cached then cache it now*/
	if (cached_src)
		return cached_src;
#if PERF_TRACE_VERBOSE
	if (trace) trace->misses++;
#endif
#elif PERF_TRACE_VERBOSE
	if (trace) trace->bypasses++;
#endif

	/*This fork uses rom_bin_info sources. PNG info validates the full IHDR before
	 * its dimensions are used to reserve the decode32 allocation (four bytes/pixel).*/
	uint32_t estimated_bytes;
	if (!lv_img_cache_estimate(src, &estimated_bytes) ||
		estimated_bytes > (uint64_t)LV_IMG_CACHE_MAX_BYTES)
	{
		LV_LOG_WARN("Image draw: invalid image or pixel allocation exceeds cache budget");
		return NULL;
	}

#if LV_IMG_CACHE_DEF_SIZE
	/*Find an entry to reuse. Select the entry with the least life*/
	cached_src = &cache[0];
	for (i = 1; i < entry_cnt; i++)
	{
		if (cache[i].life < cached_src->life)
		{
			cached_src = &cache[i];
		}
	}

#else
	cached_src = &cache_temp;
#endif
	lv_img_cache_close_entry(cached_src);
	/*Release low-priority pixels before the decoder allocates the new output.*/
	if (!lv_img_cache_make_room(estimated_bytes, cached_src))
		return NULL;

	/*Open the image and measure the time to open*/
	uint32_t t_start = lv_tick_get();

#if PERF_TRACE_VERBOSE
	/* The PNG decoder receives its own copy of the source. Bind its exact
	 * session here, and mask an enclosing session during an unrelated open. */
	const void *previous_decoder = NULL;
	if (scope) {
		previous_decoder = scope->decoder;
		scope->decoder = trace ? &cached_src->dec_dsc : NULL;
	}
#endif
	lv_res_t open_res = lv_img_decoder_open(&cached_src->dec_dsc, src, color);
#if PERF_TRACE_VERBOSE
	if (scope) scope->decoder = previous_decoder;
#endif
	if (open_res == LV_RES_INV)
	{
		LV_LOG_WARN("Image draw cannot open the image resource");
		_lv_memset_00(cached_src, sizeof(lv_img_cache_entry_t));
		cached_src->life = INT32_MIN; /*Make the empty entry very "weak" to force its use  */
		return NULL;
	}

	/*Account the owned capacity actually returned, including in-place conversion.
	 * A decoder must clean its own partial allocation when open fails.*/
	if (!lv_img_cache_make_room(cached_src->dec_dsc.cache_bytes, cached_src))
	{
		lv_img_cache_close_entry(cached_src);
		LV_LOG_WARN("Image draw: decoded pixel allocation exceeds cache budget");
		return NULL;
	}

	cached_src->life = 0;

	/*If `time_to_open` was not set in the open function set it here*/
	if (cached_src->dec_dsc.time_to_open == 0)
	{
		cached_src->dec_dsc.time_to_open = lv_tick_elaps(t_start);
	}

	if (cached_src->dec_dsc.time_to_open == 0)
		cached_src->dec_dsc.time_to_open = 1;

	return cached_src;
}

/**
 * Set the number of images to be cached.
 * More cached images mean more opened image at same time which might mean more memory usage.
 * E.g. if 20 PNG or JPG images are open in the RAM they consume memory while opened in the cache.
 * @param new_entry_cnt number of image to cache
 */
void lv_img_cache_set_size(uint16_t new_entry_cnt)
{
#if LV_IMG_CACHE_DEF_SIZE == 0
	LV_UNUSED(new_entry_cnt);
	LV_LOG_WARN("Can't change cache size because it's disabled by LV_IMG_CACHE_DEF_SIZE = 0");
#else
	if (LV_GC_ROOT(_lv_img_cache_array) != NULL)
	{
		/*Clean the cache before free it*/
		lv_img_cache_invalidate_src(NULL);
		lv_mem_free(LV_GC_ROOT(_lv_img_cache_array));
	}
	LV_GC_ROOT(_lv_img_cache_array) = NULL;
	entry_cnt = 0;
	if (new_entry_cnt == 0)
		return;

	/*Reallocate the cache*/
	LV_GC_ROOT(_lv_img_cache_array) = lv_mem_alloc(sizeof(lv_img_cache_entry_t) * new_entry_cnt);
	if (LV_GC_ROOT(_lv_img_cache_array) == NULL)
	{
		LV_LOG_WARN("Image draw: cannot allocate cache entries");
		return;
	}
	entry_cnt = new_entry_cnt;

	/*Clean the cache*/
	_lv_memset_00(LV_GC_ROOT(_lv_img_cache_array), entry_cnt * sizeof(lv_img_cache_entry_t));
	uint16_t i;
	for (i = 0; i < entry_cnt; i++)
		LV_GC_ROOT(_lv_img_cache_array)[i].life = INT32_MIN;
#endif
}

/**
 * Invalidate an image source in the cache.
 * Useful if the image source is updated therefore it needs to be cached again.
 * @param src an image source path to a file or pointer to an `lv_img_dsc_t` variable.
 */
void lv_img_cache_invalidate_src(const void *src)
{
#if LV_IMG_CACHE_DEF_SIZE
	lv_img_cache_entry_t *cache = LV_GC_ROOT(_lv_img_cache_array);

	uint16_t i;
	for (i = 0; i < entry_cnt; i++)
	{
		if (src == NULL || lv_img_cache_match(src, cache[i].dec_dsc.src))
		{
			lv_img_cache_close_entry(&cache[i]);
		}
	}
#else
	if (src == NULL || lv_img_cache_match(src, cache_temp.dec_dsc.src))
		lv_img_cache_close_entry(&cache_temp);
#endif
}

void lv_img_cache_invalidate_src_all(void)
{
	lv_img_cache_invalidate_src(NULL);
}

/**********************
 *   STATIC FUNCTIONS
 **********************/

static void lv_img_cache_close_entry(lv_img_cache_entry_t *entry)
{
	if (entry->dec_dsc.src != NULL)
		lv_img_decoder_close(&entry->dec_dsc);
	_lv_memset_00(entry, sizeof(*entry));
	entry->life = INT32_MIN;
}

static bool lv_img_cache_estimate(const void *src, uint32_t *bytes)
{
	lv_img_header_t header;
	if (lv_img_decoder_get_info((const char *)src, &header) != LV_RES_OK)
		return false;

	*bytes = 0;
	const rom_bin_info *info = src;
	if (info->type == 0)
	{
		uint32_t width = header.w;
		uint32_t height = header.h;
		if (width == 0 || height == 0 || width > UINT32_MAX / 4U / height)
			return false;
		*bytes = width * height * 4U;
	}
	return true;
}

static bool lv_img_cache_make_room(uint32_t bytes, const lv_img_cache_entry_t *reserved)
{
	if (bytes > (uint64_t)LV_IMG_CACHE_MAX_BYTES)
		return false;
#if LV_IMG_CACHE_DEF_SIZE
	lv_img_cache_entry_t *cache = LV_GC_ROOT(_lv_img_cache_array);
	uint64_t used = 0;
	uint16_t i;
	/*Derive usage from live descriptors so closing a decoder outside the cache
	 * cannot leave a stale counter. The wide sum also avoids accounting overflow.*/
	for (i = 0; i < entry_cnt; i++)
	{
		if (&cache[i] != reserved)
			used += cache[i].dec_dsc.cache_bytes;
	}
	while (used > (uint64_t)LV_IMG_CACHE_MAX_BYTES - bytes)
	{
		lv_img_cache_entry_t *victim = NULL;
		for (i = 0; i < entry_cnt; i++)
		{
			if (&cache[i] != reserved && cache[i].dec_dsc.cache_bytes != 0 &&
				(victim == NULL || cache[i].life < victim->life))
				victim = &cache[i];
		}
		if (victim == NULL)
			return false;
		used -= victim->dec_dsc.cache_bytes;
		lv_img_cache_close_entry(victim);
	}
#else
	LV_UNUSED(reserved);
#endif
	return true;
}

static bool lv_img_cache_match(const void *src1, const void *src2)
{
	if ((src1 == NULL) || (src2 == NULL))
	{
		return false;
	}

	rom_bin_info *png1_src_info = (rom_bin_info *)src1;
	rom_bin_info *png2_src_info = (rom_bin_info *)src2;
	if (png1_src_info->offset != png2_src_info->offset)
	{
		return false;
	}
	return true;
#if 0
    lv_img_src_t src_type = lv_img_src_get_type(src1);
    if(src_type == LV_IMG_SRC_VARIABLE)
        return src1 == src2;
    if(src_type != LV_IMG_SRC_FILE)
        return false;
    if(lv_img_src_get_type(src2) != LV_IMG_SRC_FILE)
        return false;
    return true;//strcmp(src1, src2) == 0;
#endif
}
