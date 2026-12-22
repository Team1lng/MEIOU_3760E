/* Redisplay the NOR boot JPEG on the inactive page of the Anyka framebuffer. */
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <unistd.h>

#include "tjpgd.h"

#if JD_FORMAT != 0 || JD_FASTDECODE != 0
#error "The boot logo uses TJpgDec RGB888 output and the basic bit reader"
#endif

enum {
    LOGO_LIMIT = 200 * 1024, WORK_BYTES = 4096, CACHE_BYTES = 128 * 1024,
    PANEL_WIDTH = 1024, PANEL_HEIGHT = 600, MAX_MCU_BYTES = 16 * 16 * 3
};

struct logo_cache {
    /* Each JRECT is followed by its tightly packed RGB888 pixels. */
    uint8_t *data;
    size_t used;
};

struct logo_io {
    FILE *file;
    size_t remaining;
    struct logo_cache *cache;
    uint8_t *page;
    size_t stride;
    unsigned red_byte;
};

static FILE *open_logo(size_t *limit)
{
    FILE *table = fopen("/proc/mtd", "r");
    if (!table)
        return NULL;
    char line[128], name[64], path[40];
    unsigned index, bytes;
    FILE *logo = NULL;
    while (fgets(line, sizeof(line), table)) {
        if (sscanf(line, "mtd%u: %x %*x %63s", &index, &bytes, name) == 3 &&
            !strcmp(name, "\"LOGO\"") && bytes > 0) {
            snprintf(path, sizeof(path), "/dev/mtdblock%u", index);
            logo = fopen(path, "rb");
            *limit = bytes < LOGO_LIMIT ? bytes : LOGO_LIMIT;
            break;
        }
    }
    fclose(table);
    return logo;
}

static size_t read_jpeg(JDEC *decoder, uint8_t *dest, size_t count)
{
    struct logo_io *io = decoder->device;
    if (count > io->remaining)
        count = io->remaining;
    if (dest)
        count = fread(dest, 1, count, io->file);
    else if (fseek(io->file, (long)count, SEEK_CUR))
        count = 0;
    io->remaining -= count;
    return count;
}

static int prepare_decoder(JDEC *decoder, struct logo_io *io, void *work,
                           unsigned width, unsigned height)
{
    return io->remaining >= 2 && fgetc(io->file) == 0xff && fgetc(io->file) == 0xd8 &&
        fseek(io->file, 0, SEEK_SET) == 0 &&
        jd_prepare(decoder, read_jpeg, work, WORK_BYTES, io) == JDR_OK &&
        decoder->width == width && decoder->height == height;
}

static int valid_rect(const JDEC *decoder, const JRECT *rect)
{
    return rect->right < decoder->width && rect->bottom < decoder->height &&
        rect->left <= rect->right && rect->top <= rect->bottom;
}

static size_t block_bytes(const JRECT *rect)
{
    return 3 * (rect->right - rect->left + 1) * (rect->bottom - rect->top + 1);
}

static int cache_block(JDEC *decoder, void *pixels, JRECT *rect)
{
    static const uint8_t black[MAX_MCU_BYTES];
    struct logo_io *io = decoder->device;
    struct logo_cache *cache = io->cache;
    if (!valid_rect(decoder, rect))
        return 0;
    size_t bytes = block_bytes(rect);
    if (bytes > sizeof(black))
        return 0;
    if (!memcmp(pixels, black, bytes))
        return 1;
    if (sizeof(*rect) + bytes > CACHE_BYTES - cache->used)
        return 0;

    uint8_t *out = cache->data + cache->used;
    memcpy(out, rect, sizeof(*rect));
    memcpy(out + sizeof(*rect), pixels, bytes);
    cache->used += sizeof(*rect) + bytes;
    return 1;
}

static void paint_block(struct logo_io *io, const uint8_t *src, const JRECT *rect)
{
    unsigned row_bytes = 3 * (rect->right - rect->left + 1);
    for (unsigned y = rect->top; y <= rect->bottom; ++y) {
        uint8_t *out = io->page + y * io->stride + 3 * rect->left;
        if (io->red_byte == 0) {
            memcpy(out, src, row_bytes);
        } else {
            for (unsigned i = 0; i < row_bytes; i += 3) {
                out[i] = src[i + 2];
                out[i + 1] = src[i + 1];
                out[i + 2] = src[i];
            }
        }
        src += row_bytes;
    }
}

static int write_block(JDEC *decoder, void *pixels, JRECT *rect)
{
    if (!valid_rect(decoder, rect))
        return 0;
    paint_block(decoder->device, pixels, rect);
    return 1;
}

static void paint_cache(struct logo_io *io, const struct logo_cache *cache, size_t page_bytes)
{
    memset(io->page, 0, page_bytes);
    for (size_t offset = 0; offset < cache->used;) {
        JRECT rect;
        memcpy(&rect, cache->data + offset, sizeof(rect));
        offset += sizeof(rect);
        paint_block(io, cache->data + offset, &rect);
        offset += block_bytes(&rect);
    }
}

/* The basic TJpgDec bit reader stops after the last MCU, before EOI.
 * Back up over its unread bytes so erased NOR padding cannot mask a torn JPEG. */
static int ends_at_eoi(JDEC *decoder, struct logo_io *io)
{
    if (fseek(io->file, -(long)decoder->dctr, SEEK_CUR))
        return 0;
    size_t left = io->remaining + decoder->dctr;
    if (left < 2 || fgetc(io->file) != 0xff)
        return 0;
    int marker;
    do {
        if (--left == 0)
            return 0;
        marker = fgetc(io->file);
    } while (marker == 0xff);
    return marker == 0xd9;
}

static int prepare_cache(struct logo_cache *cache)
{
    struct logo_io io = {.cache = cache};
    io.file = open_logo(&io.remaining);
    if (!io.file)
        return 0;

    uint32_t work[WORK_BYTES / sizeof(uint32_t)];
    JDEC decoder;
    int ready = 0;
    if (prepare_decoder(&decoder, &io, work, PANEL_WIDTH, PANEL_HEIGHT)) {
        cache->data = malloc(CACHE_BYTES);
        ready = cache->data && jd_decomp(&decoder, cache_block, 0) == JDR_OK &&
            ends_at_eoi(&decoder, &io);
    }
    fclose(io.file);
    return ready;
}

static int load_fb(void)
{
    pid_t child = fork();
    if (child < 0)
        return -1;
    if (child == 0) {
        execl("/sbin/insmod", "insmod", "/usr/modules/ak_fb.ko", (char *)NULL);
        _exit(127);
    }

    int status;
    pid_t waited;
    do {
        waited = waitpid(child, &status, 0);
    } while (waited < 0 && errno == EINTR);
    return waited == child && WIFEXITED(status) && WEXITSTATUS(status) == 0 ? 0 : -1;
}

static int valid_buffer(const struct fb_var_screeninfo *var, const struct fb_fix_screeninfo *fix)
{
    return fix->reserved[0] == 1 && var->reserved[0] <= 1 &&
        fix->type == FB_TYPE_PACKED_PIXELS && fix->visual == FB_VISUAL_TRUECOLOR &&
        var->bits_per_pixel == 24 && !var->transp.length && !var->grayscale && !var->nonstd &&
        var->red.length == 8 && var->green.length == 8 && var->blue.length == 8 &&
        !var->red.msb_right && !var->green.msb_right && !var->blue.msb_right &&
        var->green.offset == 8 && ((var->red.offset == 0 && var->blue.offset == 16) ||
                                   (var->red.offset == 16 && var->blue.offset == 0)) &&
        !var->xoffset && !var->yoffset && var->xres == var->xres_virtual &&
        var->yres == var->yres_virtual && var->xres && var->yres &&
        fix->line_length == (uint64_t)var->xres * 3 &&
        (uint64_t)fix->line_length * var->yres <= fix->smem_len / 2;
}

static int show_logo(FILE *logo, size_t limit, int fb, const struct logo_cache *cache)
{
    struct fb_var_screeninfo var;
    struct fb_fix_screeninfo fix;
    if (ioctl(fb, FBIOGET_VSCREENINFO, &var) < 0 ||
        ioctl(fb, FBIOGET_FSCREENINFO, &fix) < 0 || !valid_buffer(&var, &fix))
        return -1;
    struct logo_io io = {.file = logo, .remaining = limit, .stride = fix.line_length,
                         .red_byte = var.red.offset / 8};
    uint32_t work[WORK_BYTES / sizeof(uint32_t)];
    JDEC decoder;
    if (cache) {
        if (var.xres != PANEL_WIDTH || var.yres != PANEL_HEIGHT)
            return -1;
    } else if (!prepare_decoder(&decoder, &io, work, var.xres, var.yres)) {
        return -1;
    }

    size_t page_bytes = io.stride * var.yres;
    uint8_t *map = mmap(NULL, 2 * page_bytes, PROT_READ | PROT_WRITE, MAP_SHARED, fb, 0);
    if (map == MAP_FAILED)
        return -1;
    unsigned back = 1 - var.reserved[0];
    io.page = map + back * page_bytes;
    int result = -1;
    if (cache)
        paint_cache(&io, cache, page_bytes);
    if (cache || (jd_decomp(&decoder, write_block, 0) == JDR_OK && ends_at_eoi(&decoder, &io))) {
        var.reserved[0] = back;
        var.activate = FB_ACTIVATE_NOW;
        result = ioctl(fb, FBIOPUT_VSCREENINFO, &var);
    }
    munmap(map, 2 * page_bytes);
    return result;
}

static int display_logo(const struct logo_cache *cache)
{
    size_t limit = 0;
    FILE *logo = cache ? NULL : open_logo(&limit);
    if (!cache && !logo)
        return -1;
    int fb = open("/dev/fb0", O_RDWR);
    int result = fb < 0 ? -1 : show_logo(logo, limit, fb, cache);
    if (fb >= 0)
        close(fb);
    if (logo)
        fclose(logo);
    if (result == 0)
        puts("meiou-boot-logo: displayed");
    return result;
}

int main(int argc, char *argv[])
{
    if (argc == 1)
        return display_logo(NULL) != 0;
    if (argc != 2 || strcmp(argv[1], "--load-fb"))
        return 1;

    struct logo_cache cache = {0};
    int result = -1;
    if (prepare_cache(&cache)) {
        puts("meiou-boot-logo: prepared");
        fflush(stdout);
        if (load_fb() == 0)
            result = display_logo(&cache);
    }
    free(cache.data);
    return result != 0;
}
