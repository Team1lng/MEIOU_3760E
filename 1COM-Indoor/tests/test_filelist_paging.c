/* Real core, file-list, recording callbacks and SD lifecycle; only external
 * syscall, shell and vendor boundaries are replaced for host execution. */
#include <assert.h>
#include <dirent.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdarg.h>
#include <setjmp.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/vfs.h>
#include <unistd.h>

#ifndef APP_DEFAULT_PATH
#define APP_DEFAULT_PATH "./flash/"
#endif
#include "../src/include/api/file_api.h"
#include "../src/include/api/leo_api.h"
#undef Debug_Lib
#define Debug_Lib(...) ((void)0)
#undef SD_BASE_PATH
#define SD_BASE_PATH "./sd"
#undef SD_BASE_PATH0
#define SD_BASE_PATH0 "./sd0"
#undef SD_BASE_PATH2
#define SD_BASE_PATH2 "./sd2"

#define CHECK(c) do { if (!(c)) { fprintf(stderr, "FAIL %s:%d: %s (errno=%d)\n", __FILE__, __LINE__, #c, errno); exit(1); } } while (0)

static int index_test_openat(int, const char *, int, ...);
static int index_test_fsync(int);
static ssize_t index_test_write(int, const void *, size_t);
static int index_test_renameat(int, const char *, int, const char *);
static int index_test_fstatvfs(int, struct statvfs *);
#define openat index_test_openat
#define fsync index_test_fsync
#define write index_test_write
#define renameat index_test_renameat
#define fstatvfs index_test_fstatvfs
#include "../src/api/filelist/record_index.c"
#undef openat
#undef fsync
#undef write
#undef renameat
#undef fstatvfs

static int filelist_test_system(const char *);
static FILE *filelist_test_popen(const char *, const char *);
static int filelist_test_pclose(FILE *);
static int filelist_test_access(const char *, int);
static int filelist_test_stat(const char *, struct stat *);
static int filelist_test_nice(int increment) { CHECK(increment == 5); return increment; }
static int filelist_test_mount(const char *, const char *, const char *, unsigned long, const void *);
static int filelist_test_statfs(const char *, struct statfs *);
static int filelist_test_unlink(const char *);
static int filelist_test_remove(const char *);
static int filelist_test_rename(const char *, const char *);
static DIR *filelist_test_opendir(const char *);
static int filelist_test_usleep(useconds_t);
#define system filelist_test_system
#define popen filelist_test_popen
#define pclose filelist_test_pclose
#define access filelist_test_access
#define stat(...) filelist_test_stat(__VA_ARGS__)
#define nice filelist_test_nice
#define mount filelist_test_mount
#define statfs(...) filelist_test_statfs(__VA_ARGS__)
#define unlink filelist_test_unlink
#define remove filelist_test_remove
#define rename filelist_test_rename
#define opendir filelist_test_opendir
#define usleep filelist_test_usleep
static int filelist_test_business_lock(pthread_mutex_t *mutex);
#define pthread_mutex_lock filelist_test_business_lock
#include "../src/api/filelist/leo_filelist.c"
#undef pthread_mutex_lock
#undef stat
#undef nice
#include "../src/api/common/leo_record.c"
#undef SD_BASE_PATH
static int test_card_open(const char *device, int flags)
{
    CHECK(flags == (O_RDONLY | O_CLOEXEC));
    CHECK(!strcmp(device, MMCBLK_NAME) || !strcmp(device, MMCBLKP1_NAME) || !strcmp(device, MMCBLKP2_NAME));
    return open(!strcmp(device, MMCBLKP2_NAME) ? "part2.img" : "part1.img", flags);
}
#define open test_card_open
#include "../src/api/filelist/sdcard_partition.c"
#undef open
#undef SD_BASE_PATH
#define SD_BASE_PATH "./sd"
#undef system
#undef popen
#undef pclose
#undef access
#undef mount
#undef statfs
#undef unlink
#undef remove
#undef rename
#undef opendir
#undef usleep

/* Runtime contract checks allow the pre-migration production code to compile
 * and fail an assertion for its absent API, rather than fail at link time. */
extern int media_record_create(media_type, char, char, record_file_type, char *, size_t, media_record_snapshot *) __attribute__((weak));
extern int media_record_read(media_type, int, media_record_snapshot *) __attribute__((weak));
extern int media_record_page(media_type, int, int, media_record_snapshot *, int *) __attribute__((weak));
extern int media_record_validate(const media_record_snapshot *, media_record_snapshot *) __attribute__((weak));
extern int media_record_step_wrap(const media_record_snapshot *, int, media_record_snapshot *) __attribute__((weak));
extern int media_record_mark_read(const media_record_snapshot *, media_record_snapshot *) __attribute__((weak));
extern int media_record_delete(const media_record_snapshot *) __attribute__((weak));
extern int media_record_count(media_type, int) __attribute__((weak));
extern void media_record_prepare_unmount(void) __attribute__((weak));
extern int media_record_reload_ready(void) __attribute__((weak));
extern int delete_media_result(void) __attribute__((weak));

static size_t allocation_total, allocation_largest;
static int physical_unlinks, index_renames, statfs_calls;
static int tuya_statfs_calls, tuya_stops;
static int fail_unlink, fail_temp, fail_index_write, fail_directory_sync, fail_index_rename;
static int read_only, fail_mount, fail_tuya_mount, fail_statfs, media_rename_error;
static int require_closed, mount_present, tuya_mount_present, valid_partition = 1;
static int device_present = 1, jpg_queued, jpg_succeeds = 1, mutation_during_rename;
static int free_mib = 100, free_after_unlinks = -1;
static int fs_type = 0x4d44;
static int media_access_error;
static int unlink_failures_left = -1;
static int missing_mount_directory;
static int pause_index_open, scan_paused, release_scan;
static int insert_events, eject_events, scan_dialogs, format_errors;
static int pause_space, space_paused, release_space;
static int small_partition, index_opens;
static int cached_mounts, ordinary_mounts, reject_usefree, expect_badges;
static pthread_mutex_t unlink_gate = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t unlink_condition = PTHREAD_COND_INITIALIZER;
static int block_unlink, unlink_entered, allow_unlink;
static int remove_order[4096];
static char unlink_name[FILE_NAME_MAX];
static char last_jpg[MEDIA_PATH_MAX], last_video[MEDIA_PATH_MAX];
static jmp_buf task_end;
static int run_task_once;

/* Deterministic scheduling at real mutex boundaries. These gates only delay
 * a caller; the production request/worker functions and pthread locks run. */
static pthread_mutex_t format_schedule_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t format_schedule_condition = PTHREAD_COND_INITIALIZER;
static _Thread_local int pause_request_lock, pause_format_completion;
static int request_paused, release_request, completion_paused, release_completion;

static void format_schedule_pause(int *paused, int *release)
{
    CHECK(!pthread_mutex_lock(&format_schedule_mutex));
    *paused = 1;
    CHECK(!pthread_cond_broadcast(&format_schedule_condition));
    while (!*release) CHECK(!pthread_cond_wait(&format_schedule_condition, &format_schedule_mutex));
    CHECK(!pthread_mutex_unlock(&format_schedule_mutex));
}
static void format_schedule_wait(int *paused)
{
    CHECK(!pthread_mutex_lock(&format_schedule_mutex));
    while (!*paused) CHECK(!pthread_cond_wait(&format_schedule_condition, &format_schedule_mutex));
    CHECK(!pthread_mutex_unlock(&format_schedule_mutex));
}
static void format_schedule_release(int *release)
{
    CHECK(!pthread_mutex_lock(&format_schedule_mutex));
    *release = 1;
    CHECK(!pthread_cond_broadcast(&format_schedule_condition));
    CHECK(!pthread_mutex_unlock(&format_schedule_mutex));
}
static int filelist_test_business_lock(pthread_mutex_t *mutex)
{
    if (pause_request_lock && mutex == &record_business_mutex) {
        pause_request_lock = 0;
        format_schedule_pause(&request_paused, &release_request);
    }
    return pthread_mutex_lock(mutex);
}

static int failed(int error) { errno = error; return -1; }
static const char *directory_for(media_type type)
{
    switch (type) {
    case FILE_TYPE_SD_CALL: return SD_CALL_PATH;
    case FILE_TYPE_SD_MSG: return SD_MSG_PATH;
    case FILE_TYPE_SD_MOTION: return SD_MOTION_PATH;
    case FILE_TYPE_SD_ALARM: return SD_ALARM_PATH;
    case FILE_TYPE_SD_PHOTO: return SD_PHOTO_PATH;
    case FILE_TYPE_SD_VIDEO: return SD_VIDEO_PATH;
    case FILE_TYPE_FLASH_PHOTO: return FLASH_PHOTO_PATH;
    default: CHECK(0); return NULL;
    }
}
static void touch_path(const char *path)
{
    FILE *fp = fopen(path, "wb"); CHECK(fp != NULL);
    CHECK(fputs("media", fp) >= 0); CHECK(fclose(fp) == 0);
}
static media_info fixture_item(media_type type, int number, record_file_type file_type)
{
    media_info info;
    memset(&info, 0, sizeof(info));
    const char *suffix = file_type == VIDEO_TYPE ? ".AVI" : file_type == PHOTO_TYPE ? ".JPG" : "";
    CHECK(snprintf(info.file_name, sizeof(info.file_name), "20260101-%06d-110%s", number, suffix) < (int)sizeof(info.file_name));
    info.type = type; info.ch = 1; info.mode = REC_MODE_MANUAL;
    info.is_new = 1; info.file_type = file_type;
    return info;
}
static void legacy_records(media_type type, int count, record_file_type file_type, int locked, int files)
{
    char path[MEDIA_PATH_MAX];
    snprintf(path, sizeof(path), "%s.config", directory_for(type));
    FILE *fp = fopen(path, "wb"); CHECK(fp != NULL);
    for (int n = 0; n < count; ++n) {
        media_info info = fixture_item(type, n, file_type);
        info.is_lock = locked == 1 || (locked == 2 && n != 2);
        CHECK(fwrite(&info, sizeof(info), 1, fp) == 1);
        if (files && file_type != TEXT_TYPE) {
            snprintf(path, sizeof(path), "%s%s", directory_for(type), info.file_name);
            touch_path(path);
        }
    }
    CHECK(fclose(fp) == 0);
}
static void initialize_mounted(void)
{
    media_file_list_init();
    sd_card_inserted = 1;
    CHECK(mount_mmcblk());
    sd_file_create();
}
static int index_test_openat(int dir, const char *path, int flags, ...)
{
    mode_t mode = 0;
    if (flags & O_CREAT) { va_list ap; va_start(ap, flags); mode = va_arg(ap, int); va_end(ap); }
    if (!strcmp(path, ".config")) ++index_opens;
    if (pause_index_open && !strcmp(path, ".config")) {
        pause_index_open = 0;
        format_schedule_pause(&scan_paused, &release_scan);
    }
    if ((flags & O_CREAT) && fail_temp) return failed(fail_temp);
    return openat(dir, path, flags, mode);
}
static int index_test_fsync(int fd)
{
    struct stat st; CHECK(fstat(fd, &st) == 0);
    if (S_ISDIR(st.st_mode) && fail_directory_sync) {
        int e = fail_directory_sync; fail_directory_sync = 0; return failed(e);
    }
    return fsync(fd);
}
static ssize_t index_test_write(int fd, const void *buffer, size_t count)
{
    if (fail_index_write) { int e = fail_index_write; fail_index_write = 0; return failed(e); }
    return write(fd, buffer, count);
}
static int index_test_renameat(int from, const char *old, int to, const char *name)
{
    if (fail_index_rename) { int e = fail_index_rename; fail_index_rename = 0; return failed(e); }
    ++index_renames;
    return renameat(from, old, to, name);
}
static int index_test_fstatvfs(int fd, struct statvfs *fs)
{
    int result = fstatvfs(fd, fs);
    if (!result && read_only) fs->f_flag |= ST_RDONLY;
    return result;
}
static void delete_tree(const char *path)
{
    struct stat st; if (lstat(path, &st) != 0) return;
    if (!S_ISDIR(st.st_mode)) { CHECK(unlink(path) == 0); return; }
    DIR *dir = opendir(path); CHECK(dir != NULL);
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (!strcmp(entry->d_name, ".") || !strcmp(entry->d_name, "..")) continue;
        char child[512]; CHECK(snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) < (int)sizeof(child));
        delete_tree(child);
    }
    CHECK(closedir(dir) == 0); CHECK(rmdir(path) == 0);
}
static void clear_directory(const char *path)
{
    DIR *dir = opendir(path); CHECK(dir != NULL);
    struct dirent *entry;
    while ((entry = readdir(dir)) != NULL) {
        if (entry->d_name[0] == '.') continue;
        char child[512]; CHECK(snprintf(child, sizeof(child), "%s/%s", path, entry->d_name) < (int)sizeof(child));
        delete_tree(child);
    }
    CHECK(closedir(dir) == 0);
}
static void assert_closed(void)
{
    if (require_closed) CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_CLOSED);
}
static int filelist_test_system(const char *command)
{
    if (!strncmp(command, "umount", 6)) {
        CHECK(!strstr(command, "meiou_debug"));
        assert_closed();
        if (strstr(command, "tf2") || strstr(command, "./sd2")) tuya_mount_present = 0;
        else mount_present = 0;
    } else if (!strncmp(command, "mkdosfs", 7)) {
        assert_closed();
    } else if (!strcmp(command, "rm -rf /mnt/tf/*")) {
        assert_closed(); clear_directory("./sd");
    } else if (!strcmp(command, "rm -rf /mnt/tf2/*")) {
        assert_closed(); clear_directory("./sd2");
    } else if (!strncmp(command, "mkdir ", 6)) {
        if (strncmp(command + 6, "/mnt", 4)) {
            int rc = mkdir(command + 6, 0700); CHECK(rc == 0 || errno == EEXIST);
        }
    } else if (!strncmp(command, "touch ", 6)) {
        FILE *fp = fopen(command + 6, "ab"); CHECK(fp != NULL); CHECK(fclose(fp) == 0);
    }
    return 0; /* Hardware commands and shell execution never reach the host. */
}
static FILE *filelist_test_popen(const char *command, const char *mode)
{
    (void)mode;
    FILE *fp = tmpfile(); CHECK(fp != NULL);
    if (strstr(command, "fdisk -l")) {
        fputs("Disk /dev/mmcblk0: 7500 MB, 7864320000 bytes, 15360000 sectors\n", fp);
        fputs("Units: sectors of 1 * 512 = 512 bytes\n", fp);
        if (valid_partition) {
            fprintf(fp, "/dev/mmcblk0p1 a b c d %d e f\n", small_partition ? 10000 : 7500000);
            fputs("/dev/mmcblk0p2 a b c d 7500000 e f\n", fp);
        }
    } else if (!strncmp(command, "find ", 5)) {
        char path[MEDIA_PATH_MAX]; CHECK(sscanf(command + 5, "%127s", path) == 1);
        DIR *dir = opendir(path);
        if (dir) {
            struct dirent *entry;
            while ((entry = readdir(dir)) != NULL)
                if (entry->d_name[0] != '.') fprintf(fp, "%s%s\n", path, entry->d_name);
            CHECK(closedir(dir) == 0);
        }
    }
    rewind(fp);
    return fp;
}
static int filelist_test_pclose(FILE *stream) { return fclose(stream); }
static int filelist_test_access(const char *path, int mode)
{
    if (!strncmp(path, "/dev/mmcblk0", strlen("/dev/mmcblk0"))) return device_present ? 0 : failed(ENOENT);
    if (media_access_error && strstr(path, ".AVI")) return failed(media_access_error);
    return access(path, mode);
}
static int filelist_test_stat(const char *path, struct stat *s)
{
    if (!strcmp(path, MMCBLK_PATH2)) {
        if (!device_present) return failed(ENOENT);
        memset(s, 0, sizeof(*s));
        s->st_mode = S_IFBLK;
        s->st_rdev = 123;
        return 0;
    }
    int result = stat(path, s);
    if (!result && !strcmp(path, SD_BASE_PATH2))
        s->st_dev = tuya_mount_present ? 123 : 99;
    return result;
}
static int filelist_test_mount(const char *source, const char *path, const char *fs, unsigned long flags, const void *data)
{
    (void)source;
    CHECK(!strcmp(fs, "vfat") && flags == 0);
    if (!strcmp(data, "errors=continue,usefree")) {
        ++cached_mounts;
        if (reject_usefree) return failed(EINVAL);
    } else {
        CHECK(!strcmp(data, "errors=continue"));
        ++ordinary_mounts;
    }
    int local = !strcmp(path, SD_BASE_PATH);
    if ((local && fail_mount) || (!local && fail_tuya_mount)) return failed(EIO);
    if (local) {
        if (mount_present) return failed(EBUSY);
        mount_present = 1;
    } else tuya_mount_present = 1;
    return 0;
}
static int filelist_test_statfs(const char *path, struct statfs *fs)
{
    ++statfs_calls;
    if (!strcmp(path, SD_BASE_PATH2)) ++tuya_statfs_calls;
    if (pause_space && !strcmp(path, SD_BASE_PATH)) {
        pause_space = 0;
        format_schedule_pause(&space_paused, &release_space);
    }
    if (fail_statfs) return failed(EIO);
    memset(fs, 0, sizeof(*fs));
    fs->f_type = !strcmp(path, SD_BASE_PATH2) && !tuya_mount_present ? TMPFS_MAGIC : fs_type; fs->f_bsize = 1024 * 1024; fs->f_blocks = small_partition ? 5 : 4096;
    fs->f_bavail = fs->f_bfree = (free_after_unlinks >= 0 && physical_unlinks >= free_after_unlinks) ? 601 : free_mib;
    return 0;
}
static int filelist_test_unlink(const char *path)
{
    pthread_mutex_lock(&unlink_gate);
    if (block_unlink) {
        block_unlink = 0;
        unlink_entered = 1;
        pthread_cond_broadcast(&unlink_condition);
        while (!allow_unlink) pthread_cond_wait(&unlink_condition, &unlink_gate);
    }
    pthread_mutex_unlock(&unlink_gate);
    if (fail_unlink && unlink_failures_left != 0 && (!unlink_name[0] || strstr(path, unlink_name))) {
        if (unlink_failures_left > 0) --unlink_failures_left;
        return failed(fail_unlink);
    }
    int result = unlink(path);
    if (result == 0) {
        if (physical_unlinks < (int)(sizeof(remove_order) / sizeof(remove_order[0]))) {
            int type = -1;
            for (int t = FILE_TYPE_SD_CALL; t <= FILE_TYPE_SD_ALARM; ++t)
                if (!strncmp(path, directory_for(t), strlen(directory_for(t)))) type = t;
            remove_order[physical_unlinks] = type;
        }
        ++physical_unlinks;
        if (fail_temp == ENOSPC) fail_temp = 0;
    }
    return result;
}
static int filelist_test_remove(const char *path) { return filelist_test_unlink(path); }
static int filelist_test_rename(const char *from, const char *to)
{
    snprintf(last_video, sizeof(last_video), "%s", to);
    if (mutation_during_rename) {
        mutation_during_rename = 0;
        char path[MEDIA_PATH_MAX]; media_record_snapshot snapshot;
        CHECK(media_record_create(FILE_TYPE_SD_CALL, 2, REC_MODE_MANUAL, TEXT_TYPE, path, sizeof(path), &snapshot) == 0);
    }
    if (media_rename_error) return failed(media_rename_error);
    return rename(from, to);
}
static DIR *filelist_test_opendir(const char *path)
{
    if (!strcmp(path, "/mnt") && missing_mount_directory) { errno = ENOENT; return NULL; }
    return opendir(!strcmp(path, "/mnt") ? "./mounts" : path);
}
static int filelist_test_usleep(useconds_t delay) { (void)delay; return 0; }

void *ak_mem_alloc_(int module, unsigned int size, const char *func, long timestamp)
{
    (void)module; (void)func; (void)timestamp;
    allocation_total += size;
    if (size > allocation_largest) allocation_largest = size;
    return calloc(1, size);
}
int ak_mem_free(void *pointer) { free(pointer); return 0; }
long ak_get_os_timestamp(void) { return 0; }
void ak_get_ostime(struct ak_timeval *tv) { static unsigned long ticks; tv->sec = ++ticks; tv->usec = 0; }
long ak_diff_ms_time(const struct ak_timeval *now, const struct ak_timeval *before) { return (long)(now->sec - before->sec) * 1000L; }
int ak_get_localdate(struct ak_date *date)
{
    memset(date, 0, sizeof(*date)); date->year = 2026; date->month = 10; date->day = 12; date->hour = 13; return 0;
}
void ak_sleep_ms(const int ms) { if (run_task_once && ms == 50) longjmp(task_end, 1); }
int ak_thread_mutex_init(ak_mutex_t *mutex, ak_mutexattr_t *attr) { return pthread_mutex_init(mutex, attr); }
int ak_thread_mutex_lock(ak_mutex_t *mutex) { return pthread_mutex_lock(mutex); }
int ak_thread_mutex_unlock(ak_mutex_t *mutex)
{
    int result = pthread_mutex_unlock(mutex);
    if (!result && mutex == &file_list_mutex && pause_format_completion) {
        pause_format_completion = 0;
        /* The worker has remounted/reloaded, but has not yet cleared busy. */
        format_schedule_pause(&completion_paused, &release_completion);
    }
    return result;
}
int ak_thread_create(ak_pthread_t *id, thread_func func, void *arg, int stack, int priority)
{ (void)func; (void)arg; (void)stack; (void)priority; *id = 0; return 0; }
void ak_thread_exit(void) {}
bool sdcard_status_change_push(char first, char second)
{
    if (first == 1 && second == 1) {
        ++insert_events;
        CHECK(!sdcard_is_scanning() && media_record_local_ready() && sdcard_insert_start_ms());
        if (expect_badges) {
            for (int i = 0; i < 4; ++i)
                CHECK(media_file_total_get(FILE_TYPE_SD_CALL + i, 1) == i + 1);
            CHECK(media_file_total_get(FILE_TYPE_SD_MUSIC, 0) == 1);
        }
    }
    if (first == 1 && second == 0) ++scan_dialogs;
    if (first == 0) ++eject_events;
    if (first == 2 && second == 3) ++format_errors;
    CHECK(pthread_mutex_trylock(&file_list_mutex) == 0);
    CHECK(pthread_mutex_unlock(&file_list_mutex) == 0);
    return true;
}
void tuya_stream_storage_stop(bool keep_upload) { CHECK(keep_upload); ++tuya_stops; }
unsigned long long os_get_ms(void) { return 0; }
bool is_video_recording(void) { return false; }
bool is_jpg_record_ing(void) { return false; }
bool jpg_record_indexed(const char *path, char mode, const media_record_snapshot *created)
{
    CHECK(created && created->info.mode == mode && created->info.file_type == PHOTO_TYPE);
    CHECK(strstr(path, created->info.file_name) != NULL);
    ++jpg_queued;
    snprintf(last_jpg, sizeof(last_jpg), "%s", path);
    return jpg_succeeds;
}

static void test_allocation(void)
{
    media_file_list_init();
    fprintf(stderr, "file-list startup allocation: total=%zu largest=%zu\n", allocation_total, allocation_largest);
    CHECK(allocation_largest <= 512U * 1024U);
    CHECK(allocation_total <= 512U * 1024U);
}
static void test_api_contract(void)
{
    CHECK(media_record_create && media_record_read && media_record_page && media_record_validate);
    CHECK(media_record_step_wrap && media_record_mark_read && media_record_delete && media_record_count);
    CHECK(media_record_prepare_unmount && media_record_reload_ready && delete_media_result);
}
static void test_reject_format(void)
{
    legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 1);
    initialize_mounted();
    format_sd_flag = 1;
    char path[MEDIA_PATH_MAX];
    CHECK(!create_one_media_file(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path));
    CHECK(media_file_total_get(FILE_TYPE_SD_CALL, 0) == 1);
    CHECK(physical_unlinks == 0);
}
static void test_unlink_error(void)
{
    legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 1);
    initialize_mounted(); fail_unlink = EACCES;
    CHECK(media_file_delete(FILE_TYPE_SD_CALL, 0) < 0);
    CHECK(media_file_total_get(FILE_TYPE_SD_CALL, 0) == 1);
    CHECK(physical_unlinks == 0);
}
static void test_lifecycle_hooks(void)
{
    CHECK(record_index_open(FILE_TYPE_SD_CALL, SD_CALL_PATH) == 0);
    require_closed = 1;
    CHECK(_umount_mnt());
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_CLOSED);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, SD_CALL_PATH) == 0);
    CHECK(_sdcard_format(2));
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_CLOSED);
}

static void test_creation(void)
{
    test_api_contract(); initialize_mounted();
    char path[64]; media_record_snapshot created, read, updated, page[2]; int total;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &created) == 0);
    CHECK(strlen(created.info.file_name) == 23);
    CHECK(!strcmp(created.info.file_name, "20261113-130000-111.AVI"));
    CHECK(created.info.is_new == 1 && created.info.is_lock == 0 && created.info.ch == 1 && created.info.mode == REC_MODE_MANUAL);
    CHECK(created.index == 0 && created.epoch && created.revision);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 1) == 1);
    CHECK(media_record_read(FILE_TYPE_SD_CALL, 0, &read) == 0);
    CHECK(!memcmp(&read.info, &created.info, sizeof(read.info)));
    CHECK(read.epoch == created.epoch && read.revision == created.revision && read.index == created.index);
    CHECK(media_record_page(FILE_TYPE_SD_CALL, 0, 2, page, &total) == 1 && total == 1);
    CHECK(media_info_get(FILE_TYPE_SD_CALL, 0) == NULL);
    CHECK(media_record_mark_read(&created, &updated) == 0 && !updated.info.is_new);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 1) == 0);
    CHECK(media_record_validate(&created, &read) == -ESTALE);
    CHECK(media_record_validate(&updated, &read) == 0);
    CHECK(media_record_step_wrap(&updated, -1, &read) == 0 && read.index == 0);
    touch_path(path);
    CHECK(media_record_delete(&updated) == 0);
    CHECK(access(path, F_OK) != 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
    CHECK(media_record_read(FILE_TYPE_SD_CALL, -1, &read) < 0);
    CHECK(media_record_read(FILE_TYPE_SD_CALL, 0, &read) < 0);
}
static void test_text_duplicates(void)
{
    test_api_contract(); initialize_mounted();
    char path[64]; media_record_snapshot a, b, current, page[2]; int total;
    CHECK(media_record_create(FILE_TYPE_SD_ALARM, 1, REC_MODE_ALARM, TEXT_TYPE, path, sizeof(path), &a) == 0);
    CHECK(media_record_create(FILE_TYPE_SD_ALARM, 1, REC_MODE_ALARM, TEXT_TYPE, path, sizeof(path), &b) == 0);
    CHECK(!strcmp(a.info.file_name, b.info.file_name) && access(path, F_OK) != 0);
    CHECK(media_record_validate(&a, &current) == -ESTALE);
    CHECK(media_record_page(FILE_TYPE_SD_ALARM, 0, 2, page, &total) == 2 && total == 2);
    CHECK(page[0].index == 1 && page[1].index == 0);
    CHECK(media_record_mark_read(&page[1], &current) == 0);
    CHECK(media_record_count(FILE_TYPE_SD_ALARM, 1) == 1);
    CHECK(media_record_reload_ready() == 0);
    CHECK(media_record_validate(&current, &b) == -ESTALE);
    CHECK(media_record_count(FILE_TYPE_SD_ALARM, 0) == 2);
    CHECK(media_record_count(FILE_TYPE_SD_ALARM, 1) == 1);
    CHECK(media_record_read(FILE_TYPE_SD_ALARM, 0, &current) == 0);
    touch_path(path); /* TEXT deletion must not touch a coincident real file. */
    CHECK(media_record_delete(&current) == 0 && access(path, F_OK) == 0);
    CHECK(physical_unlinks == 0 && media_record_count(FILE_TYPE_SD_ALARM, 0) == 1);
}
static void test_creation_errors(void)
{
    test_api_contract(); initialize_mounted();
    char path[64], tiny[4]; media_record_snapshot out;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, tiny, sizeof(tiny), &out) == -ENAMETOOLONG);
    CHECK(out.epoch == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 99, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &out) == -ENAMETOOLONG);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
    fail_index_write = ENOSPC;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &out) == -ENOSPC);
    CHECK(out.epoch == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
    sd_card_inserted = 0;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &out) == -ENODEV);
    sd_card_inserted = 1; format_sd_flag = 1;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &out) == -EBUSY);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
}
static void test_create_access_error(void)
{
    test_api_contract(); initialize_mounted();
    char path[64]; media_record_snapshot created;
    media_access_error = EUCLEAN;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &created) == -EIO);
    CHECK(created.epoch == 0 && path[0] == '\0');
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
}
static void test_rollover(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, SD_RECORD_MAX, VIDEO_TYPE, 2, 0); initialize_mounted();
    char path[64]; media_record_snapshot out, after;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &out) == 0);
    CHECK(out.index == SD_RECORD_MAX - 1 && media_record_count(FILE_TYPE_SD_CALL, 0) == SD_RECORD_MAX);
    CHECK(media_record_read(FILE_TYPE_SD_CALL, 2, &after) == 0);
    CHECK(!strcmp(after.info.file_name, fixture_item(FILE_TYPE_SD_CALL, 3, VIDEO_TYPE).file_name));
    CHECK(media_record_read(FILE_TYPE_SD_CALL, 0, &after) == 0 && after.info.is_lock);
}
static void test_all_locked(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, SD_RECORD_MAX, VIDEO_TYPE, 1, 0); initialize_mounted();
    char path[64]; media_record_snapshot out;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &out) == -ENOSPC);
    CHECK(out.epoch == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == SD_RECORD_MAX);
    CHECK(index_renames == 0 && physical_unlinks == 0);
}
static void test_rollover_failure(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, SD_RECORD_MAX, VIDEO_TYPE, 0, 0); initialize_mounted();
    char path[64]; media_record_snapshot out;
    fail_unlink = EACCES;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &out) == -EACCES);
    CHECK(out.epoch == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == SD_RECORD_MAX && index_renames == 0);
    fail_unlink = 0; fail_directory_sync = EIO;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &out) == -EROFS);
    CHECK(out.epoch == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == SD_RECORD_MAX - 1);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_DURABILITY_UNCONFIRMED);
}
static void test_bulk_partial(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 3, VIDEO_TYPE, 1, 1); initialize_mounted();
    touch_path(SD_CALL_PATH "orphanAVI"); touch_path(SD_CALL_PATH "orphan.JPG");
    touch_path(SD_CALL_PATH "keep.mp3"); touch_path(SD_CALL_PATH ".hidden.AVI");
    snprintf(unlink_name, sizeof(unlink_name), "%s", fixture_item(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE).file_name);
    fail_unlink = EACCES;
    start_delete_media(DELETE_ALL_CALL); CHECK(delete_media_status() > 0); delete_file_process();
    CHECK(delete_media_status() == 0 && delete_media_result() == -EACCES);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1 && media_record_count(FILE_TYPE_SD_CALL, 1) == 1);
    media_record_snapshot remaining; CHECK(media_record_read(FILE_TYPE_SD_CALL, 0, &remaining) == 0);
    CHECK(!strcmp(remaining.info.file_name, unlink_name) && remaining.info.is_lock);
    CHECK(access(SD_CALL_PATH "orphanAVI", F_OK) == 0 && access(SD_CALL_PATH "orphan.JPG", F_OK) == 0);
    CHECK(access(SD_CALL_PATH "keep.mp3", F_OK) == 0 && access(SD_CALL_PATH ".hidden.AVI", F_OK) == 0);
    CHECK(index_renames == 1);
    fail_unlink = 0;
    start_delete_media(DELETE_ALL_CALL); delete_file_process();
    CHECK(!delete_media_result() && !media_record_count(FILE_TYPE_SD_CALL, 0));
    CHECK(access(SD_CALL_PATH "orphanAVI", F_OK) != 0 && access(SD_CALL_PATH "orphan.JPG", F_OK) != 0);
}
static void test_bulk_transient_unlink(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 2, VIDEO_TYPE, 0, 1); initialize_mounted();
    media_info retained = fixture_item(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE);
    snprintf(unlink_name, sizeof(unlink_name), "%s", retained.file_name);
    char path[MEDIA_PATH_MAX]; snprintf(path, sizeof(path), "%s%s", SD_CALL_PATH, retained.file_name);
    touch_path(SD_CALL_PATH "orphan.AVI");
    fail_unlink = EIO; unlink_failures_left = 1;
    start_delete_media(DELETE_ALL_CALL); delete_file_process();
    CHECK(delete_media_result() == -EIO && media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
    CHECK(access(path, F_OK) == 0); /* The orphan pass must not retry a retained indexed item. */
    CHECK(access(SD_CALL_PATH "orphan.AVI", F_OK) == 0 && physical_unlinks == 1);
    start_delete_media(DELETE_ALL_CALL); delete_file_process();
    CHECK(!delete_media_result() && !media_record_count(FILE_TYPE_SD_CALL, 0));
    CHECK(access(path, F_OK) != 0 && access(SD_CALL_PATH "orphan.AVI", F_OK) != 0);
}
static void test_bulk_nonmatching(void)
{
    test_api_contract();
    FILE *fp = fopen(SD_CALL_PATH ".config", "wb"); CHECK(fp);
    media_info info = fixture_item(FILE_TYPE_SD_CALL, 0, AUDIO_TYPE);
    strcpy(info.file_name, "voice.mp3"); CHECK(fwrite(&info, sizeof(info), 1, fp) == 1);
    info = fixture_item(FILE_TYPE_SD_CALL, 1, TEXT_TYPE); CHECK(fwrite(&info, sizeof(info), 1, fp) == 1);
    CHECK(fclose(fp) == 0); touch_path(SD_CALL_PATH "voice.mp3"); touch_path(SD_CALL_PATH "orphan.AVI");
    initialize_mounted(); start_delete_media(DELETE_ALL_CALL); delete_file_process();
    CHECK(delete_media_status() == 0 && delete_media_result() == -EOPNOTSUPP);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1 && access(SD_CALL_PATH "voice.mp3", F_OK) == 0);
    CHECK(access(SD_CALL_PATH "orphan.AVI", F_OK) != 0);
    media_record_snapshot remaining; CHECK(media_record_read(FILE_TYPE_SD_CALL, 0, &remaining) == 0);
    CHECK(media_record_delete(&remaining) == 0 && access(SD_CALL_PATH "voice.mp3", F_OK) != 0);
}
static void test_bulk_storage(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 2, VIDEO_TYPE, 0, 1); initialize_mounted();
    fail_temp = ENOSPC;
    start_delete_media(DELETE_ALL_CALL); delete_file_process();
    CHECK(delete_media_result() == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
    CHECK(physical_unlinks == 2 && index_renames == 1);
    media_record_prepare_unmount(); legacy_records(FILE_TYPE_SD_CALL, 2, VIDEO_TYPE, 0, 1);
    mount_present = 0; CHECK(mount_mmcblk()); sd_file_create();
    fail_index_rename = EIO; /* An empty replacement has no data writes. */
    start_delete_media(DELETE_ALL_CALL); delete_file_process();
    CHECK(delete_media_result() == -EIO && media_record_count(FILE_TYPE_SD_CALL, 0) == 2);
    CHECK(physical_unlinks == 4);
    start_delete_media(DELETE_ALL_CALL); delete_file_process();
    CHECK(delete_media_result() == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 1) == 0 && physical_unlinks == 4);
}
static void test_read_only(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 2, VIDEO_TYPE, 0, 1); read_only = 1; initialize_mounted();
    media_record_snapshot a, b; char path[64];
    CHECK(media_record_read(FILE_TYPE_SD_CALL, 0, &a) == 0);
    CHECK(media_record_mark_read(&a, &b) == -EROFS && media_record_count(FILE_TYPE_SD_CALL, 1) == 2);
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &b) == -EROFS);
    start_delete_media(DELETE_ALL_CALL); delete_file_process();
    CHECK(delete_media_result() == -EROFS && physical_unlinks == 0);
    CHECK(media_file_total_get(FILE_TYPE_SD_CALL, 1) == 2);
}
static void test_low_space_ties(void)
{
    test_api_contract();
    for (int t = FILE_TYPE_SD_CALL; t <= FILE_TYPE_SD_ALARM; ++t) legacy_records(t, 2, VIDEO_TYPE, 1, 1);
    initialize_mounted(); free_after_unlinks = 1;
    SD_card_space_clear(); CHECK(physical_unlinks == 1 && remove_order[0] == FILE_TYPE_SD_MSG);
    free_after_unlinks = 2;
    SD_card_space_clear(); CHECK(physical_unlinks == 2 && remove_order[1] == FILE_TYPE_SD_MOTION);
    free_after_unlinks = 3;
    SD_card_space_clear(); CHECK(physical_unlinks == 3 && remove_order[2] == FILE_TYPE_SD_CALL);
    CHECK(media_record_count(FILE_TYPE_SD_ALARM, 0) == 2);
}
static void test_low_space_batch(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 600, PHOTO_TYPE, 1, 1);
    legacy_records(FILE_TYPE_SD_MSG, 550, PHOTO_TYPE, 0, 1); initialize_mounted(); free_after_unlinks = 501;
    SD_card_space_clear(); CHECK(physical_unlinks == 600 && index_renames == 2);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 0 && media_record_count(FILE_TYPE_SD_MSG, 0) == 550);
    for (int n = 0; n < physical_unlinks; ++n) CHECK(remove_order[n] == FILE_TYPE_SD_CALL);
}
static void test_low_space_errors(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 3, VIDEO_TYPE, 0, 1); initialize_mounted(); fail_unlink = EACCES;
    SD_card_space_clear(); CHECK(physical_unlinks == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == 3);
    CHECK(statfs_calls < 8);
    fail_unlink = 0; fail_statfs = 1;
    SD_card_space_clear(); CHECK(physical_unlinks <= 1 && statfs_calls < 12);
}
static void test_lifecycle_reopen(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 0);
    CHECK(record_index_open(FILE_TYPE_SD_CALL, SD_CALL_PATH) == 0);
    require_closed = 1; media_file_list_init();
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_CLOSED);
    sd_card_inserted = 1; fail_mount = 1; fs_type = 0x1234;
    CHECK(!mount_mmcblk()); forced_scan_media_file(FILE_TYPE_SD_CALL);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == -ENODEV && media_file_total_get(FILE_TYPE_SD_CALL, 0) == 0);
    CHECK(media_record_reload_ready() == -ENODEV);
    fail_mount = 0; fs_type = 0x4d44; CHECK(mount_mmcblk()); sd_file_create();
    media_record_snapshot before, after; CHECK(media_record_read(FILE_TYPE_SD_CALL, 0, &before) == 0);
    CHECK(_umount_mnt()); CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == -ENODEV);
    CHECK(mount_mmcblk()); sd_file_create();
    CHECK(media_record_validate(&before, &after) == -ESTALE);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1); /* Missing media are retained. */
}
static void run_one_task(void)
{
    run_task_once = 1;
    if (!setjmp(task_end)) file_list_task(NULL);
    run_task_once = 0;
}
static int format_case;
static void test_format_flags(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 0); initialize_mounted();
    require_closed = 1; valid_partition = format_case < 10;
    format_sd_flag = format_case % 10;
    run_one_task();
    CHECK(format_sd_card_status() == false);
    CHECK(!sdcard_insert_start_ms() && !insert_events);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_READY);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) >= 0);
}
static void test_video_cleanup(void)
{
    test_api_contract(); initialize_mounted(); touch_path("video.tmp");
    mode_temp = REC_MODE_MANUAL; video_channel_temp = MON_CH_DOOR_1; media_rename_error = EIO;
    record_video_finish_callback("video.tmp");
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 0 && mode_temp == 0);
    mode_temp = REC_MODE_MANUAL; mutation_during_rename = 1;
    record_video_finish_callback("video.tmp");
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 2);
    media_record_snapshot last; CHECK(media_record_read(FILE_TYPE_SD_CALL, 1, &last) == 0);
    CHECK(last.info.ch == 2 && last.info.file_type == TEXT_TYPE);
}
static void test_video_durability(void)
{
    test_api_contract(); initialize_mounted(); touch_path("video.tmp");
    mode_temp = REC_MODE_MANUAL; video_channel_temp = MON_CH_DOOR_1; fail_directory_sync = EIO;
    record_video_finish_callback("video.tmp");
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
    CHECK(access(last_video, F_OK) == 0 && access("video.tmp", F_OK) != 0);
    CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_DURABILITY_UNCONFIRMED);
}
static void test_photo_async(void)
{
    test_api_contract(); initialize_mounted();
    CHECK(record_pictrue_start(REC_MODE_MANUAL, MON_CH_DOOR_1));
    CHECK(jpg_queued == 1 && access(last_jpg, F_OK) != 0);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
    jpg_succeeds = 0;
    CHECK(!record_pictrue_start(REC_MODE_MANUAL, MON_CH_DOOR_2));
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
}
static void test_background_scan(void)
{
    char path[MEDIA_PATH_MAX];
    CHECK(mkdir(SD_MUSIC_PATH "disc", 0700) == 0);
    touch_path(SD_MUSIC_PATH "disc/song.mp3");
    touch_path(SD_MUSIC_PATH "skip.mp3temp");
    touch_path(SD_MUSIC_PATH "skip.mp3");
    touch_path(SD_MUSIC_PATH "an_overly_long_file_name.mp3");
    touch_path(SD_PICTURE_PATH "ignore");
    for (int n = 0; n < SD_PICTURE_MAX + 10; ++n) {
        snprintf(path, sizeof(path), SD_PICTURE_PATH "pic%d.jpg", n);
        touch_path(path);
    }
    initialize_mounted();
    CHECK(media_file_total_get(FILE_TYPE_SD_MUSIC, 0) == 1);
    CHECK(!strcmp(media_info_get(FILE_TYPE_SD_MUSIC, 0)->file_name, "disc/song.mp3"));
    CHECK(media_file_total_get(FILE_TYPE_SD_PICTURE, 0) == SD_PICTURE_MAX);
    CHECK(!media_info_get(FILE_TYPE_SD_PICTURE, SD_PICTURE_MAX));
}

static void test_small_categories(void)
{
    legacy_records(FILE_TYPE_FLASH_PHOTO, 1, PHOTO_TYPE, 0, 1);
    legacy_records(FILE_TYPE_SD_PHOTO, 1, PHOTO_TYPE, 0, 1);
    touch_path(SD_MUSIC_PATH "track.mp3"); touch_path(SD_MUSIC_PATH "a");
    initialize_mounted();
    CHECK(media_file_total_get(FILE_TYPE_FLASH_PHOTO, 0) == 1 && media_info_get(FILE_TYPE_FLASH_PHOTO, 0));
    CHECK(media_file_total_get(FILE_TYPE_SD_PHOTO, 0) == 1 && media_info_get(FILE_TYPE_SD_PHOTO, 0));
    CHECK(media_file_new_clear(FILE_TYPE_FLASH_PHOTO, 0) == 0 && media_file_total_get(FILE_TYPE_FLASH_PHOTO, 1) == 0);
    CHECK(media_file_lock_set(FILE_TYPE_SD_PHOTO, 0, true) == 0 && media_info_get(FILE_TYPE_SD_PHOTO, 0)->is_lock);
    CHECK(media_file_total_get(FILE_TYPE_SD_MUSIC, 0) == 1);
    CHECK(media_file_delete(FILE_TYPE_SD_PHOTO, 0) == 0 && media_file_total_get(FILE_TYPE_SD_PHOTO, 0) == 0);
}


static void test_tail_delete(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 6, VIDEO_TYPE, 1, 1); initialize_mounted();
    CHECK(!media_tail_delete(FILE_TYPE_SD_CALL, -1));
    CHECK(!media_tail_delete(FILE_TYPE_SD_CALL, 7));
    CHECK(media_tail_delete(FILE_TYPE_SD_CALL, 3));
    CHECK(physical_unlinks == 3 && index_renames == 1);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 3 && media_record_count(FILE_TYPE_SD_CALL, 1) == 3);
    media_record_snapshot snap; CHECK(media_record_read(FILE_TYPE_SD_CALL, 2, &snap) == 0);
    CHECK(!strcmp(snap.info.file_name, fixture_item(FILE_TYPE_SD_CALL, 2, VIDEO_TYPE).file_name));
    CHECK(media_tail_delete(FILE_TYPE_SD_CALL, 3) && index_renames == 1);
    fail_unlink = EACCES;
    CHECK(!media_tail_delete(FILE_TYPE_SD_CALL, 1) && media_record_count(FILE_TYPE_SD_CALL, 0) == 3);
}
static void test_bad_path(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 3, VIDEO_TYPE, 0, 0); initialize_mounted();
    char path[MEDIA_PATH_MAX];
    snprintf(path, sizeof(path), "%s%s", SD_CALL_PATH, fixture_item(FILE_TYPE_SD_CALL, 0, VIDEO_TYPE).file_name);
    CHECK(media_bad_path_check(path, FILE_TYPE_SD_CALL) == 0);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 2);
    media_record_snapshot snap; CHECK(media_record_read(FILE_TYPE_SD_CALL, 1, &snap) == 0);
    CHECK(!strcmp(snap.info.file_name, fixture_item(FILE_TYPE_SD_CALL, 2, VIDEO_TYPE).file_name));
    snprintf(path, sizeof(path), "%s%s", SD_CALL_PATH, fixture_item(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE).file_name);
    touch_path(path);
    char temporary[MEDIA_PATH_MAX]; CHECK(snprintf(temporary, sizeof(temporary), "%stemp", path) < (int)sizeof(temporary));
    touch_path(temporary); fail_unlink = EACCES;
    CHECK(media_bad_path_check(path, FILE_TYPE_SD_CALL) == -EACCES && media_record_count(FILE_TYPE_SD_CALL, 0) == 2);
    fail_unlink = 0;
    CHECK(media_bad_path_check(path, FILE_TYPE_SD_CALL) == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
    CHECK(access(path, F_OK) != 0 && access(temporary, F_OK) != 0);
    CHECK(media_record_create(FILE_TYPE_SD_ALARM, 1, REC_MODE_ALARM, TEXT_TYPE, path, sizeof(path), &snap) == 0);
    CHECK(media_bad_path_check(path, FILE_TYPE_SD_ALARM) == 0 && media_record_count(FILE_TYPE_SD_ALARM, 0) == 1);
}
static void test_name_exhaustion(void)
{
    test_api_contract(); initialize_mounted();
    char path[MEDIA_PATH_MAX]; media_record_snapshot created;
    for (int second = 0; second < 60; ++second) {
        CHECK(snprintf(path, sizeof(path), "%s20261113-1300%02d-111.AVI", SD_CALL_PATH, second) < (int)sizeof(path));
        touch_path(path);
    }
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE, path, sizeof(path), &created) == -EEXIST);
    CHECK(created.epoch == 0 && path[0] == '\0' && media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
}
static void test_corrupt_and_sync_guard(void)
{
    test_api_contract();
    FILE *fp = fopen(SD_CALL_PATH ".config", "wb"); CHECK(fp); CHECK(fputc('X', fp) == 'X'); CHECK(!fclose(fp));
    legacy_records(FILE_TYPE_SD_VIDEO, 2, VIDEO_TYPE, 0, 0); initialize_mounted();
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == -EBADMSG);
    CHECK(media_file_total_get(FILE_TYPE_SD_CALL, 1) == 0);
    touch_path(SD_CALL_PATH "orphan.AVI");
    start_delete_media(DELETE_ALL_CALL); delete_file_process();
    CHECK(delete_media_result() == -EBADMSG && access(SD_CALL_PATH "orphan.AVI", F_OK) == 0);
    sd_file_sync(FILE_TYPE_SD_CALL);
    struct stat st;
    CHECK(!stat(SD_CALL_PATH ".config", &st) && st.st_size == 1);
    CHECK(!stat(SD_VIDEO_PATH ".config", &st) && st.st_size == 2 * (off_t)sizeof(media_info));
    forced_scan_media_file(FILE_TYPE_SD_CALL);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == -EBADMSG);
}
static void test_mount_outcomes(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 0); media_file_list_init();
    sd_card_inserted = 1; fail_tuya_mount = 1;
    CHECK(!mount_mmcblk()); sd_file_create();
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
    unsigned int total = 1, used = 1, free_kb = 1;
    CHECK(!tuya_sd_memory_query(&total, &used, &free_kb));
    CHECK(total == 0 && used == 0 && free_kb == 0);
    CHECK(!mount_mmcblk()); /* Local EBUSY with a real VFAT is reusable. */
    CHECK(media_record_reload_ready() == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
    fs_type = 0x1234;
    CHECK(!mount_mmcblk());
    CHECK(media_record_reload_ready() == -ENODEV && media_record_count(FILE_TYPE_SD_CALL, 0) == -ENODEV);
    fs_type = 0x4d44; fail_tuya_mount = 0; mount_present = 0;
    CHECK(mount_mmcblk()); sd_file_create();
    CHECK(tuya_sd_memory_query(&total, &used, &free_kb));
    CHECK(total > 0 && total == used + free_kb);
    format_sd_flag = 1;
    CHECK(!tuya_sd_memory_query(&total, &used, &free_kb) && !total && !used && !free_kb);
    format_sd_flag = 0;
    fail_statfs = 1;
    CHECK(!tuya_sd_memory_query(&total, &used, &free_kb));
    fail_statfs = 0;
    require_closed = 1; missing_mount_directory = 1;
    CHECK(_umount_mnt() && media_record_count(FILE_TYPE_SD_CALL, 0) == -ENODEV);
    missing_mount_directory = 0;
}
static void *run_hotplug(void *unused)
{
    (void)unused;
    run_one_task();
    return NULL;
}

/* Neither the dialog nor the recording API may claim success during a
 * slow capacity query, even after the device has mounted. */
static void hotplug_space_check(int eject, int io_error, int small)
{
    legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 0);
    media_file_list_init();
    CHECK(!sdcard_insert_start_ms());
    pause_space = 1;
    small_partition = small;
    pthread_t worker;
    CHECK(!pthread_create(&worker, NULL, run_hotplug, NULL));
    format_schedule_wait(&space_paused);
    CHECK(mount_present && !sdcard_insert_start_ms());
    CHECK(!insert_events && !scan_dialogs && !format_errors && !index_opens);
    CHECK(sdcard_is_scanning() && !media_record_local_ready() && !tuya_sd_storage_ready());
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == -EAGAIN);
    media_record_snapshot item;
    char path[MEDIA_PATH_MAX];
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE,
                              path, sizeof(path), &item) == -EAGAIN);
    start_format_sd_card(3);
    CHECK(!format_sd_card_status());
    if (eject) device_present = 0;
    fail_statfs = io_error;
    format_schedule_release(&release_space);
    CHECK(!pthread_join(worker, NULL));
    CHECK(!sdcard_is_scanning() && !scan_dialogs);
    if (eject || io_error || small) {
        CHECK(!sdcard_insert_start_ms() && !media_record_local_ready());
        CHECK(!index_opens && !insert_events && eject_events == eject);
        CHECK(format_errors == !eject);
    } else {
        uint32_t started = sdcard_insert_start_ms();
        CHECK(started && insert_events == 1 && !format_errors);
        CHECK(media_record_local_ready() && media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
        device_present = 0;
        run_one_task();
        CHECK(!sdcard_insert_start_ms() && eject_events == 1);
        device_present = 1;
        run_one_task();
        CHECK(sdcard_insert_start_ms() && sdcard_insert_start_ms() != started && insert_events == 2);
    }
}
static void test_hotplug_space(void) { hotplug_space_check(0, 0, 0); }
static void test_hotplug_space_eject(void) { hotplug_space_check(1, 0, 0); }
static void test_hotplug_space_error(void) { hotplug_space_check(0, 1, 0); }
static void test_hotplug_small(void) { hotplug_space_check(0, 0, 1); }
static void test_hotplug_invalid(void)
{
    media_file_list_init();
    valid_partition = 0;
    run_one_task();
    CHECK(!sdcard_insert_start_ms() && !insert_events && !mount_present && format_errors == 1);
    device_present = 0;
    run_one_task();
    device_present = valid_partition = fail_mount = 1;
    run_one_task();
    CHECK(!sdcard_insert_start_ms() && !insert_events && !mount_present && format_errors == 2);
}

static void set_le32(uint8_t *p, uint32_t n)
{
    for (int i = 0; i < 4; ++i) p[i] = (uint8_t)(n >> (8*i));
}

/* Two real sectors from a synthetic FAT32 partition. No test opens a
 * host block device. The simulated mount records the exact options. */
static void make_fsinfo(const char *path, uint32_t free_clusters, int valid)
{
    uint8_t bytes[1024] = {0};
    bytes[510] = 0x55; bytes[511] = 0xaa;
    bytes[12] = 2; bytes[13] = 8; bytes[14] = 32; bytes[16] = 2;
    bytes[48] = 1;
    set_le32(bytes + 32, 7500000);
    set_le32(bytes + 36, 8192);
    set_le32(bytes + 512, 0x41615252);
    if (valid) set_le32(bytes + 512 + 484, 0x61417272);
    set_le32(bytes + 512 + 488, free_clusters);
    bytes[1022] = 0x55; bytes[1023] = 0xaa;
    FILE *fp = fopen(path, "wb"); CHECK(fp);
    CHECK(fwrite(bytes, sizeof(bytes), 1, fp) == 1 && fclose(fp) == 0);
}
static void check_fsinfo_mount(int reject)
{
    make_fsinfo("part1.img", 524288, 1);
    make_fsinfo("part2.img", 262144, 1);
    for (int i = 0; i < 4; ++i)
        legacy_records(FILE_TYPE_SD_CALL + i, i + 1, i == 3 ? TEXT_TYPE : VIDEO_TYPE, 0, 0);
    touch_path(SD_MUSIC_PATH "track.mp3");
    free_mib = 2048;
    expect_badges = 1;
    reject_usefree = reject;
    media_file_list_init();
    run_one_task();
    CHECK(cached_mounts == 2 && ordinary_mounts == 2 * reject);
    CHECK(insert_events == 1 && !scan_dialogs && !format_errors);
    CHECK(statfs_calls == 1 && !tuya_statfs_calls && sd_free_space_insufficient() == 2048);
    CHECK(!physical_unlinks && !format_sd_card_status());
    media_record_snapshot created;
    char path[MEDIA_PATH_MAX];
    CHECK(!media_record_create(FILE_TYPE_SD_CALL,1,REC_MODE_MANUAL,VIDEO_TYPE,path,sizeof(path),&created));
    CHECK(created.index == 1);
}
static void test_fsinfo_fast(void) { check_fsinfo_mount(0); }
static void test_fsinfo_retry(void) { check_fsinfo_mount(1); }
static void test_fsinfo_fallback(void)
{
    CHECK(!sdcard_can_usefree(MMCBLKP1_NAME));
    make_fsinfo("part1.img", 524288, 0);
    CHECK(!sdcard_can_usefree(MMCBLKP1_NAME));
    make_fsinfo("part1.img", UINT32_MAX, 1);
    CHECK(!sdcard_can_usefree(MMCBLKP1_NAME));
    make_fsinfo("part1.img", 1000000, 1);
    CHECK(!sdcard_can_usefree(MMCBLKP1_NAME));
    make_fsinfo("part1.img", 600*256+1, 1);
    CHECK(sdcard_can_usefree(MMCBLKP1_NAME));
    make_fsinfo("part1.img", 600*256, 1);
    make_fsinfo("part2.img", 0, 1);
    media_file_list_init();
    run_one_task();
    CHECK(!cached_mounts && ordinary_mounts == 2 && insert_events == 1);
    CHECK(!physical_unlinks && !format_errors);
}

static void hotplug_while_scanning(int eject)
{
    legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 0);
    legacy_records(FILE_TYPE_FLASH_PHOTO, 1, PHOTO_TYPE, 0, 1);
    touch_path(SD_MUSIC_PATH "track.mp3");
    CHECK(mkdir("./mounts/meiou_debug", 0700) == 0);
    media_file_list_init();
    pthread_t worker;
    pause_index_open = 1;
    CHECK(!pthread_create(&worker, NULL, run_hotplug, NULL));
    format_schedule_wait(&scan_paused);
    /* The worker is blocked inside openat holding BOTH recording locks.
     * Any synchronous UI wait here deadlocks the test until its timeout. */
    CHECK(is_sdcard_insert() && sdcard_is_scanning() && !media_record_local_ready());
    CHECK(!sdcard_insert_start_ms() && !insert_events && !scan_dialogs);
    CHECK(media_file_total_get(FILE_TYPE_FLASH_PHOTO, 0) == 1);
    CHECK(media_file_total_get(FILE_TYPE_SD_MUSIC, 0) == 0);
    CHECK(!media_info_get(FILE_TYPE_SD_MUSIC, 0));
    CHECK(media_file_total_get(FILE_TYPE_SD_CALL, 1) == 0);
    media_record_snapshot item;
    char path[MEDIA_PATH_MAX];
    int total = 0;
    CHECK(media_record_page(FILE_TYPE_SD_CALL, 0, 1, &item, &total) == -EAGAIN);
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE,
                              path, sizeof(path), &item) == -EAGAIN);
    forced_scan_media_file(FILE_TYPE_SD_CALL);
    if (eject) device_present = 0;
    format_schedule_release(&release_scan);
    CHECK(!pthread_join(worker, NULL));
    CHECK(!sdcard_is_scanning() && !scan_dialogs);
    CHECK(tuya_statfs_calls == 0 && tuya_stops == 0);
    CHECK(insert_events == !eject && eject_events == eject);
    CHECK(media_record_local_ready() == !eject);
    CHECK(media_file_total_get(FILE_TYPE_SD_MUSIC, 0) == !eject);
    CHECK(media_record_page(FILE_TYPE_SD_CALL, 0, 1, &item, &total) == (eject ? -ENODEV : 1));
    if (eject) CHECK(record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_CLOSED);
}
static void test_hotplug_scan(void) { hotplug_while_scanning(0); }
static void test_hotplug_removed(void) { hotplug_while_scanning(1); }

static void test_hotplug_legacy(void)
{
    /* Native 128 MiB .config data, including a partial page in the next block. */
    for (media_type type = FILE_TYPE_SD_CALL; type <= FILE_TYPE_SD_ALARM; ++type)
        legacy_records(type, 513, type == FILE_TYPE_SD_ALARM ? TEXT_TYPE : VIDEO_TYPE, 0, 0);
    media_file_list_init();
    run_one_task();
    CHECK(insert_events == 1 && !scan_dialogs && media_record_local_ready());
    CHECK(tuya_statfs_calls == 0 && tuya_stops == 0);
    CHECK(tuya_sd_storage_ready() && !tuya_statfs_calls);
    CHECK(allocation_total <= 512U * 1024U);
    for (media_type type = FILE_TYPE_SD_CALL; type <= FILE_TYPE_SD_ALARM; ++type) {
        media_record_snapshot page[2];
        int total;
        CHECK(media_record_page(type, 0, 2, page, &total) == 2 && total == 513);
        CHECK(page[0].index == 512 && page[1].index == 511 && page[0].info.type == type);
        CHECK(media_record_count(type, 1) == 513);
    }
    char path[MEDIA_PATH_MAX];
    media_record_snapshot created;
    CHECK(media_record_create(FILE_TYPE_SD_CALL, 1, REC_MODE_MANUAL, VIDEO_TYPE,
                              path, sizeof(path), &created) == 0);
    CHECK(created.index == 513 && media_record_count(FILE_TYPE_SD_CALL, 0) == 514);
    device_present = 0;
    run_one_task();
    CHECK(!media_record_local_ready() && eject_events == 1);
    device_present = 1;
    run_one_task();
    CHECK(insert_events == 2 && !scan_dialogs && media_record_count(FILE_TYPE_SD_CALL, 0) == 514);
}

static void test_tuya_live_ready(void)
{
    media_file_list_init();
    run_one_task();
    CHECK(media_record_local_ready());
    for (int i=0; i<20; ++i) CHECK(tuya_sd_storage_ready());
    CHECK(!tuya_statfs_calls);
    tuya_mount_present = 0;
    CHECK(!tuya_sd_storage_ready());
    tuya_mount_present = 1;
    device_present = 0;
    CHECK(!tuya_sd_storage_ready());
    device_present = 1;
    unsigned int total, used, free_kb;
    CHECK(tuya_sd_memory_query(&total, &used, &free_kb) && tuya_statfs_calls == 1);
    CHECK(total > 0 && total == used + free_kb);
    media_record_prepare_unmount();
    CHECK(!tuya_sd_storage_ready());
}

static void test_task_eject(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 0); media_file_list_init();
    fail_tuya_mount = 1; run_one_task();
    CHECK(tuya_stops == 1 && !tuya_sd_storage_ready());
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1 && is_sdcard_insert());
    require_closed = 1; device_present = 0; run_one_task();
    CHECK(!is_sdcard_insert() && media_record_count(FILE_TYPE_SD_CALL, 0) == -ENODEV);
    device_present = 1; fail_mount = 1; run_one_task();
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == -ENODEV && media_file_total_get(FILE_TYPE_SD_CALL, 0) == 0);
}
static void test_format_fail_mount(void)
{
    test_api_contract(); initialize_mounted(); require_closed = 1;
    start_format_sd_card(2); CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == -ENODEV);
    fail_mount = 1; run_one_task();
    CHECK(!format_sd_card_status() && media_record_count(FILE_TYPE_SD_CALL, 0) == -ENODEV);
}
static pthread_barrier_t create_start;
static void *create_at_capacity(void *arg)
{
    char path[MEDIA_PATH_MAX]; media_record_snapshot created;
    pthread_barrier_wait(&create_start);
    CHECK(media_record_create(FILE_TYPE_SD_CALL, (char)(intptr_t)arg, REC_MODE_MANUAL, TEXT_TYPE,
                              path, sizeof(path), &created) == 0);
    CHECK(created.index == SD_RECORD_MAX - 1);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) <= SD_RECORD_MAX);
    return NULL;
}
static void test_concurrent_capacity(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, SD_RECORD_MAX - 1, TEXT_TYPE, 1, 0); initialize_mounted();
    pthread_t threads[4]; CHECK(!pthread_barrier_init(&create_start, NULL, 5));
    for (int n = 0; n < 4; ++n) CHECK(!pthread_create(&threads[n], NULL, create_at_capacity, (void *)(intptr_t)(n + 1)));
    pthread_barrier_wait(&create_start);
    for (int n = 0; n < 4; ++n) CHECK(!pthread_join(threads[n], NULL));
    CHECK(!pthread_barrier_destroy(&create_start));
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == SD_RECORD_MAX);
    media_record_snapshot snap; CHECK(media_record_read(FILE_TYPE_SD_CALL, SD_RECORD_MAX - 2, &snap) == 0 && snap.info.is_lock);
    CHECK(media_record_read(FILE_TYPE_SD_CALL, SD_RECORD_MAX - 1, &snap) == 0 && !snap.info.is_lock);
    CHECK(media_record_reload_ready() == 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == SD_RECORD_MAX);
}
static void *perform_delete(void *arg) { (void)arg; delete_file_process(); return NULL; }
static void test_delete_busy_queue(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 1);
    legacy_records(FILE_TYPE_SD_MSG, 1, VIDEO_TYPE, 0, 1); initialize_mounted();
    block_unlink = 1; start_delete_media(DELETE_ALL_CALL);
    pthread_t thread; CHECK(!pthread_create(&thread, NULL, perform_delete, NULL));
    CHECK(!pthread_mutex_lock(&unlink_gate));
    while (!unlink_entered) CHECK(!pthread_cond_wait(&unlink_condition, &unlink_gate));
    CHECK(delete_media_status() > 0);
    start_delete_media(DELETE_ALL_MSG);
    CHECK(delete_media_status() > 0);
    allow_unlink = 1; CHECK(!pthread_cond_broadcast(&unlink_condition)); CHECK(!pthread_mutex_unlock(&unlink_gate));
    CHECK(!pthread_join(thread, NULL));
    CHECK(delete_media_status() > 0 && media_record_count(FILE_TYPE_SD_MSG, 0) == 1);
    delete_file_process(); CHECK(!delete_media_status() && !delete_media_result());
    CHECK(!media_record_count(FILE_TYPE_SD_CALL, 0) && !media_record_count(FILE_TYPE_SD_MSG, 0));
}
static void test_bulk_unindexed_full_card(void)
{
    test_api_contract(); initialize_mounted(); touch_path(SD_CALL_PATH "orphan.AVI"); fail_temp = ENOSPC;
    start_delete_media(DELETE_ALL_CALL); delete_file_process();
    CHECK(!delete_media_result() && !delete_media_status());
    CHECK(access(SD_CALL_PATH "orphan.AVI", F_OK) != 0 && media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
}


static void *delayed_format_request(void *arg)
{
    pause_request_lock = 1;
    start_format_sd_card((int)(intptr_t)arg);
    return NULL;
}
static void *format_to_completion_boundary(void *arg)
{
    pause_format_completion = 1;
    CHECK(sd_format_request_process((int)(intptr_t)arg));
    return NULL;
}
static void test_format_request_handoff(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 0); initialize_mounted();
    pthread_t requester;
    CHECK(!pthread_create(&requester, NULL, delayed_format_request, (void *)(intptr_t)2));
    format_schedule_wait(&request_paused);
    /* A caller paused before the business lock must not expose a request the
     * worker can complete before that caller closes the original indexes. */
    run_one_task();
    format_schedule_release(&release_request);
    CHECK(!pthread_join(requester, NULL));
    run_one_task();
    CHECK(!format_sd_card_status());
    CHECK(record_local_ready() && record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_READY);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
}
static void test_format_busy_request(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 0); initialize_mounted();
    start_format_sd_card(2);
    pthread_t worker;
    CHECK(!pthread_create(&worker, NULL, format_to_completion_boundary, (void *)(intptr_t)2));
    format_schedule_wait(&completion_paused);
    CHECK(format_sd_card_status() && record_local_ready());
    /* Busy requests are ignored, including this final remount/clear window. */
    start_format_sd_card(1);
    format_schedule_release(&release_completion);
    CHECK(!pthread_join(worker, NULL));
    CHECK(!format_sd_card_status());
    CHECK(record_local_ready() && record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_READY);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 1);
}
static void test_format_completion_request(void)
{
    test_api_contract(); legacy_records(FILE_TYPE_SD_CALL, 1, VIDEO_TYPE, 0, 0); initialize_mounted();
    start_format_sd_card(2);
    pthread_t worker, requester;
    CHECK(!pthread_create(&worker, NULL, format_to_completion_boundary, (void *)(intptr_t)2));
    format_schedule_wait(&completion_paused);
    CHECK(!pthread_create(&requester, NULL, delayed_format_request, (void *)(intptr_t)1));
    format_schedule_wait(&request_paused);
    /* The prior worker completes while request 2 is paused before its lock.
     * Once admitted after idle, request 2 must remain visible until processed. */
    format_schedule_release(&release_completion);
    CHECK(!pthread_join(worker, NULL));
    format_schedule_release(&release_request);
    CHECK(!pthread_join(requester, NULL));
    run_one_task();
    CHECK(!format_sd_card_status());
    CHECK(record_local_ready() && record_index_state_get(FILE_TYPE_SD_CALL) == RECORD_INDEX_READY);
    CHECK(media_record_count(FILE_TYPE_SD_CALL, 0) == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    if (sscanf(argv[1], "format-%d", &format_case) == 1) { test_format_flags(); record_index_close_all(); return 0; }
    struct { const char *name; void (*run)(void); } cases[] = {
        {"allocation", test_allocation}, {"api-contract", test_api_contract},
        {"reject-format", test_reject_format}, {"unlink-error", test_unlink_error},
        {"lifecycle-hooks", test_lifecycle_hooks},
        {"creation", test_creation},
        {"text-duplicates", test_text_duplicates},
        {"creation-errors", test_creation_errors},
        {"create-access-error", test_create_access_error},
        {"rollover", test_rollover},
        {"all-locked", test_all_locked},
        {"rollover-failure", test_rollover_failure},
        {"bulk-partial", test_bulk_partial},
        {"bulk-transient-unlink", test_bulk_transient_unlink},
        {"bulk-nonmatching", test_bulk_nonmatching},
        {"bulk-storage", test_bulk_storage},
        {"readonly", test_read_only},
        {"low-space-ties", test_low_space_ties},
        {"low-space-batch", test_low_space_batch},
        {"low-space-errors", test_low_space_errors},
        {"lifecycle-reopen", test_lifecycle_reopen},
        {"video-cleanup", test_video_cleanup},
        {"video-durability", test_video_durability},
        {"photo-async", test_photo_async},
        {"background-scan", test_background_scan},
        {"small-categories", test_small_categories},
        {"tail-delete", test_tail_delete},
        {"bad-path", test_bad_path},
        {"name-exhaustion", test_name_exhaustion},
        {"corrupt-sync", test_corrupt_and_sync_guard},
        {"mount-outcomes", test_mount_outcomes},
        {"tuya-live-ready", test_tuya_live_ready},
        {"fsinfo-fast", test_fsinfo_fast},
        {"fsinfo-retry", test_fsinfo_retry},
        {"fsinfo-fallback", test_fsinfo_fallback},
        {"hotplug-space", test_hotplug_space},
        {"hotplug-space-eject", test_hotplug_space_eject},
        {"hotplug-space-error", test_hotplug_space_error},
        {"hotplug-small", test_hotplug_small},
        {"hotplug-invalid", test_hotplug_invalid},
        {"hotplug-scan", test_hotplug_scan},
        {"hotplug-legacy", test_hotplug_legacy},
        {"hotplug-removed", test_hotplug_removed},
        {"task-eject", test_task_eject},
        {"format-fail-mount", test_format_fail_mount},
        {"format-request-handoff", test_format_request_handoff},
        {"format-busy-request", test_format_busy_request},
        {"format-completion-request", test_format_completion_request},
        {"concurrent-capacity", test_concurrent_capacity},
        {"delete-busy-queue", test_delete_busy_queue},
        {"bulk-unindexed-full-card", test_bulk_unindexed_full_card},


    };
    for (unsigned n = 0; n < sizeof(cases) / sizeof(cases[0]); ++n) {
        if (!strcmp(argv[1], cases[n].name)) {
            cases[n].run(); record_index_close_all();
            printf("PASS file-list %s\n", argv[1]); return 0;
        }
    }
    fprintf(stderr, "Unknown scenario: %s\n", argv[1]); return 2;
}
