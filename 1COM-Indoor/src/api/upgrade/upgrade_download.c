#define _POSIX_C_SOURCE 200809L
#include "upgrade_download.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

struct meiou_download {
    int fd;
    uint32_t expected;
    uint32_t received;
    int failed;
    char final[PATH_MAX];
    char partial[PATH_MAX];
};

static int memory_available(uint64_t required)
{
    FILE *file = fopen("/proc/meminfo", "r");
    char line[160];
    unsigned long long kib;
    int enough = 0;
    if (!file)
        return 0;
    while (fgets(line, sizeof(line), file)) {
        if (sscanf(line, "MemAvailable: %llu kB", &kib) == 1) {
            enough = kib >= (required + 1023) / 1024;
            break;
        }
    }
    fclose(file);
    return enough;
}

meiou_download *meiou_download_begin(const char *path, uint32_t expected)
{
    struct statvfs space;
    char parent[PATH_MAX], *slash;
    meiou_download *download;
    size_t length;
    uint64_t available;
    if (!path || !expected || expected > MEIOU_OTA_MAX_BYTES)
        return NULL;
    length = strlen(path);
    if (length + sizeof(".part") > sizeof(parent) || path[0] != '/')
        return NULL;
    memcpy(parent, path, length + 1);
    slash = strrchr(parent, '/');
    if (!slash || !slash[1])
        return NULL;
    if (slash == parent) slash[1] = '\0';
    else *slash = '\0';
    if (statvfs(parent, &space) != 0 || !space.f_frsize)
        return NULL;
    available = space.f_bavail > UINT64_MAX / space.f_frsize ? UINT64_MAX :
                (uint64_t)space.f_bavail * space.f_frsize;
    if (available < (uint64_t)expected + MEIOU_OTA_RESERVE_BYTES ||
        !memory_available((uint64_t)expected + MEIOU_OTA_RESERVE_BYTES))
        return NULL;
    download = calloc(1, sizeof(*download));
    if (!download)
        return NULL;
    memcpy(download->final, path, length + 1);
    memcpy(download->partial, path, length);
    memcpy(download->partial + length, ".part", sizeof(".part"));
    download->fd = open(download->partial, O_WRONLY | O_CREAT | O_EXCL | O_NOFOLLOW | O_CLOEXEC, 0600);
    if (download->fd < 0) {
        free(download);
        return NULL;
    }
    download->expected = expected;
    return download;
}

int meiou_download_write(meiou_download *download, uint32_t total,
                         uint32_t offset, const void *data, size_t length)
{
    ssize_t written;
    if (!download)
        return -1;
    if (download->failed || total != download->expected || offset != download->received ||
        length > download->expected - download->received || (length && !data)) {
        download->failed = 1;
        return -1;
    }
    if (!length)
        return 0;
    do {
        written = write(download->fd, data, length);
    } while (written < 0 && errno == EINTR);
    if (written < 0 || (size_t)written != length) {
        download->failed = 1;
        return -1;
    }
    download->received += (uint32_t)length;
    return 0;
}

int meiou_download_finish(meiou_download *download, int download_succeeded)
{
    struct stat info;
    int result = -1;
    if (!download)
        return -1;
    if (download_succeeded && !download->failed && download->received == download->expected &&
        fstat(download->fd, &info) == 0 && info.st_size == (off_t)download->expected &&
        fsync(download->fd) == 0)
        result = 0;
    if (close(download->fd) != 0)
        result = -1;
    if (!result && rename(download->partial, download->final) != 0)
        result = -1;
    if (result)
        unlink(download->partial);
    free(download);
    return result;
}
