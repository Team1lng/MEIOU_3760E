/* Actual filesystem fixtures; only syscall fault boundaries are wrapped. */
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <stdarg.h>
#include <stddef.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s (errno=%d)\n", __FILE__, __LINE__, #c, errno); exit(1); } } while (0)

static int host_open(const char *, int, ...);
static int host_openat(int, const char *, int, ...);
static ssize_t host_pread(int, void *, size_t, off_t);
static ssize_t host_write(int, const void *, size_t);
static int host_fsync(int);
static int host_close(int);
static int host_renameat(int, const char *, int, const char *);
static int host_fstatvfs(int, struct statvfs *);
static int host_faccessat(int, const char *, int, int);
#define open host_open
#define openat host_openat
#define pread host_pread
#define write host_write
#define fsync host_fsync
#define close host_close
#define renameat host_renameat
#define fstatvfs host_fstatvfs
#define faccessat host_faccessat
#include "../src/api/filelist/record_index.c"
#undef open
#undef openat
#undef pread
#undef write
#undef fsync
#undef close
#undef renameat
#undef fstatvfs
#undef faccessat

enum fd_kind { FD_NONE, FD_DIRECTORY, FD_CONFIG, FD_TEMP_WRITE, FD_TEMP_READ };
static enum fd_kind descriptor_kind[4096];
static int descriptors, peak_descriptors, rename_calls;
static atomic_int pread_calls;
/* Enabled only while a single-threaded open is under test. */
static int trace_scan;
static off_t scan_next;
static atomic_size_t max_read_size, max_write_size;
static struct {
    int temp_error, temp_error_count, config_error;
    int pread_eintr, write_eintr, fsync_eintr, open_eintr;
    int read_error, read_eof, write_error, write_zero;
    int file_sync_error, directory_sync_error, rename_error, close_error;
    int readonly, access_error;
    size_t short_read, short_write;
} fault;

static int fail(int error) { errno = error; return -1; }
static void maximum(atomic_size_t *value, size_t candidate)
{
    size_t current = atomic_load(value);
    while (candidate > current && !atomic_compare_exchange_weak(value, &current, candidate)) {}
}
static int track_fd(int fd, enum fd_kind kind)
{
    if (fd >= 0) {
        CHECK(fd < (int)(sizeof(descriptor_kind) / sizeof(descriptor_kind[0])));
        CHECK(descriptor_kind[fd] == FD_NONE);
        descriptor_kind[fd] = kind;
        ++descriptors;
        if (descriptors > peak_descriptors) peak_descriptors = descriptors;
    }
    return fd;
}

static int host_open(const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap); }
    if (fault.open_eintr) { --fault.open_eintr; return fail(EINTR); }
    CHECK(flags & O_CLOEXEC);
    return track_fd(open(path, flags, mode), FD_DIRECTORY);
}

static int host_openat(int directory, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap); }
    if (fault.open_eintr) { --fault.open_eintr; return fail(EINTR); }
    CHECK(flags & O_CLOEXEC);
    CHECK(flags & O_NONBLOCK);
    CHECK(flags & O_NOFOLLOW);
    int temporary = strcmp(path, ".config") != 0;
    if (temporary && (flags & O_CREAT) && fault.temp_error && fault.temp_error_count) {
        --fault.temp_error_count;
        return fail(fault.temp_error);
    }
    if (!temporary && fault.config_error) return fail(fault.config_error);
    return track_fd(openat(directory, path, flags, mode), temporary ?
                    ((flags & O_ACCMODE) == O_RDONLY ? FD_TEMP_READ : FD_TEMP_WRITE) : FD_CONFIG);
}

static ssize_t host_pread(int fd, void *buf, size_t size, off_t offset)
{
    ++pread_calls;
    if (trace_scan) {
        CHECK(offset == scan_next);
        scan_next += (off_t)size;
    }
    maximum(&max_read_size, size);
    if (fault.pread_eintr) { --fault.pread_eintr; return fail(EINTR); }
    if (fault.read_error) { int e = fault.read_error; fault.read_error = 0; return fail(e); }
    if (fault.read_eof) { fault.read_eof = 0; return 0; }
    if (fault.short_read && size > fault.short_read) size = fault.short_read;
    return pread(fd, buf, size, offset);
}

static int observe_append, saw_write, saw_temp_sync, saw_directory_sync;

static void check_append_reader(int expected)
{
    record_store *store = store_get(FILE_TYPE_SD_CALL);
    CHECK(!pthread_mutex_trylock(&store->lock));
    pthread_mutex_unlock(&store->lock);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == expected);
    media_record_snapshot snap;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, expected - 1, &snap) == 0);
    CHECK(snap.index == expected - 1);
}

static ssize_t host_write(int fd, const void *buf, size_t size)
{
    if (observe_append) { check_append_reader(256); ++saw_write; }
    maximum(&max_write_size, size);
    if (fault.write_eintr) { --fault.write_eintr; return fail(EINTR); }
    if (fault.write_error) { int e = fault.write_error; fault.write_error = 0; return fail(e); }
    if (fault.write_zero) { fault.write_zero = 0; return 0; }
    if (fault.short_write && size > fault.short_write) size = fault.short_write;
    return write(fd, buf, size);
}

static int host_fsync(int fd)
{
    if (observe_append) {
        if (descriptor_kind[fd] == FD_DIRECTORY) { check_append_reader(257); ++saw_directory_sync; }
        else { check_append_reader(256); ++saw_temp_sync; }
    }
    if (fault.fsync_eintr) { --fault.fsync_eintr; return fail(EINTR); }
    int *error = descriptor_kind[fd] == FD_DIRECTORY ? &fault.directory_sync_error : &fault.file_sync_error;
    if (*error) { int e = *error; *error = 0; return fail(e); }
    return fsync(fd);
}

static int host_close(int fd)
{
    CHECK(fd >= 0 && fd < (int)(sizeof(descriptor_kind) / sizeof(descriptor_kind[0])));
    CHECK(descriptor_kind[fd] != FD_NONE);
    int inject = descriptor_kind[fd] == FD_TEMP_WRITE ? fault.close_error : 0;
    if (inject) fault.close_error = 0;
    descriptor_kind[fd] = FD_NONE;
    --descriptors;
    int result = close(fd);
    return inject ? fail(inject) : result;
}

static int host_renameat(int olddir, const char *oldname, int newdir, const char *newname)
{
    ++rename_calls;
    if (fault.rename_error) { int e = fault.rename_error; fault.rename_error = 0; return fail(e); }
    return renameat(olddir, oldname, newdir, newname);
}

static int host_fstatvfs(int fd, struct statvfs *out)
{
    int result = fstatvfs(fd, out);
    if (!result && fault.readonly) out->f_flag |= ST_RDONLY;
    return result;
}

static int host_faccessat(int fd, const char *name, int mode, int flags)
{
    if ((mode & W_OK) && fault.access_error) return fail(fault.access_error);
    return faccessat(fd, name, mode, flags);
}

static media_info item(media_type type, int number)
{
    media_info result;
    memset(&result, 0, sizeof(result));
    snprintf(result.file_name, sizeof(result.file_name), "20260101-%06d-010", number);
    result.type = type;
    result.file_type = type == FILE_TYPE_SD_ALARM ? TEXT_TYPE : VIDEO_TYPE;
    result.mode = 6; /* Preserve old REC_MODE_TUYA, not file_api's 0/1 mode enum. */
    result.ch = (char)(number % 4);
    result.is_new = number % 2;
    result.is_lock = (number % 3) == 0;
    /* Native padding is legacy disk data, not a validation field. */
    ((unsigned char *)&result)[27] = 0xa5;
    ((unsigned char *)&result)[33] = 0xb6;
    ((unsigned char *)&result)[34] = 0xc7;
    ((unsigned char *)&result)[35] = 0xd8;
    return result;
}

static char directories[4][128];
static void paths_init(void)
{
    for (int n = 0; n < 4; ++n) {
        snprintf(directories[n], sizeof(directories[n]), "./category-%d", n);
        CHECK(mkdir(directories[n], 0700) == 0);
    }
}

static void write_records(media_type type, int count)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/.config", directories[type - FILE_TYPE_SD_CALL]);
    int fd = open(path, O_CREAT | O_TRUNC | O_WRONLY, 0600);
    CHECK(fd >= 0);
    for (int n = 0; n < count; ++n) {
        media_info info = item(type, n);
        CHECK(write(fd, &info, sizeof(info)) == sizeof(info));
    }
    CHECK(close(fd) == 0);
}

static void overwrite(media_type type, int index, const media_info *info)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/.config", directories[type - FILE_TYPE_SD_CALL]);
    int fd = open(path, O_WRONLY);
    CHECK(fd >= 0);
    CHECK(pwrite(fd, info, sizeof(*info), (off_t)index * sizeof(*info)) == sizeof(*info));
    CHECK(close(fd) == 0);
}

static void assert_raw(media_type type, int index, const media_info *expected)
{
    char path[160];
    snprintf(path, sizeof(path), "%s/.config", directories[type - FILE_TYPE_SD_CALL]);
    int fd = open(path, O_RDONLY);
    media_info actual;
    CHECK(fd >= 0);
    CHECK(pread(fd, &actual, sizeof(actual), (off_t)index * sizeof(actual)) == sizeof(actual));
    CHECK(memcmp(&actual, expected, sizeof(actual)) == 0);
    CHECK(close(fd) == 0);
}

static void assert_disk_count(media_type type, int count)
{
    char path[160];
    struct stat st;
    snprintf(path, sizeof(path), "%s/.config", directories[type - FILE_TYPE_SD_CALL]);
    CHECK(stat(path, &st) == 0);
    CHECK(st.st_size == (off_t)count * (off_t)sizeof(media_info));
}

static int open_records(media_type type, int count)
{
    write_records(type, count);
    return record_index_open(type, directories[type - FILE_TYPE_SD_CALL]);
}

static void check_number(const media_record_snapshot *snapshot, media_type type, int number)
{
    media_info expected = item(type, number);
    CHECK(snapshot->index == number);
    CHECK(memcmp(&snapshot->info, &expected, sizeof(expected)) == 0);
    CHECK(snapshot->epoch != 0 && snapshot->revision != 0);
}

static void test_empty(void)
{
    CHECK(sizeof(media_info) == 40 && offsetof(media_info, type) == 28);
    CHECK(offsetof(media_info, is_lock) == 32 && offsetof(media_info, file_type) == 36);
    CHECK(record_index_close_all() == 0);
    CHECK(record_index_is_type(FILE_TYPE_SD_CALL));
    CHECK(record_index_is_type(FILE_TYPE_SD_ALARM));
    CHECK(!record_index_is_type(FILE_TYPE_SD_PHOTO));
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_CLOSED);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == -ENODEV);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_READY);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 1) == 0);
    media_record_snapshot snap;
    int total = -1;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 0, &snap) == -ERANGE);
    CHECK(record_index_read(FILE_TYPE_SD_CALL, -1, &snap) == -ERANGE);
    CHECK(record_index_page(FILE_TYPE_SD_CALL, 0, 0, NULL, &total) == 0 && total == 0);
    CHECK(record_index_page(FILE_TYPE_SD_CALL, -1, 1, &snap, &total) == -EINVAL);
    CHECK(record_index_page(FILE_TYPE_SD_CALL, 0, -1, &snap, &total) == -EINVAL);
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 0, NULL) == -EINVAL);
    CHECK(record_index_open(FILE_TYPE_SD_PHOTO, directories[0]) == -EINVAL);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, "./missing-dir") < 0);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_FAULT);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) < 0);
    CHECK(access("./category-0/.config", F_OK) < 0 && errno == ENOENT);
}

static void test_raw(void)
{
    for (int n = 0; n < 4; ++n) {
        media_type type = FILE_TYPE_SD_CALL + n;
        CHECK(open_records(type, SD_RECORD_MAX) == 0);
        CHECK(record_index_count(type, 0) == SD_RECORD_MAX);
        CHECK(record_index_count(type, 1) == SD_RECORD_MAX / 2);
        media_record_snapshot snap;
        CHECK(record_index_read(type, SD_RECORD_MAX - 1, &snap) == 0);
        check_number(&snap, type, SD_RECORD_MAX - 1);
        CHECK(record_index_read(type, 0, &snap) == 0);
        check_number(&snap, type, 0);
        assert_raw(type, 0, &snap.info);
    }
    CHECK(max_read_size <= RECORD_INDEX_STREAM_ENTRIES * sizeof(media_info));
    CHECK(descriptors <= 8);
}

static void test_linear_scan(void)
{
    const int sizes[] = {0, 1, 127, 128, 129, 255, 256, 511, 512, 513, 640, 641, 1025, SD_RECORD_MAX};
    for (unsigned k = 0; k < sizeof(sizes) / sizeof(*sizes); ++k) {
        const int count = sizes[k];
        write_records(FILE_TYPE_SD_CALL, count);
        pread_calls = 0;
        scan_next = 0;
        trace_scan = 1;
        CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
        trace_scan = 0;
        CHECK(scan_next == (off_t)count * (off_t)sizeof(media_info));
        CHECK(pread_calls == (count + RECORD_INDEX_STREAM_ENTRIES - 1) / RECORD_INDEX_STREAM_ENTRIES);
        CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == count);
        CHECK(record_index_count(FILE_TYPE_SD_CALL, 1) == count / 2);
        pread_calls = 0;
        int first = count ? ((count - 1) / RECORD_INDEX_PAGE_ENTRIES + 1 - RECORD_INDEX_PAGES_PER_TYPE) * RECORD_INDEX_PAGE_ENTRIES : 0;
        for (int i = count - 1; i >= 0 && i >= first; --i) {
            media_record_snapshot snap;
            CHECK(record_index_read(FILE_TYPE_SD_CALL, i, &snap) == 0);
            check_number(&snap, FILE_TYPE_SD_CALL, i);
        }
        CHECK(pread_calls == 0);
    }
    /* Reject a bad entry in an older, uncached block before publication. */
    media_info bad = item(FILE_TYPE_SD_CALL, 0);
    strcpy(bad.file_name, "a/b");
    overwrite(FILE_TYPE_SD_CALL, 0, &bad);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == -EBADMSG);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 1) == -EBADMSG);
}

static void test_boundaries(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 800) == 0);
    const int boundaries[] = {0, 127, 128, 255, 256, 511, 512, 799};
    media_record_snapshot held, snap, page[50];
    int total;
    pread_calls = 0;
    CHECK(record_index_page(FILE_TYPE_SD_CALL, 0, 50, page, &total) == 50 && pread_calls == 0);
    for (int n = 0; n < 1000; ++n) CHECK(record_index_count(FILE_TYPE_SD_CALL, n & 1) == ((n & 1) ? 400 : 800));
    CHECK(pread_calls == 0);
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 128, &held) == 0);
    for (unsigned n = 0; n < sizeof(boundaries) / sizeof(boundaries[0]); ++n) {
        CHECK(record_index_read(FILE_TYPE_SD_CALL, boundaries[n], &snap) == 0);
        check_number(&snap, FILE_TYPE_SD_CALL, boundaries[n]);
    }
    check_number(&held, FILE_TYPE_SD_CALL, 128);
    CHECK(record_index_validate(&held, &snap) == 0);
    for (int offset = 0; offset < 800; offset += 31) {
        pread_calls = 0;
        int count = record_index_page(FILE_TYPE_SD_CALL, offset, 50, page, &total);
        CHECK(total == 800 && count == (800 - offset < 50 ? 800 - offset : 50));
        CHECK(pread_calls <= 2);
        for (int n = 0; n < count; ++n) check_number(&page[n], FILE_TYPE_SD_CALL, 799 - offset - n);
    }
    CHECK(record_index_page(FILE_TYPE_SD_CALL, INT_MAX, 50, page, &total) == 0 && total == 800);
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 800, &snap) == -ERANGE);
    CHECK(record_index_read(FILE_TYPE_SD_CALL, INT_MAX, &snap) == -ERANGE);
}

static void test_capacity(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, SD_RECORD_MAX) == 0);
    media_info extra = item(FILE_TYPE_SD_CALL, SD_RECORD_MAX);
    CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, NULL) == -ENOSPC);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == SD_RECORD_MAX);
    CHECK(rename_calls == 0);
    assert_disk_count(FILE_TYPE_SD_CALL, SD_RECORD_MAX);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == SD_RECORD_MAX);
}

static void test_corrupt(void)
{
    write_records(FILE_TYPE_SD_CALL, 2);
    const char *path = "./category-0/.config";
    int fd = open(path, O_WRONLY | O_APPEND);
    CHECK(fd >= 0 && write(fd, "x", 1) == 1 && close(fd) == 0);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) < 0);
    struct stat st;
    CHECK(stat(path, &st) == 0 && st.st_size == 81);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_FAULT);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) < 0);
    write_records(FILE_TYPE_SD_CALL, SD_RECORD_MAX + 1);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == -EFBIG);
    assert_disk_count(FILE_TYPE_SD_CALL, SD_RECORD_MAX + 1);
    CHECK(unlink(path) == 0 && mkfifo(path, 0600) == 0);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) < 0);
    CHECK(lstat(path, &st) == 0 && S_ISFIFO(st.st_mode));
    CHECK(unlink(path) == 0 && symlink("../untouched", path) == 0);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) < 0);
    CHECK(lstat(path, &st) == 0 && S_ISLNK(st.st_mode));
    CHECK(unlink(path) == 0 && mkdir(path, 0700) == 0);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) < 0);
    CHECK(lstat(path, &st) == 0 && S_ISDIR(st.st_mode));
    CHECK(open_records(FILE_TYPE_SD_MSG, 3) == 0); /* Category fault is isolated. */
    CHECK(record_index_count(FILE_TYPE_SD_MSG, 0) == 3);
}

static void test_unsafe(void)
{
    for (int n = 0; n < 9; ++n) {
        media_info bad = item(FILE_TYPE_SD_CALL, 0);
        switch (n) {
        case 0: memset(bad.file_name, 'x', sizeof(bad.file_name)); break;
        case 1: bad.file_name[0] = '\0'; break;
        case 2: strcpy(bad.file_name, "../outside"); break;
        case 3: strcpy(bad.file_name, ".config"); break;
        case 4: strcpy(bad.file_name, "a/b"); break;
        case 5: strcpy(bad.file_name, ".."); break;
        case 6: bad.type = FILE_TYPE_SD_MSG; break;
        case 7: bad.file_type = (record_file_type)99; break;
        default: bad.file_type = (record_file_type)-1; break;
        }
        write_records(FILE_TYPE_SD_CALL, 1);
        overwrite(FILE_TYPE_SD_CALL, 0, &bad);
        CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) < 0);
        assert_raw(FILE_TYPE_SD_CALL, 0, &bad);
        CHECK(open_records(FILE_TYPE_SD_CALL, 0) == 0);
        CHECK(record_index_append(FILE_TYPE_SD_CALL, &bad, NULL) == -EINVAL);
        CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 0);
    }
}

static void test_snapshots(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 300) == 0);
    media_record_snapshot held, next, stale;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 0, &held) == 0);
    CHECK(record_index_step(&held, -1, &next) == -ERANGE);
    CHECK(record_index_step(&held, 128, &next) == 0 && next.index == 128);
    CHECK(record_index_step_wrap(&held, -1, &next) == 0 && next.index == 299);
    CHECK(record_index_step_wrap(&held, INT_MIN, &next) == 0 && next.index >= 0 && next.index < 300);
    CHECK(record_index_step(&held, INT_MAX, &next) == -ERANGE);
    stale = held;
    stale.info.ch++;
    CHECK(record_index_validate(&stale, &next) == -ESTALE);
    media_info extra = item(FILE_TYPE_SD_CALL, 300);
    CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, &next) == 0);
    CHECK(record_index_validate(&held, &next) == -ESTALE);
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 0, &held) == 0);
    CHECK(record_index_close(FILE_TYPE_SD_CALL) == 0);
    CHECK(record_index_validate(&held, &next) == -ESTALE);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
    CHECK(record_index_validate(&held, &next) == -ESTALE);
}

static void test_append(void)
{
    CHECK(record_index_open(FILE_TYPE_SD_ALARM, directories[3]) == 0);
    media_info metadata = item(FILE_TYPE_SD_ALARM, 1);
    media_record_snapshot first, second;
    CHECK(record_index_append(FILE_TYPE_SD_ALARM, &metadata, &first) == 0);
    CHECK(record_index_append(FILE_TYPE_SD_ALARM, &metadata, &second) == 0);
    CHECK(first.index == 0 && second.index == 1 && first.revision != second.revision);
    CHECK(record_index_validate(&first, &first) == -ESTALE);
    CHECK(record_index_validate(&second, &second) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_ALARM, 0) == 2);
    CHECK(record_index_count(FILE_TYPE_SD_ALARM, 1) == 2);
    CHECK(record_index_close(FILE_TYPE_SD_ALARM) == 0);
    CHECK(record_index_open(FILE_TYPE_SD_ALARM, directories[3]) == 0);
    assert_raw(FILE_TYPE_SD_ALARM, 0, &metadata);
    assert_raw(FILE_TYPE_SD_ALARM, 1, &metadata);
    CHECK(record_index_count(FILE_TYPE_SD_ALARM, 0) == 2);
}

static void test_mark_read(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 257) == 0);
    media_record_snapshot snap, stale;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 127, &snap) == 0);
    stale = snap;
    CHECK(record_index_mark_read(&snap, &snap) == 0);
    CHECK(snap.info.is_new == 0 && snap.info.is_lock == stale.info.is_lock);
    CHECK(record_index_validate(&stale, &stale) == -ESTALE);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 1) == 127);
    media_info expected = item(FILE_TYPE_SD_CALL, 127);
    expected.is_new = 0;
    assert_raw(FILE_TYPE_SD_CALL, 127, &expected);
    int renames = rename_calls;
    uint64_t revision = snap.revision;
    CHECK(record_index_mark_read(&snap, &snap) == 0);
    CHECK(rename_calls == renames && snap.revision == revision);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 1) == 127);
}

typedef struct { int calls, error_index, retain_even, directory_fd; } removal_context;
static int remove_callback(const media_info *info, int index, void *opaque)
{
    removal_context *ctx = opaque;
    ++ctx->calls;
    if (index == ctx->error_index) return -EACCES;
    if (ctx->retain_even && !(index & 1)) return 1;
    if (ctx->directory_fd >= 0 && info->file_type != TEXT_TYPE)
        return unlinkat(ctx->directory_fd, info->file_name, 0) == 0 ? 0 : -errno;
    return 0;
}

static void create_media(media_type type, int count)
{
    int directory = open(directories[type - FILE_TYPE_SD_CALL], O_RDONLY | O_DIRECTORY);
    CHECK(directory >= 0);
    for (int n = 0; n < count; ++n) {
        media_info info = item(type, n);
        int fd = openat(directory, info.file_name, O_CREAT | O_WRONLY, 0600);
        CHECK(fd >= 0 && write(fd, "media", 5) == 5 && close(fd) == 0);
    }
    CHECK(close(directory) == 0);
}

static void test_remove(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 3) == 0);
    create_media(FILE_TYPE_SD_CALL, 3);
    removal_context ctx = {.error_index = -1, .directory_fd = open(directories[0], O_RDONLY | O_DIRECTORY)};
    CHECK(ctx.directory_fd >= 0);
    media_record_snapshot snap, stale;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 1, &snap) == 0);
    stale = snap;
    CHECK(record_index_remove(&snap, remove_callback, &ctx) == 0);
    CHECK(ctx.calls == 1 && record_index_count(FILE_TYPE_SD_CALL, 0) == 2);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 1) == 0);
    CHECK(record_index_remove(&stale, remove_callback, &ctx) == -ESTALE && ctx.calls == 1);
    media_info expected = item(FILE_TYPE_SD_CALL, 2);
    assert_raw(FILE_TYPE_SD_CALL, 1, &expected);
    CHECK(close(ctx.directory_fd) == 0);
    CHECK(open_records(FILE_TYPE_SD_ALARM, 1) == 0);
    media_info duplicate = item(FILE_TYPE_SD_ALARM, 0);
    CHECK(record_index_append(FILE_TYPE_SD_ALARM, &duplicate, &snap) == 0);
    ctx = (removal_context){.error_index = -1, .directory_fd = -1};
    CHECK(record_index_remove(&snap, remove_callback, &ctx) == 0 && ctx.calls == 1);
    CHECK(record_index_remove(&snap, remove_callback, &ctx) == -ESTALE && ctx.calls == 1);
    CHECK(record_index_count(FILE_TYPE_SD_ALARM, 0) == 1);
}

static void test_bulk(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 1025) == 0);
    removal_context ctx = {.error_index = 255, .retain_even = 1, .directory_fd = -1};
    int removed = -1;
    CHECK(record_index_remove_where(FILE_TYPE_SD_CALL, remove_callback, &ctx, &removed) == -EACCES);
    CHECK(ctx.calls == 1025 && removed == 511);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 514 && record_index_count(FILE_TYPE_SD_CALL, 1) == 1);
    CHECK(rename_calls == 1);
    media_info expected = item(FILE_TYPE_SD_CALL, 255);
    assert_raw(FILE_TYPE_SD_CALL, 128, &expected);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 514);
    ctx = (removal_context){.error_index = -1, .directory_fd = -1};
    fault.rename_error = EIO;
    CHECK(record_index_remove_where(FILE_TYPE_SD_CALL, remove_callback, &ctx, &removed) == -EIO);
    CHECK(removed == 514 && record_index_count(FILE_TYPE_SD_CALL, 0) == 514);
    assert_disk_count(FILE_TYPE_SD_CALL, 514);
}

static void test_bulk_max(void)
{
    CHECK(open_records(FILE_TYPE_SD_ALARM, SD_RECORD_MAX) == 0);
    removal_context ctx = {.error_index = SD_RECORD_MAX - 1, .retain_even = 1, .directory_fd = -1};
    int removed;
    CHECK(record_index_remove_where(FILE_TYPE_SD_ALARM, remove_callback, &ctx, &removed) == -EACCES);
    CHECK(removed == SD_RECORD_MAX / 2 - 1 && ctx.calls == SD_RECORD_MAX);
    CHECK(record_index_count(FILE_TYPE_SD_ALARM, 0) == SD_RECORD_MAX / 2 + 1);
    CHECK(record_index_count(FILE_TYPE_SD_ALARM, 1) == 1);
    media_info expected = item(FILE_TYPE_SD_ALARM, SD_RECORD_MAX - 1);
    assert_raw(FILE_TYPE_SD_ALARM, SD_RECORD_MAX / 2, &expected);
    CHECK(rename_calls == 1);
    CHECK(record_index_open(FILE_TYPE_SD_ALARM, directories[3]) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_ALARM, 0) == SD_RECORD_MAX / 2 + 1);
    ctx = (removal_context){.error_index = -1, .directory_fd = -1};
    CHECK(record_index_remove_where(FILE_TYPE_SD_ALARM, remove_callback, &ctx, &removed) == 0);
    CHECK(removed == SD_RECORD_MAX / 2 + 1 && record_index_count(FILE_TYPE_SD_ALARM, 0) == 0);
    assert_disk_count(FILE_TYPE_SD_ALARM, 0);
}

static void test_short_io(void)
{
    write_records(FILE_TYPE_SD_CALL, 600);
    fault.open_eintr = 1;
    fault.pread_eintr = 3;
    fault.short_read = 13;
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
    fault.write_eintr = 3;
    fault.fsync_eintr = 2;
    fault.short_write = 7;
    media_info extra = item(FILE_TYPE_SD_CALL, 600);
    CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, NULL) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 601);
    assert_raw(FILE_TYPE_SD_CALL, 600, &extra);
    CHECK(max_read_size <= 512 * sizeof(media_info) && max_write_size <= 512 * sizeof(media_info));
    CHECK(record_index_close(FILE_TYPE_SD_CALL) == 0);
    fault.read_eof = 1;
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) < 0);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_FAULT);
    assert_disk_count(FILE_TYPE_SD_CALL, 601);
    fault.short_read = 0;
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
    fault.read_error = EIO;
    media_record_snapshot snap;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 0, &snap) == -EIO);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == -EIO);
}

static void test_write_errors(void)
{
    for (int n = 0; n < 6; ++n) {
        memset(&fault, 0, sizeof(fault));
        CHECK(open_records(FILE_TYPE_SD_CALL, 3) == 0);
        media_record_snapshot held;
        CHECK(record_index_read(FILE_TYPE_SD_CALL, 1, &held) == 0);
        switch (n) {
        case 0: fault.write_error = ENOSPC; break;
        case 1: fault.write_zero = 1; break;
        case 2: fault.file_sync_error = EIO; break;
        case 3: fault.rename_error = EIO; break;
        case 4: fault.close_error = EIO; break;
        default: fault.read_eof = 1; break;
        }
        media_info extra = item(FILE_TYPE_SD_CALL, 3);
        CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, NULL) < 0);
        assert_disk_count(FILE_TYPE_SD_CALL, 3);
        assert_raw(FILE_TYPE_SD_CALL, 1, &held.info);
        if (n != 5) {
            CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 3);
            CHECK(record_index_validate(&held, &held) == 0);
        } else CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_FAULT);
    }
}

static void test_readonly(void)
{
    for (int n = 0; n < 5; ++n) {
        memset(&fault, 0, sizeof(fault));
        write_records(FILE_TYPE_SD_CALL, 3);
        if (n == 0) fault.readonly = 1;
        if (n == 1) fault.access_error = EACCES;
        CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
        if (n < 2) CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_READ_ONLY);
        else { fault.temp_error = n == 2 ? EROFS : n == 3 ? EACCES : EPERM; fault.temp_error_count = 1; }
        media_record_snapshot snap;
        CHECK(record_index_read(FILE_TYPE_SD_CALL, 1, &snap) == 0);
        removal_context ctx = {.error_index = -1, .directory_fd = -1};
        CHECK(record_index_remove(&snap, remove_callback, &ctx) < 0 && ctx.calls == 0);
        CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_READ_ONLY);
        CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 3);
        memset(&fault, 0, sizeof(fault));
        media_info extra = item(FILE_TYPE_SD_CALL, 3);
        CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, NULL) < 0); /* sticky until reload */
        CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
        CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, NULL) == 0);
    }
}

static void test_durability(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 3) == 0);
    media_info extra = item(FILE_TYPE_SD_CALL, 3);
    media_record_snapshot snap, stale;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 1, &stale) == 0);
    fault.directory_sync_error = EIO;
    CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, &snap) == -EUCLEAN);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_DURABILITY_UNCONFIRMED);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 4 && snap.index == 3);
    CHECK(record_index_validate(&snap, &snap) == 0);
    CHECK(record_index_validate(&stale, &stale) == -ESTALE);
    assert_disk_count(FILE_TYPE_SD_CALL, 4);
    CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, NULL) == -EROFS);
    removal_context ctx = {.error_index = -1, .directory_fd = -1};
    CHECK(record_index_remove(&snap, remove_callback, &ctx) < 0 && ctx.calls == 0);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_DURABILITY_UNCONFIRMED);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 4);
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 1, &snap) == 0);
    fault.directory_sync_error = EIO;
    CHECK(record_index_mark_read(&snap, &snap) == -EUCLEAN && snap.info.is_new == 0);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 1) == 1);
}

static void test_full_delete(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 3) == 0);
    create_media(FILE_TYPE_SD_CALL, 3);
    removal_context ctx = {.error_index = -1, .directory_fd = open(directories[0], O_RDONLY | O_DIRECTORY)};
    CHECK(ctx.directory_fd >= 0);
    media_record_snapshot snap;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 1, &snap) == 0);
    fault.temp_error = ENOSPC; fault.temp_error_count = 1;
    CHECK(record_index_remove(&snap, remove_callback, &ctx) == 0);
    CHECK(ctx.calls == 1 && record_index_count(FILE_TYPE_SD_CALL, 0) == 2);
    fault.temp_error_count = 2;
    int removed;
    CHECK(record_index_remove_where(FILE_TYPE_SD_CALL, remove_callback, &ctx, &removed) == -ENOSPC);
    CHECK(removed == 2 && record_index_count(FILE_TYPE_SD_CALL, 0) == 2);
    assert_disk_count(FILE_TYPE_SD_CALL, 2);
    CHECK(close(ctx.directory_fd) == 0);
}

static void test_pinned_dir(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 1) == 0);
    CHECK(rename(directories[0], "./old-category") == 0 && mkdir(directories[0], 0700) == 0);
    media_info extra = item(FILE_TYPE_SD_CALL, 1);
    CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, NULL) == 0);
    struct stat st;
    CHECK(stat("./old-category/.config", &st) == 0 && st.st_size == 80);
    CHECK(access("./category-0/.config", F_OK) < 0 && errno == ENOENT);
    CHECK(record_index_close(FILE_TYPE_SD_CALL) == 0);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 0);
    int fd = open("./category-0/.config.tmp.leftover", O_CREAT | O_WRONLY, 0600);
    CHECK(fd >= 0 && write(fd, &extra, sizeof(extra)) == sizeof(extra) && close(fd) == 0);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 0);
    CHECK(access("./category-0/.config.tmp.leftover", F_OK) == 0);
}

static void *reader_thread(void *opaque)
{
    media_type type = (media_type)(intptr_t)opaque;
    for (int n = 0; n < 160; ++n) {
        media_record_snapshot page[50], copy;
        int total;
        int count = record_index_page(type, 0, 50, page, &total);
        CHECK(count > 0 && count <= 50 && total >= 256);
        for (int k = 0; k < count; ++k) {
            CHECK(page[k].index == total - 1 - k);
            CHECK(page[k].revision == page[0].revision && page[k].epoch == page[0].epoch);
        }
        int result = record_index_validate(&page[0], &copy);
        CHECK(result == 0 || result == -ESTALE);
    }
    return NULL;
}

static void *writer_thread(void *opaque)
{
    media_type type = (media_type)(intptr_t)opaque;
    for (int n = 256; n < 280; ++n) {
        media_info extra = item(type, n);
        CHECK(record_index_append(type, &extra, NULL) == 0);
    }
    return NULL;
}

static void test_concurrent(void)
{
    pthread_t threads[4];
    CHECK(open_records(FILE_TYPE_SD_CALL, 256) == 0);
    CHECK(open_records(FILE_TYPE_SD_MSG, 256) == 0);
    CHECK(pthread_create(&threads[0], NULL, reader_thread, (void *)(intptr_t)FILE_TYPE_SD_CALL) == 0);
    CHECK(pthread_create(&threads[1], NULL, writer_thread, (void *)(intptr_t)FILE_TYPE_SD_CALL) == 0);
    CHECK(pthread_create(&threads[2], NULL, reader_thread, (void *)(intptr_t)FILE_TYPE_SD_MSG) == 0);
    CHECK(pthread_create(&threads[3], NULL, writer_thread, (void *)(intptr_t)FILE_TYPE_SD_MSG) == 0);
    for (int n = 0; n < 4; ++n) CHECK(pthread_join(threads[n], NULL) == 0);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 280 && record_index_count(FILE_TYPE_SD_MSG, 0) == 280);
    assert_disk_count(FILE_TYPE_SD_CALL, 280);
    assert_disk_count(FILE_TYPE_SD_MSG, 280);
}

static void test_append_readers(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 256) == 0);
    media_info extra = item(FILE_TYPE_SD_CALL, 256);
    observe_append = 1;
    CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, NULL) == 0);
    observe_append = 0;
    CHECK(saw_write >= 2 && saw_temp_sync == 1 && saw_directory_sync == 1);
    assert_disk_count(FILE_TYPE_SD_CALL, 257);
}

static void test_cleanup(void)
{
    for (int n = 0; n < 30; ++n) {
        CHECK(open_records(FILE_TYPE_SD_CALL, 3) == 0);
        CHECK(record_index_close(FILE_TYPE_SD_CALL) == 0);
        CHECK(record_index_close(FILE_TYPE_SD_CALL) == 0);
        CHECK(descriptors == 0);
        fault.config_error = EACCES;
        CHECK(record_index_open(FILE_TYPE_SD_CALL, directories[0]) == -EACCES);
        CHECK(descriptors == 0);
        CHECK(record_index_close_all() == 0 && descriptors == 0);
        memset(&fault, 0, sizeof(fault));
    }
    CHECK(peak_descriptors <= 3);
}

static void test_external_change(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 600) == 0);
    CHECK(truncate("./category-0/.config", sizeof(media_info)) == 0);
    media_record_snapshot snap;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 0, &snap) < 0);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_FAULT);
    CHECK(open_records(FILE_TYPE_SD_CALL, 3) == 0);
    CHECK(rename("./category-0/.config", "./category-0/saved-config") == 0);
    write_records(FILE_TYPE_SD_CALL, 2);
    media_info extra = item(FILE_TYPE_SD_CALL, 3);
    CHECK(record_index_append(FILE_TYPE_SD_CALL, &extra, NULL) < 0);
    assert_disk_count(FILE_TYPE_SD_CALL, 2);
}

static void test_callback_errors(void)
{
    CHECK(open_records(FILE_TYPE_SD_CALL, 3) == 0);
    removal_context ctx = {.error_index = 1, .directory_fd = -1};
    media_record_snapshot snap;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 1, &snap) == 0);
    CHECK(record_index_remove(&snap, remove_callback, &ctx) == -EACCES);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_READY);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 3);
    CHECK(record_index_validate(&snap, &snap) == 0);
    ctx.error_index = -1;
    ctx.retain_even = 1;
    CHECK(record_index_read(FILE_TYPE_SD_CALL, 0, &snap) == 0);
    CHECK(record_index_remove(&snap, remove_callback, &ctx) == 1);
    fault.close_error = EIO;
    CHECK(record_index_remove(&snap, remove_callback, &ctx) == -EIO);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_READY);
    CHECK(record_index_count(FILE_TYPE_SD_CALL, 0) == 3);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    /* Each process gets its own fixture directory under the Python runner's temp. */
    char fixture[] = "case-XXXXXX";
    CHECK(mkdtemp(fixture) != NULL && chdir(fixture) == 0);
    paths_init();
    struct { const char *name; void (*test)(void); } cases[] = {
        {"empty", test_empty}, {"raw", test_raw}, {"boundaries", test_boundaries},
        {"linear-scan", test_linear_scan},
        {"capacity", test_capacity}, {"corrupt", test_corrupt}, {"unsafe", test_unsafe},
        {"snapshots", test_snapshots}, {"append", test_append}, {"mark-read", test_mark_read},
        {"remove", test_remove}, {"bulk", test_bulk}, {"short-io", test_short_io},
        {"write-errors", test_write_errors}, {"readonly", test_readonly},
        {"durability", test_durability}, {"full-delete", test_full_delete},
        {"pinned-dir", test_pinned_dir}, {"concurrent", test_concurrent},
        {"append-readers", test_append_readers},
        {"cleanup", test_cleanup}, {"external-change", test_external_change},
        {"callback-errors", test_callback_errors}, {"bulk-max", test_bulk_max}
    };
    for (unsigned n = 0; n < sizeof(cases) / sizeof(cases[0]); ++n) {
        if (!strcmp(argv[1], cases[n].name)) {
            cases[n].test();
            memset(&fault, 0, sizeof(fault));
            CHECK(record_index_close_all() == 0);
            CHECK(descriptors == 0);
            CHECK(peak_descriptors <= 10);
            printf("PASS %s\n", argv[1]);
            return 0;
        }
    }
    CHECK(0);
}
