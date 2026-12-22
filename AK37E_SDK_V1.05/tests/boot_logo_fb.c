/* Host substitute for the board's MTD paths and the ak_fb double-page ABI. */
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <linux/fb.h>
#include <stdarg.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

extern FILE *__real_fopen(const char *, const char *);
extern int __real_open(const char *, int, ...);
extern void *__real_malloc(size_t);

static int logo_fd = -1;

static int fault_is(const char *name)
{
    return !strcmp(getenv("FAULT"), name);
}

static void trace(const char *event)
{
    FILE *log = __real_fopen("trace", "a");
    assert(log);
    fprintf(log, "%s\n", event);
    fclose(log);
}

FILE *__wrap_fopen(const char *path, const char *mode)
{
    if (!strcmp(path, "/proc/mtd"))
        path = "mtd";
    else if (!strcmp(path, "/dev/mtdblock7")) {
        assert(!strcmp(mode, "rb"));
        FILE *logo = __real_fopen("logo", mode);
        if (getenv("REQUIRE_LOAD"))
            trace(access("fb-loaded", F_OK) == 0 ? "logo after fb" : "logo before fb");
        if (logo)
            logo_fd = fileno(logo);
        return logo;
    }
    return __real_fopen(path, mode);
}

int __wrap_open(const char *path, int flags, ...)
{
    assert(!strcmp(path, "/dev/fb0"));
    if (getenv("REQUIRE_LOAD") && access("fb-loaded", F_OK) != 0) {
        trace("fb opened before load");
        return -1;
    }
    return __real_open("fb", flags);
}

int __wrap_execl(const char *path, const char *name, ...)
{
    va_list ap;
    va_start(ap, name);
    assert(!strcmp(path, "/sbin/insmod") && !strcmp(name, "insmod"));
    assert(!strcmp(va_arg(ap, const char *), "/usr/modules/ak_fb.ko"));
    assert(!va_arg(ap, char *));
    va_end(ap);
    assert(logo_fd == -1 || fcntl(logo_fd, F_GETFD) == -1);
    trace("helper insmod ak_fb.ko");
    puts("INSMOD");
    fflush(stdout);
    if (fault_is("exec")) {
        errno = ENOENT;
        return -1;
    }
    assert(mkdir("fb-loaded", 0700) == 0);
    if (getenv("REMOVE_LOGO"))
        assert(unlink("logo") == 0);
    _exit(0);
}

void *__wrap_malloc(size_t size)
{
    assert(size <= 128 * 1024);
    if (fault_is("oom")) {
        trace("cache allocation failed");
        return NULL;
    }
    return __real_malloc(size);
}

static void check_pages_before_flip(int fd, unsigned front)
{
    enum { ROW = 3072, HEIGHT = 600, PAGE = ROW * HEIGHT };
    FILE *back = __real_fopen("expected-back", "rb");
    unsigned char data[ROW], expected[ROW];
    for (unsigned y = 0; y < HEIGHT; ++y) {
        assert(pread(fd, data, ROW, front * PAGE + y * ROW) == ROW);
        for (unsigned x = 0; x < ROW; ++x)
            assert(data[x] == 0xa5);
        if (back) {
            assert(pread(fd, data, ROW, (front ^ 1) * PAGE + y * ROW) == ROW);
            assert(fread(expected, 1, ROW, back) == ROW);
            assert(!memcmp(data, expected, ROW));
        }
    }
    if (back)
        fclose(back);
}

int __wrap_ioctl(int fd, unsigned long request, ...)
{
    unsigned front = atoi(getenv("FRONT"));
    unsigned red = atoi(getenv("RED_OFFSET"));
    const char *fault = getenv("FAULT");
    va_list ap;
    va_start(ap, request);
    void *arg = va_arg(ap, void *);
    va_end(ap);
    assert(fd >= 0);

    if (request == FBIOGET_VSCREENINFO) {
        struct fb_var_screeninfo var = {
            .xres = 1024, .yres = 600, .xres_virtual = 1024, .yres_virtual = 600,
            .bits_per_pixel = 24, .red = {red, 8, 0}, .green = {8, 8, 0},
            .blue = {16 - red, 8, 0}, .reserved = {front}
        };
        if (!strcmp(fault, "format")) var.green.length = 6;
        memcpy(arg, &var, sizeof(var));
        return 0;
    }
    if (request == FBIOGET_FSCREENINFO) {
        struct fb_fix_screeninfo fix = {
            .id = "ak-lcd", .type = FB_TYPE_PACKED_PIXELS, .visual = FB_VISUAL_TRUECOLOR,
            .line_length = 3072, .smem_len = 2 * 3072 * 600, .reserved = {1}
        };
        if (!strcmp(fault, "map-size")) --fix.smem_len;
        if (!strcmp(fault, "stride")) --fix.line_length;
        if (!strcmp(fault, "single")) fix.reserved[0] = 0;
        memcpy(arg, &fix, sizeof(fix));
        return 0;
    }
    assert(request == FBIOPUT_VSCREENINFO);
    struct fb_var_screeninfo *var = arg;
    assert(var->reserved[0] == (front ^ 1) && var->red.offset == red);
    assert(var->green.offset == 8 && var->blue.offset == 16 - red);
    check_pages_before_flip(fd, front);
    puts("PUT");
    if (!strcmp(fault, "ioctl")) {
        errno = EIO;
        return -1;
    }
    return 0;
}
