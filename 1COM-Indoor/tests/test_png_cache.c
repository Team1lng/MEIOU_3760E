/* Exercise PNG callbacks, the real decoder registry and cache, and real lodepng.
 * Allocation faults and impossible decoder results are injected at lodepng's boundary. */
#include <limits.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include "../src/lvgl/lvgl.h"
#include "../src/api/png_lib/lodepng.h"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #c); exit(1); } } while (0)

static void *codec_malloc(size_t bytes);
static void *codec_realloc(void *ptr, size_t bytes);
static void heap_free(void *ptr);
#define malloc codec_malloc
#define realloc codec_realloc
#define free heap_free
#define lodepng_decode32 real_lodepng_decode32
#include "../src/api/png_lib/lodepng.c"
#undef lodepng_decode32
#undef malloc
#undef realloc
#undef free

#define free heap_free
#include "../src/api/png_lib/lv_png.c"
#undef free
#include "../src/lvgl/src/lv_draw/lv_img_cache.c"

lv_img_cache_entry_t *_lv_img_cache_array;
lv_ll_t _lv_img_defoder_ll;

static struct {
    void *ptr;
    size_t capacity;
    int kind; /* 0: codec scratch, 1: decoded output, 2: LVGL metadata. */
} heap[256];
static size_t live_owned, peak_owned, live_codec, peak_codec;
static unsigned live_blocks, outputs, output_frees, decode_calls, codec_requests;
static int fail_codec_after = -1, fail_lv_alloc;
static uint32_t ticks;
static unsigned char rom[512], raw_pixels[16];
enum { DECODE_NORMAL, DECODE_PARTIAL_ERROR, DECODE_ERROR, DECODE_MISMATCH,
       DECODE_NULL, DECODE_REAL };
static int decode_mode;

static unsigned heap_index(const void *ptr)
{
    unsigned i;
    for (i = 0; i < 256 && heap[i].ptr != ptr; ++i) {}
    CHECK(i < 256); /* Raw pointers and repeated frees must never arrive here. */
    return i;
}

static void *heap_alloc(size_t bytes, int kind)
{
    void *ptr = malloc(bytes ? bytes : 1);
    CHECK(ptr != NULL);
    unsigned i;
    for (i = 0; i < 256 && heap[i].ptr; ++i) {}
    CHECK(i < 256);
    heap[i].ptr = ptr;
    heap[i].capacity = bytes;
    heap[i].kind = kind;
    ++live_blocks;
    if (kind != 2) {
        live_codec += bytes;
        if (live_codec > peak_codec) peak_codec = live_codec;
    }
    return ptr;
}

static int codec_fault(void)
{
    ++codec_requests;
    if (fail_codec_after < 0) return 0;
    if (fail_codec_after-- == 0) return 1;
    return 0;
}

static void *codec_malloc(size_t bytes)
{
    return codec_fault() ? NULL : heap_alloc(bytes, 0);
}

static void *codec_realloc(void *ptr, size_t bytes)
{
    if (!ptr) return codec_malloc(bytes);
    if (codec_fault()) return NULL;
    unsigned i = heap_index(ptr);
    CHECK(heap[i].kind == 0);
    void *next = realloc(ptr, bytes ? bytes : 1);
    CHECK(next != NULL);
    live_codec = live_codec - heap[i].capacity + bytes;
    if (live_codec > peak_codec) peak_codec = live_codec;
    heap[i].ptr = next;
    heap[i].capacity = bytes;
    return next;
}

static void mark_output(unsigned char *ptr)
{
    if (!ptr) return;
    unsigned i = heap_index(ptr);
    CHECK(heap[i].kind == 0);
    heap[i].kind = 1;
    live_owned += heap[i].capacity; /* Measured malloc capacity, not display depth. */
    if (live_owned > peak_owned) peak_owned = live_owned;
    ++outputs;
}

static void heap_free(void *ptr)
{
    if (!ptr) return;
    unsigned i = heap_index(ptr);
    if (heap[i].kind != 2) live_codec -= heap[i].capacity;
    if (heap[i].kind == 1) {
        live_owned -= heap[i].capacity;
        ++output_frees;
    }
    free(ptr);
    heap[i].ptr = NULL;
    --live_blocks;
}

void *lv_mem_alloc(size_t bytes)
{
    if (fail_lv_alloc) { fail_lv_alloc = 0; return NULL; }
    return heap_alloc(bytes, 2);
}
void lv_mem_free(const void *ptr) { heap_free((void *)ptr); }
uint32_t lv_tick_get(void) { return ticks; }
uint32_t lv_tick_elaps(uint32_t start) { return ticks - start; }
lv_img_src_t lv_img_src_get_type(const void *src)
{
    return src && *(const unsigned char *)src == 'L' ? LV_IMG_SRC_FILE : LV_IMG_SRC_UNKNOWN;
}

static uint32_t read_be(const unsigned char *p)
{
    return ((uint32_t)p[0] << 24) | ((uint32_t)p[1] << 16) | ((uint32_t)p[2] << 8) | p[3];
}

unsigned lodepng_decode32(unsigned char **out, unsigned *w, unsigned *h,
                         const unsigned char *in, size_t bytes)
{
    ++decode_calls;
    ticks += 10;
    if (decode_mode == DECODE_REAL) {
        unsigned result = real_lodepng_decode32(out, w, h, in, bytes);
        mark_output(*out);
        return result;
    }
    CHECK(bytes >= 33);
    *w = read_be(in + 16);
    *h = read_be(in + 20);
    if (decode_mode == DECODE_MISMATCH) { unsigned t = *w; *w = *h; *h = t; }
    *out = NULL;
    if (decode_mode == DECODE_NULL) return 0;
    if (decode_mode == DECODE_ERROR) return 83;
    size_t capacity = (size_t)*w * *h * 4U;
    CHECK(capacity <= 8U * 1024U * 1024U);
    *out = codec_malloc(capacity);
    if (!*out) return 83;
    memset(*out, 0x80, capacity);
    mark_output(*out);
    return decode_mode == DECODE_PARTIAL_ERROR ? 91 : 0;
}

static void write_be(unsigned char *p, uint32_t n)
{
    p[0] = (unsigned char)(n >> 24); p[1] = (unsigned char)(n >> 16);
    p[2] = (unsigned char)(n >> 8); p[3] = (unsigned char)n;
}

static rom_bin_info png_resource(unsigned offset, uint32_t width, uint32_t height)
{
    static const unsigned char prefix[16] = {
        137, 80, 78, 71, 13, 10, 26, 10, 0, 0, 0, 13, 'I', 'H', 'D', 'R'
    };
    CHECK(offset + 64 <= sizeof(rom));
    memset(rom + offset, 0, 64);
    memcpy(rom + offset, prefix, sizeof(prefix));
    write_be(rom + offset + 16, width);
    write_be(rom + offset + 20, height);
    rom[offset + 24] = 8;
    rom[offset + 25] = 6;
    return (rom_bin_info){'L', 0, offset, 64};
}

static lv_img_cache_entry_t *open_png(const rom_bin_info *src)
{
    lv_color_t color = {0};
    return _lv_img_cache_open(src, color);
}

static void check_capacity(lv_img_decoder_dsc_t *dsc, uint32_t capacity)
{
    CHECK(heap[heap_index(dsc->img_data)].capacity == capacity);
#if TEST_HAS_CACHE_BYTES
    CHECK(dsc->cache_bytes == capacity);
#endif
}

static void test_budget(void)
{
    rom_bin_info a = png_resource(0, 1024, 600);
    rom_bin_info b = png_resource(64, 1024, 400);
    rom_bin_info c = png_resource(128, 1024, 400);
    CHECK(open_png(&a) && open_png(&b) && open_png(&a));
    CHECK(open_png(&c) != NULL);
    CHECK(peak_owned <= LV_IMG_CACHE_MAX_BYTES);
    CHECK(output_frees == 1);
    CHECK(open_png(&a) != NULL && decode_calls == 3);
    CHECK(live_owned == (1024U * 600U + 1024U * 400U) * 4U);
}

static void test_owned(void)
{
    rom_bin_info a = png_resource(1, 32, 16); /* Deliberately unaligned ROM offset. */
    lv_img_cache_entry_t *entry = open_png(&a);
    CHECK(entry != NULL);
    check_capacity(&entry->dec_dsc, 32U * 16U * 4U);
    CHECK(open_png(&a) == entry && decode_calls == 1);
    lv_img_cache_invalidate_src(&a);
    CHECK(live_owned == 0 && output_frees == 1);
    lv_img_cache_invalidate_src(&a);
    CHECK(output_frees == 1);
}

static void test_raw(void)
{
    unsigned before_calls = decode_calls;
    size_t before_owned = live_owned;
    rom_bin_info raw = {'L', 1, (unsigned long)raw_pixels, (2U << 12) | 2U};
    lv_img_cache_entry_t *entry = open_png(&raw);
    CHECK(entry && entry->dec_dsc.img_data == raw_pixels);
#if TEST_HAS_CACHE_BYTES
    CHECK(entry->dec_dsc.cache_bytes == 0);
#endif
    CHECK(decode_calls == before_calls && live_owned == before_owned);
    lv_img_cache_invalidate_src_all();
    CHECK(output_frees == outputs && live_owned == 0 && raw_pixels[0] == 0);
}

static void expect_invalid(const rom_bin_info *src)
{
    unsigned before = decode_calls;
    lv_img_header_t header;
    CHECK(lv_img_decoder_get_info((const char *)src, &header) == LV_RES_INV);
    CHECK(open_png(src) == NULL);
    CHECK(decode_calls == before && live_owned == 0);
}

static void test_bounds(void)
{
    rom_bin_info good = png_resource(0, 1, 1);
    for (unsigned size = 0; size < 33; ++size) {
        png_bin_size = size;
        expect_invalid(&good);
    }
    png_bin_size = sizeof(rom);
    rom_bin_info short_header = {'L', 0, 0, 32};
    rom_bin_info short_tail = {'L', 0, sizeof(rom) - 16, 64};
    rom_bin_info past_end = {'L', 0, sizeof(rom) + 1, 64};
    rom_bin_info offset_overflow = {'L', 0, ULONG_MAX, 64};
    rom_bin_info size_overflow = {'L', 0, 0, ULONG_MAX};
    expect_invalid(&short_header); expect_invalid(&short_tail); expect_invalid(&past_end);
    expect_invalid(&offset_overflow); expect_invalid(&size_overflow);
    png_bin_base = NULL;
    expect_invalid(&good);
    png_bin_base = rom;
    expect_invalid(NULL);
}

static void test_headers(void)
{
    const uint32_t invalid[][2] = {
        {0, 1}, {1, 0}, {1025, 1}, {1, 601}, {65537, 1}, {1, 65537},
        {UINT32_MAX, UINT32_MAX}, {2048, 1}, {1, 2048}
    };
    for (unsigned i = 0; i < sizeof(invalid) / sizeof(invalid[0]); ++i) {
        rom_bin_info bad = png_resource(0, invalid[i][0], invalid[i][1]);
        expect_invalid(&bad);
    }
    rom_bin_info bad = png_resource(0, 1, 1);
    rom[0] = 0; expect_invalid(&bad); rom[0] = 137;
    rom[12] = 'X'; expect_invalid(&bad); rom[12] = 'I';
    rom[11] = 12; expect_invalid(&bad); rom[11] = 13;
    rom_bin_info unknown = {'L', 2, 0, 64};
    rom_bin_info raw_zero = {'L', 1, (unsigned long)raw_pixels, 1};
    rom_bin_info raw_wide = {'L', 1, (unsigned long)raw_pixels, (1U << 12) | 2048U};
    rom_bin_info raw_null = {'L', 1, 0, (1U << 12) | 1U};
    expect_invalid(&unknown); expect_invalid(&raw_zero); expect_invalid(&raw_wide); expect_invalid(&raw_null);
}

static void test_decode_failure(void)
{
    rom_bin_info good = png_resource(0, 1, 2);
    const int modes[] = {DECODE_PARTIAL_ERROR, DECODE_ERROR, DECODE_MISMATCH, DECODE_NULL};
    for (unsigned i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
        decode_mode = modes[i];
        CHECK(open_png(&good) == NULL);
        CHECK(live_owned == 0 && live_codec == 0);
    }
    decode_mode = DECODE_NORMAL;
    fail_codec_after = 0;
    CHECK(open_png(&good) == NULL && live_codec == 0);
    unsigned before = decode_calls;
    fail_lv_alloc = 1;
    CHECK(open_png(&good) == NULL && decode_calls == before);
    CHECK(open_png(&good) != NULL && live_owned == 8);
}

static void test_small_budget(void)
{
    rom_bin_info exact = png_resource(0, 16, 16);
    rom_bin_info large = png_resource(64, 32, 16);
    unsigned before = decode_calls;
    CHECK(open_png(&large) == NULL && decode_calls == before);
    if (LV_IMG_CACHE_MAX_BYTES == 0) {
        CHECK(open_png(&exact) == NULL && decode_calls == before);
    } else {
        CHECK(LV_IMG_CACHE_MAX_BYTES == 1024);
        CHECK(open_png(&exact) != NULL && live_owned == 1024);
    }
    test_raw();
}

static void test_no_cache(void)
{
    rom_bin_info a = png_resource(0, 16, 16);
    rom_bin_info b = png_resource(64, 32, 16);
    lv_img_cache_entry_t *entry = open_png(&a);
    CHECK(entry && open_png(&b));
    CHECK(output_frees == 1 && live_owned == 2048);
    lv_img_decoder_close(&entry->dec_dsc);
#if TEST_HAS_CACHE_BYTES
    CHECK(entry->dec_dsc.cache_bytes == 0);
#endif
    lv_img_cache_invalidate_src(NULL);
    CHECK(output_frees == 2 && live_owned == 0);
    CHECK(open_png(&a) != NULL);
    lv_img_cache_invalidate_src(&a);
    CHECK(output_frees == 3);
}

static void test_real_png(void)
{
    static const unsigned char png[] = {
        0x89,0x50,0x4e,0x47,0x0d,0x0a,0x1a,0x0a,0,0,0,0x0d,0x49,0x48,0x44,0x52,
        0,0,0,2,0,0,0,1,8,6,0,0,0,0xf4,0x22,0x7f,0x8a,0,0,0,0x0f,0x49,0x44,
        0x41,0x54,0x78,0x9c,0x63,0xf8,0xcf,0xc0,0xf0,0x1f,8,0x1b,0,0x10,0x79,
        3,0x7e,0x7d,0x63,0xce,0xd7,0,0,0,0,0x49,0x45,0x4e,0x44,0xae,0x42,0x60,0x82
    };
    memcpy(rom, png, sizeof(png));
    rom_bin_info src = {'L', 0, 0, sizeof(png)};
    decode_mode = DECODE_REAL;
    lv_img_cache_entry_t *entry = open_png(&src);
    CHECK(entry && entry->dec_dsc.header.w == 2 && entry->dec_dsc.header.h == 1);
    check_capacity(&entry->dec_dsc, 8);
    unsigned request_count = codec_requests;
    lv_img_cache_invalidate_src_all();
    CHECK(live_codec == 0);
    for (unsigned i = 0; i < request_count; ++i) {
        fail_codec_after = (int)i;
        lv_img_cache_entry_t *result = open_png(&src);
        if (result) check_capacity(&result->dec_dsc, 8);
        lv_img_cache_invalidate_src_all();
        CHECK(live_codec == 0 && live_owned == 0);
    }
    fail_codec_after = -1;
    rom[sizeof(png) - 1] ^= 1; /* Real codec CRC failure must release its scratch. */
    CHECK(open_png(&src) == NULL && live_codec == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    lv_img_cache_set_size(LV_IMG_CACHE_DEF_SIZE);
    lv_png_init(rom, sizeof(rom));
    if (!strcmp(argv[1], "budget")) test_budget();
    else if (!strcmp(argv[1], "owned-capacity")) test_owned();
    else if (!strcmp(argv[1], "raw")) test_raw();
    else if (!strcmp(argv[1], "bounds")) test_bounds();
    else if (!strcmp(argv[1], "headers")) test_headers();
    else if (!strcmp(argv[1], "decode-failure")) test_decode_failure();
    else if (!strcmp(argv[1], "small-budget")) test_small_budget();
    else if (!strcmp(argv[1], "no-cache")) test_no_cache();
    else if (!strcmp(argv[1], "real-png")) test_real_png();
    else CHECK(0);
    lv_img_cache_invalidate_src_all();
    lv_img_cache_set_size(0);
    _lv_ll_clear(&_lv_img_defoder_ll);
    CHECK(live_owned == 0 && live_codec == 0 && live_blocks == 0);
    CHECK(outputs == output_frees);
    printf("PASS png-cache %s depth=%d budget=%u (peak owned/codec bytes: %zu/%zu; output frees: %u)\n",
           argv[1], LV_COLOR_DEPTH, (unsigned)LV_IMG_CACHE_MAX_BYTES, peak_owned, peak_codec, output_frees);
    return 0;
}
