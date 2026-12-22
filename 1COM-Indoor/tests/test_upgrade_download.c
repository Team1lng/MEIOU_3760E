#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <signal.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/resource.h>
#include <sys/statvfs.h>
#include <unistd.h>
#include "upgrade_download.h"

static int no_space;
static int low_memory;
FILE *__real_fopen(const char *, const char *);
FILE *__wrap_fopen(const char *path, const char *mode)
{
    if (low_memory && strcmp(path, "/proc/meminfo") == 0) {
        FILE *file = tmpfile();
        assert(file);
        fputs("MemAvailable: 1 kB\n", file);
        rewind(file);
        return file;
    }
    return __real_fopen(path, mode);
}
int __real_statvfs(const char *, struct statvfs *);
int __wrap_statvfs(const char *path, struct statvfs *space)
{
    int result = __real_statvfs(path, space);
    if (!result && no_space) space->f_bavail = 0;
    return result;
}

int main(int argc, char **argv)
{
    char path[512], part[520], data[16] = "123456789abcdef";
    meiou_download *download;
    assert(argc == 2);
    snprintf(path, sizeof(path), "%s/update.pkg", argv[1]);
    snprintf(part, sizeof(part), "%s.part", path);
    assert(!meiou_download_begin(path, 0));
    assert(!meiou_download_begin(path, MEIOU_OTA_MAX_BYTES + 1));
    no_space = 1;
    assert(!meiou_download_begin(path, 8));
    assert(access(part, F_OK) != 0);
    no_space = 0;
    low_memory = 1;
    assert(!meiou_download_begin(path, 8));
    assert(access(part, F_OK) != 0);
    low_memory = 0;

    download = meiou_download_begin(path, 8);
    assert(download);
    assert(!meiou_download_begin(path, 8)); /* exclusive download */
    assert(meiou_download_write(download, 8, 0, data, 4) == 0);
    assert(meiou_download_write(download, 8, 4, data + 4, 4) == 0);
    assert(meiou_download_finish(download, 1) == 0);
    FILE *file = fopen(path, "rb");
    char actual[16] = {0};
    assert(file && fread(actual, 1, 16, file) == 8);
    fclose(file);
    assert(memcmp(data, actual, 8) == 0 && access(part, F_OK) != 0);

    for (int failure = 0; failure < 6; failure++) {
        download = meiou_download_begin(path, 8);
        assert(download);
        if (failure == 0) assert(meiou_download_write(download, 8, 1, data, 4) != 0);
        if (failure == 1) assert(meiou_download_write(download, 9, 0, data, 4) != 0);
        if (failure == 2) assert(meiou_download_write(download, 8, 0, data, 9) != 0);
        if (failure == 3) assert(meiou_download_write(download, 8, 0, NULL, 4) != 0);
        if (failure == 4) assert(meiou_download_write(download, 8, 0, data, 4) == 0);
        if (failure == 5) assert(meiou_download_write(download, 8, 0, data, 8) == 0);
        assert(meiou_download_finish(download, failure != 5) != 0);
        assert(access(part, F_OK) != 0);
        file = fopen(path, "rb");
        assert(file && fread(actual, 1, 16, file) == 8);
        fclose(file);
        assert(memcmp(data, actual, 8) == 0); /* failure preserves prior final */
    }
    download = meiou_download_begin(path, 8);
    assert(download);
    assert(meiou_download_write(download, 8, 0, data, 4) == 0);
    assert(meiou_download_write(download, 8, 0, data, 4) != 0);
    assert(meiou_download_finish(download, 1) != 0);

    /* A real short write must poison the download, not report success. */
    download = meiou_download_begin(path, 8);
    assert(download);
    struct rlimit previous, limited;
    assert(getrlimit(RLIMIT_FSIZE, &previous) == 0);
    limited = previous; limited.rlim_cur = 4;
    signal(SIGXFSZ, SIG_IGN);
    assert(setrlimit(RLIMIT_FSIZE, &limited) == 0);
    assert(meiou_download_write(download, 8, 0, data, 8) != 0);
    assert(meiou_download_finish(download, 1) != 0);
    assert(setrlimit(RLIMIT_FSIZE, &previous) == 0);
    assert(access(part, F_OK) != 0);

    assert(symlink(path, part) == 0);
    assert(!meiou_download_begin(path, 8));
    assert(unlink(part) == 0);
    puts("download integrity, ordering, exclusion and real short-write checks passed");
    return 0;
}
