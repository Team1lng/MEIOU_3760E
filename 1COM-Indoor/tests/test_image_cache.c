/* Real cache implementation, with an allocating decoder at the codec boundary. */
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/lvgl/src/lv_draw/lv_img_cache.c"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)
#define MIB (1024U * 1024U)

lv_img_cache_entry_t *_lv_img_cache_array;

typedef struct {
    void *ptr;
    size_t size;
    int pixels;
} allocation_t;
static allocation_t allocations[128];
static size_t live_pixels, peak_pixels;
static unsigned live_allocations, pixel_allocations, pixel_frees;
static int fail_lv_alloc, fail_pixel_alloc;
static uint32_t ticks;
static unsigned char borrowed[4];
static struct {
    uint32_t width, height, cost;
    size_t capacity;
    unsigned opens, closes;
    int fail, partial;
} resources[64];

static void *tracked_alloc(size_t bytes, int pixels)
{
    if ((pixels && fail_pixel_alloc) || (!pixels && fail_lv_alloc)) {
        if (pixels) fail_pixel_alloc = 0;
        else fail_lv_alloc = 0;
        return NULL;
    }
    void *ptr = malloc(bytes ? bytes : 1);
    CHECK(ptr != NULL);
    unsigned i;
    for (i = 0; i < 128 && allocations[i].ptr; ++i) {}
    CHECK(i < 128);
    allocations[i] = (allocation_t){ptr, bytes, pixels};
    ++live_allocations;
    if (pixels) {
        ++pixel_allocations;
        live_pixels += bytes;
        if (live_pixels > peak_pixels) peak_pixels = live_pixels;
    }
    return ptr;
}

static void tracked_free(const void *ptr)
{
    if (!ptr) return;
    unsigned i;
    for (i = 0; i < 128 && allocations[i].ptr != ptr; ++i) {}
    CHECK(i < 128); /* Detect borrowed-pointer frees and repeated frees. */
    if (allocations[i].pixels) {
        CHECK(live_pixels >= allocations[i].size);
        live_pixels -= allocations[i].size;
        ++pixel_frees;
    }
    free(allocations[i].ptr);
    allocations[i].ptr = NULL;
    --live_allocations;
}

void *lv_mem_alloc(size_t size) { return tracked_alloc(size, 0); }
void lv_mem_free(const void *ptr) { tracked_free(ptr); }
uint32_t lv_tick_get(void) { return ticks; }
uint32_t lv_tick_elaps(uint32_t start) { return ticks - start; }

static unsigned resource_id(const void *src)
{
    const rom_bin_info *info = src;
    unsigned id = info->type == 1 ? 63U : (unsigned)info->offset;
    CHECK(id < 64);
    return id;
}

lv_res_t lv_img_decoder_get_info(const char *src, lv_img_header_t *header)
{
    if (!src) return LV_RES_INV;
    const rom_bin_info *info = (const rom_bin_info *)src;
    unsigned id = resource_id(src);
    memset(header, 0, sizeof(*header));
    header->cf = info->type == 1 ? LV_IMG_CF_RAW : LV_IMG_CF_RAW_ALPHA;
    header->w = resources[id].width;
    header->h = resources[id].height;
    return header->w && header->h ? LV_RES_OK : LV_RES_INV;
}

lv_res_t lv_img_decoder_open(lv_img_decoder_dsc_t *dsc, const void *src, lv_color_t color)
{
    memset(dsc, 0, sizeof(*dsc));
    unsigned id = resource_id(src);
    ++resources[id].opens;
    dsc->src = lv_mem_alloc(sizeof(rom_bin_info));
    if (!dsc->src) return LV_RES_INV;
    memcpy((void *)dsc->src, src, sizeof(rom_bin_info));
    dsc->color = color;
    dsc->time_to_open = resources[id].cost;
    lv_img_decoder_get_info(src, &dsc->header);
    if (((const rom_bin_info *)src)->type == 1) {
        dsc->img_data = borrowed;
        return LV_RES_OK;
    }
    if (!resources[id].fail || resources[id].partial)
        dsc->img_data = tracked_alloc(resources[id].capacity, 1);
    if (resources[id].fail || !dsc->img_data) {
        tracked_free(dsc->img_data);
        dsc->img_data = NULL;
        lv_mem_free(dsc->src);
        /* The real LVGL decoder frees its source on failure, too. */
        return LV_RES_INV;
    }
#if TEST_HAS_CACHE_BYTES
    dsc->cache_bytes = (uint32_t)resources[id].capacity;
#endif
    return LV_RES_OK;
}

void lv_img_decoder_close(lv_img_decoder_dsc_t *dsc)
{
    if (!dsc->src) return;
    unsigned id = resource_id(dsc->src);
    ++resources[id].closes;
    if (((const rom_bin_info *)dsc->src)->type == 0) tracked_free(dsc->img_data);
    dsc->img_data = NULL;
#if TEST_HAS_CACHE_BYTES
    dsc->cache_bytes = 0;
#endif
    lv_mem_free(dsc->src);
    dsc->src = NULL;
}

static rom_bin_info resource(unsigned id, uint32_t width, uint32_t height, uint32_t cost)
{
    CHECK(id < 63);
    resources[id].width = width;
    resources[id].height = height;
    resources[id].capacity = (size_t)width * height * 4U;
    resources[id].cost = cost;
    return (rom_bin_info){'L', 0, id, 64};
}

static lv_img_cache_entry_t *open_image(const rom_bin_info *src)
{
    lv_color_t color = {0};
    return _lv_img_cache_open(src, color);
}

static void finish(void)
{
    lv_img_cache_invalidate_src_all();
    lv_img_cache_invalidate_src(NULL);
    lv_img_cache_set_size(0);
    CHECK(live_pixels == 0);
    CHECK(pixel_allocations == pixel_frees);
    CHECK(live_allocations == 0);
}

static void test_hit(void)
{
    rom_bin_info src = resource(1, 32, 32, 17);
    rom_bin_info alias = {'L', 0, src.offset, src.size};
    lv_img_cache_entry_t *first = open_image(&src);
    CHECK(first != NULL);
    const uint8_t *pixels = first->dec_dsc.img_data;
    CHECK(open_image(&alias) == first);
    CHECK(first->dec_dsc.img_data == pixels && resources[1].opens == 1);
    CHECK(first->life == 16);
    lv_color_t other = {.full = 1};
    CHECK(_lv_img_cache_open(&alias, other) != first);
    CHECK(resources[1].opens == 2);
    lv_img_cache_invalidate_src(&alias);
    CHECK(resources[1].closes == 2 && live_pixels == 0);
    lv_img_cache_invalidate_src(&alias);
    CHECK(resources[1].closes == 2);
}

static void test_budget(void)
{
    rom_bin_info expensive = resource(1, 1024, 600, 80);
    rom_bin_info cheap = resource(2, 1024, 400, 1);
    rom_bin_info incoming = resource(3, 1024, 400, 1);
    CHECK(open_image(&expensive) != NULL);
    CHECK(open_image(&cheap) != NULL);
    CHECK(open_image(&expensive) != NULL); /* Preserve expensive decode work. */
    CHECK(open_image(&incoming) != NULL);
    CHECK(peak_pixels <= LV_IMG_CACHE_MAX_BYTES); /* Must evict before malloc. */
    CHECK(resources[1].closes == 0 && resources[2].closes == 1);
    CHECK(open_image(&expensive) != NULL && resources[1].opens == 1);
    CHECK(live_pixels == resources[1].capacity + resources[3].capacity);
}

static void test_slots(void)
{
    CHECK(LV_IMG_CACHE_DEF_SIZE == 40);
    for (unsigned i = 0; i < 40; ++i) {
        rom_bin_info src = resource(i, 16, 16, 1);
        CHECK(open_image(&src) != NULL);
    }
    CHECK(pixel_allocations == 40 && pixel_frees == 0);
    rom_bin_info extra = resource(40, 16, 16, 1);
    CHECK(open_image(&extra) != NULL);
    CHECK(pixel_allocations == 41 && pixel_frees == 1);
}

static void test_multiple_evictions(void)
{
    rom_bin_info a = resource(1, 1024, 256, 50);
    rom_bin_info b = resource(2, 1024, 256, 1);
    rom_bin_info c = resource(3, 1024, 256, 1);
    rom_bin_info large = resource(4, 1024, 600, 1);
    CHECK(open_image(&a) && open_image(&b) && open_image(&c) && open_image(&a));
    CHECK(open_image(&large) != NULL);
    CHECK(peak_pixels <= LV_IMG_CACHE_MAX_BYTES);
    CHECK(resources[1].closes == 0 && resources[2].closes == 1 && resources[3].closes == 1);
    CHECK(live_pixels == resources[1].capacity + resources[4].capacity);
}

static void test_external_close(void)
{
    rom_bin_info a = resource(1, 1024, 512, 10);
    rom_bin_info b = resource(2, 1024, 512, 10);
    rom_bin_info c = resource(3, 1024, 512, 10);
    lv_img_cache_entry_t *entry = open_image(&a);
    CHECK(entry && open_image(&b));
    lv_img_decoder_close(&entry->dec_dsc);
    CHECK(live_pixels == 2U * MIB);
    CHECK(open_image(&c) != NULL && live_pixels == 4U * MIB);
    CHECK(resources[1].closes == 1 && resources[2].closes == 0);
    CHECK(peak_pixels <= LV_IMG_CACHE_MAX_BYTES);
}

static void test_resize(void)
{
    rom_bin_info a = resource(1, 512, 512, 1);
    rom_bin_info b = resource(2, 512, 512, 1);
    CHECK(open_image(&a) && open_image(&b));
    lv_img_cache_set_size(1);
    CHECK(live_pixels == 0 && pixel_frees == 2);
    CHECK(open_image(&a) && open_image(&b));
    CHECK(live_pixels == MIB && resources[1].closes == 2);
    lv_img_cache_set_size(0);
    CHECK(live_allocations == 0 && open_image(&a) == NULL);
    fail_lv_alloc = 1;
    lv_img_cache_set_size(3);
    CHECK(open_image(&a) == NULL && live_allocations == 0);
    lv_img_cache_set_size(3);
    CHECK(open_image(&a) != NULL);
}

static void test_failure(void)
{
    rom_bin_info a = resource(1, 1024, 512, 25);
    rom_bin_info b = resource(2, 1024, 512, 1);
    rom_bin_info c = resource(3, 1024, 512, 1);
    CHECK(open_image(&a) && open_image(&b) && open_image(&a));
    resources[3].fail = resources[3].partial = 1;
    CHECK(open_image(&c) == NULL);
    CHECK(peak_pixels <= LV_IMG_CACHE_MAX_BYTES);
    CHECK(live_pixels == 2U * MIB && resources[2].closes == 1);
    resources[3].fail = resources[3].partial = 0;
    fail_pixel_alloc = 1;
    CHECK(open_image(&c) == NULL && live_pixels == 2U * MIB);
    fail_lv_alloc = 1;
    CHECK(open_image(&c) == NULL && live_pixels == 2U * MIB);
    CHECK(open_image(&c) != NULL && live_pixels == 4U * MIB);
    CHECK(open_image(&a) != NULL && resources[1].opens == 1);
}

static void test_actual_size(void)
{
    rom_bin_info a = resource(1, 16, 16, 1);
    resources[1].capacity = (size_t)LV_IMG_CACHE_MAX_BYTES + 4;
    CHECK(open_image(&a) == NULL);
    CHECK(live_pixels == 0 && resources[1].closes == 1);
    resources[1].capacity = 1024;
    CHECK(open_image(&a) != NULL);
}

static void test_life_limit(void)
{
    rom_bin_info a = resource(1, 16, 16, UINT32_MAX);
    lv_img_cache_entry_t *entry = open_image(&a);
    CHECK(entry != NULL && open_image(&a) == entry);
    CHECK(entry->life == LV_IMG_CACHE_LIFE_LIMIT);
    CHECK(open_image(&a) == entry && entry->life == LV_IMG_CACHE_LIFE_LIMIT);
}

static void test_no_cache(void)
{
    rom_bin_info a = resource(1, 32, 32, 1);
    rom_bin_info b = resource(2, 32, 32, 1);
    lv_img_cache_entry_t *entry = open_image(&a);
    CHECK(entry != NULL);
    CHECK(open_image(&b) != NULL);
    CHECK(resources[1].closes == 1 && live_pixels == 4096);
    lv_img_decoder_close(&entry->dec_dsc); /* Same cleanup as lv_draw_img.c. */
    lv_img_cache_invalidate_src(NULL);
    CHECK(pixel_allocations == pixel_frees);
    CHECK(open_image(&a) != NULL);
    lv_img_cache_invalidate_src(&a);
    CHECK(live_pixels == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    lv_img_cache_set_size(LV_IMG_CACHE_DEF_SIZE);
    if (!strcmp(argv[1], "hit")) test_hit();
    else if (!strcmp(argv[1], "budget")) test_budget();
    else if (!strcmp(argv[1], "slots")) test_slots();
    else if (!strcmp(argv[1], "multiple-evictions")) test_multiple_evictions();
    else if (!strcmp(argv[1], "external-close")) test_external_close();
    else if (!strcmp(argv[1], "resize")) test_resize();
    else if (!strcmp(argv[1], "failure")) test_failure();
    else if (!strcmp(argv[1], "actual-size")) test_actual_size();
    else if (!strcmp(argv[1], "life-limit")) test_life_limit();
    else if (!strcmp(argv[1], "no-cache")) test_no_cache();
    else CHECK(0);
    finish();
    printf("PASS image-cache %s (peak owned pixels: %zu, allocations/frees: %u/%u)\n",
           argv[1], peak_pixels, pixel_allocations, pixel_frees);
    return 0;
}
