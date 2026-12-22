#include "file_api.h"
#include "record_index.h"
#include <errno.h>
#include <pthread.h>
#include "ak_mem.h"
#include <dirent.h>
#include "ak_thread.h"
#include "ak_common.h"
#include "string.h"
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include "stdio.h"
#include <sys/vfs.h>
#include <linux/magic.h>
#include "tuya_stream_storage.h"

#include "leo_api.h"
#define ANYKAOS_PACKAGE_PREFIX "SAT_ANYKAOS_"
#define APP_PACKAGE_PREFIX "SAT_3760E_"
#define UPGRADE_OLD_PACKAGR_PATH "two_wire_indoor.update"
#define MNT0_UPGRADE_PACKAGR_PATH "/mnt/tf0/"
#define MNT_UPGRADE_PACKAGR_PATH "/mnt/tf/"
#define TMP_UPGRADE_PACKAGR_PATH "/tmp/"
static void sdcard_upgrade_package_copy(char *src_dir, char *dst_dir, bool rm_backup);

extern bool sdcard_status_change_push(char, char);

static int sd_mixed_total = 0;
static int sd_mixed_new_total = 0;
static media_info *p_sd_mixed;

static int sd_photo_total = 0;
static int sd_photo_new_total = 0;
static media_info *p_sd_photo;

static int sd_video_total = 0;
static int sd_video_new_total = 0;
static media_info *p_sd_video;

static int sd_music_total = 0;
static int sd_music_new_total = 0;
static media_info *p_sd_music;

static int sd_picture_total = 0;
static int sd_picture_new_total = 0;
static media_info *p_sd_picture;

static int flash_photo_total = 0;
static int flash_photo_new_total = 0;
static media_info *p_flash_photo;

/* Lock order: outer mount lock (if held), business lock, index writer/store.
 * No recording operation takes file_list_mutex or calls UI under this lock. */
static pthread_mutex_t record_business_mutex = PTHREAD_MUTEX_INITIALIZER;
/* Keep UI readiness queries independent of directory I/O under the business lock. */
static bool record_local_mounted = false;
#ifdef SDCARD_PARTITION
static bool tuya_partition_mounted;
#endif

/* Publish physical presence before probing. Only READY exposes the new
 * directory arrays and recording indexes to the UI. */
enum sd_card_state { SD_ABSENT, SD_READY, SD_SCANNING, SD_INVALID };
static char sd_card_inserted = SD_ABSENT;
#define SD_MIN_BYTES (100ULL * 1024 * 1024)

/* Publish with the completed indexes. No insertion notification while
 * capacity, media or unread counts are still being loaded. */
static uint32_t sd_insert_started;

uint32_t sdcard_insert_start_ms(void)
{
    return __atomic_load_n(&sd_insert_started, __ATOMIC_ACQUIRE);
}

static enum sd_card_state sd_state(void)
{
    return __atomic_load_n(&sd_card_inserted, __ATOMIC_ACQUIRE);
}

bool sdcard_is_scanning(void)
{
    return sd_state() == SD_SCANNING;
}

static int sd_read_status(void)
{
    enum sd_card_state state = sd_state();
    if (state == SD_SCANNING) return -EAGAIN;
    return state == SD_READY ? 0 : -ENODEV;
}

static ak_mutex_t file_list_mutex;

static struct statfs diskinfo;

#define VIDEO_DOT ".AVI"
#define PHOTO_DOT ".JPG"
#define PICTURE_DOT ".jpg"
#define PICTURE_E_DOT ".jpeg"
#define MUSIC_DOT ".mp3"
#define VIDEO_FILE_PATH "/mnt/tf/video/"
#define PHOTO_FILE_PATH "/mnt/tf/photo/"

#define MMCBLK_NAME "/dev/mmcblk0"
#define MMCBLKP1_NAME "/dev/mmcblk0p1"
#define MMCBLKP2_NAME "/dev/mmcblk0p2"

#ifdef SDCARD_PARTITION
#define MMCBLK_PATH "/dev/mmcblk0p1"
#define MMCBLK_PATH2 "/dev/mmcblk0p2"
#else
#define MMCBLK_PATH "/dev/mmcblk0"
#endif

#define SD_MIXED_CACHE_PATH SD_MIXED_PATH ".config"
#define SD_PHOTO_CACHE_PATH SD_PHOTO_PATH ".config"
#define SD_VIDEO_CACHE_PATH SD_VIDEO_PATH ".config"
#define SD_CALL_CACHE_PATH SD_CALL_PATH ".config"
#define SD_MSG_CACHE_PATH SD_MSG_PATH ".config"
#define SD_MOTION_CACHE_PATH SD_MOTION_PATH ".config"
#define SD_ALARM_CACHE_PATH SD_ALARM_PATH ".config"
#define FALSH_PHOTO_CACHE_PATH FLASH_PHOTO_PATH ".config"

static void sd_file_sync(media_type type);

#include <stdio.h>
#include <sys/types.h>
#include <sys/stat.h>
#include <unistd.h>
#include <ftw.h>

static unsigned long long dir_total_size = 0;
static int sum_size(const char *fpath, const struct stat *sb, int typeflag, struct FTW *ftw)
{
    if (typeflag == FTW_F)
    { // 处理文件
        dir_total_size += sb->st_size;
    }
    return 0; // 继续遍历
}

unsigned long long SD_card_file_size(media_type type)
{
    if (sd_state() != SD_READY)
    {
        return -1;
    }

    char *dir_path = NULL;
    dir_total_size = 0;
    switch (type)
    {
    case FILE_TYPE_SD_CALL:
        dir_path = SD_CALL_PATH;
        break;
    case FILE_TYPE_SD_MSG:
        dir_path = SD_MSG_PATH;
        break;
    case FILE_TYPE_SD_MOTION:
        dir_path = SD_MOTION_PATH;
        break;

    default:
        break;
    }

    if (!dir_path || nftw(dir_path, sum_size, 20, FTW_PHYS) == -1)
    {
        perror("nftw");
        return 1;
    }
    Debug_Lib("type:%d Directory size is %llukb\n", type, dir_total_size / 1024);
    return dir_total_size;
}

void media_earliest_day_filename_get(media_info *Oldest_file, char *earliest_day)
{
    strncpy(earliest_day, Oldest_file->file_name, 8);
    earliest_day[8] = '\0';
    Debug_Lib("delete earliest_day:%s\n", earliest_day);
}

int media_earliest_day_filenum_get(char *earliest_day, char *path)
{
#if 1
    DIR *dir;
    struct dirent *entry;
    int count = 0;

    dir = opendir(path);

    if (dir == NULL)
    {
        perror("opendir");
        return 1;
    }

    while ((entry = readdir(dir)) != NULL)
    {
        if (strncmp(entry->d_name, earliest_day, strlen(earliest_day)) == 0)
        {
            count++;
        }
        else
        {
            break;
        }
    }

    closedir(dir);
#else
    int count;
    char command[128];
    memset(command, 0, sizeof(command));
    sprintf(command, "find %s -type f -name \"%s*\" | wc -l", path, earliest_day);
    Debug_Lib("%s \n", command);

    char buffer[1024];
    FILE *pipe = popen(command, "r");
    if (pipe)
    {
        fgets(buffer, sizeof(buffer), pipe);
        pclose(pipe);
        count = atoi(buffer);
        Debug_Lib("%s ======>>%d\n", __func__, count);
    }
    else
    {
        Debug_Lib("Command failed.\n");
        return -1;
    }
#endif
    Debug_Lib(":%d,len:%dn", count, strlen(earliest_day));
    return count == 0 ? -1 : count;
}

static bool SD_card_space_flag = false;
#ifdef _DETECT_SPACE_
static unsigned long long call_dir_size = 0;
static unsigned long long msg_dir_size = 0;
static unsigned long long motion_dir_size = 100;
#endif

static const char *record_directory(media_type type)
{
    switch (type)
    {
    case FILE_TYPE_SD_CALL: return SD_CALL_PATH;
    case FILE_TYPE_SD_MSG: return SD_MSG_PATH;
    case FILE_TYPE_SD_MOTION: return SD_MOTION_PATH;
    case FILE_TYPE_SD_ALARM: return SD_ALARM_PATH;
    default: return NULL;
    }
}

static int record_available_locked(void)
{
    if (sd_state() != SD_READY || !record_local_mounted) return -ENODEV;
    if (format_sd_card_status()) return -EBUSY;
    return 0;
}

/* Caller holds record_business_mutex; lifecycle handoffs must not relock. */
static void record_close_locked(void)
{
    __atomic_store_n(&sd_insert_started, 0, __ATOMIC_RELEASE);
    __atomic_store_n(&record_local_mounted, false, __ATOMIC_RELEASE);
#ifdef SDCARD_PARTITION
    __atomic_store_n(&tuya_partition_mounted, false, __ATOMIC_RELEASE);
#endif
    record_index_close_all();
}

void media_record_prepare_unmount(void)
{
    pthread_mutex_lock(&record_business_mutex);
    record_close_locked();
    pthread_mutex_unlock(&record_business_mutex);
}

static void record_mount_result(bool ready)
{
    pthread_mutex_lock(&record_business_mutex);
    __atomic_store_n(&record_local_mounted, ready, __ATOMIC_RELEASE);
    if (!ready) record_index_close_all();
    pthread_mutex_unlock(&record_business_mutex);
}

static int record_reload_type(media_type type)
{
    pthread_mutex_lock(&record_business_mutex);
    int result = (!is_sdcard_insert() || !record_local_mounted) ? -ENODEV :
                 record_index_open(type, record_directory(type));
    pthread_mutex_unlock(&record_business_mutex);
    return result;
}

int media_record_reload_ready(void)
{
    if (sdcard_is_scanning()) return -EAGAIN;
    pthread_mutex_lock(&record_business_mutex);
    int result = 0;
    if (!is_sdcard_insert() || !record_local_mounted) result = -ENODEV;
    else
    {
        for (media_type type = FILE_TYPE_SD_CALL; type <= FILE_TYPE_SD_ALARM; ++type)
        {
            int opened = record_index_open(type, record_directory(type));
            if (!result) result = opened;
        }
    }
    pthread_mutex_unlock(&record_business_mutex);
    return result;
}

int media_record_count(media_type type, int new_only)
{
    int status = sd_read_status();
    return status ? status : record_index_count(type, new_only);
}

int media_record_read(media_type type, int index, media_record_snapshot *out)
{
    int status = sd_read_status();
    return status ? status : record_index_read(type, index, out);
}

int media_record_page(media_type type, int newest_offset, int capacity,
                      media_record_snapshot *out, int *total)
{
    int status = sd_read_status();
    return status ? status : record_index_page(type, newest_offset, capacity, out, total);
}

int media_record_validate(const media_record_snapshot *snapshot,
                          media_record_snapshot *out)
{
    int status = sd_read_status();
    return status ? status : record_index_validate(snapshot, out);
}

int media_record_step_wrap(const media_record_snapshot *snapshot, int delta,
                           media_record_snapshot *out)
{
    int status = sd_read_status();
    return status ? status : record_index_step_wrap(snapshot, delta, out);
}

int media_record_mark_read(const media_record_snapshot *snapshot,
                           media_record_snapshot *updated)
{
    if (sdcard_is_scanning()) return -EAGAIN;
    pthread_mutex_lock(&record_business_mutex);
    int result = record_available_locked();
    if (!result) result = record_index_mark_read(snapshot, updated);
    pthread_mutex_unlock(&record_business_mutex);
    return result;
}

static int record_filesystem_error(void)
{
    /* Keep -EUCLEAN reserved for this operation's committed index mutation. */
    return errno == EUCLEAN ? -EIO : -errno;
}

static int record_unlink_path(const char *path)
{
    int result;
    do { result = unlink(path); } while (result < 0 && errno == EINTR);
    if (!result || errno == ENOENT) return 0;
    return record_filesystem_error();
}

/* Only plain filesystem calls run from index removal callbacks. */
static int record_unlink_media(const media_info *info)
{
    if (info->file_type == TEXT_TYPE) return 0;
    const char *directory = record_directory(info->type);
    if (!directory) return -EINVAL;
    char path[MEDIA_PATH_MAX];
    int length = snprintf(path, sizeof(path), "%s%s", directory, info->file_name);
    if (length < 0 || length >= (int)sizeof(path)) return -ENAMETOOLONG;
    return record_unlink_path(path);
}

static int record_remove_one(const media_info *info, int index, void *context)
{
    (void)index;
    (void)context;
    return record_unlink_media(info);
}

int media_record_delete(const media_record_snapshot *snapshot)
{
    if (sdcard_is_scanning()) return -EAGAIN;
    pthread_mutex_lock(&record_business_mutex);
    int result = record_available_locked();
    if (!result) result = record_index_remove(snapshot, record_remove_one, NULL);
    pthread_mutex_unlock(&record_business_mutex);
    return result;
}

static int record_legacy_mutate(media_type type, int index, bool remove_record)
{
    if (sdcard_is_scanning()) return -EAGAIN;
    pthread_mutex_lock(&record_business_mutex);
    media_record_snapshot snapshot;
    int result = record_available_locked();
    if (!result) result = record_index_read(type, index, &snapshot);
    if (!result)
        result = remove_record ? record_index_remove(&snapshot, record_remove_one, NULL) :
                                 record_index_mark_read(&snapshot, NULL);
    pthread_mutex_unlock(&record_business_mutex);
    return result;
}

/* Keep the legacy time/channel/mode/type filename, with bounded collision
 * retries over the same 60 second values. TEXT duplicates are intentional. */
static int record_name_make(media_info *info, const struct ak_date *date,
                            char *path, size_t capacity)
{
    const char *suffix;
    switch (info->file_type)
    {
    case AUDIO_TYPE: suffix = MUSIC_DOT; break;
    case VIDEO_TYPE: suffix = VIDEO_DOT; break;
    case PHOTO_TYPE: suffix = PHOTO_DOT; break;
    case TEXT_TYPE: suffix = ""; break;
    default: return -EINVAL;
    }
    for (int attempt = 0; attempt < 60; ++attempt)
    {
        int length = snprintf(info->file_name, sizeof(info->file_name),
                              "%04d%02d%02d-%02d%02d%02d-%d%d%d%s",
                              date->year, date->month + 1, date->day + 1,
                              date->hour, date->minute, (date->second + attempt) % 60,
                              info->ch, info->mode, info->file_type, suffix);
        if (length < 0 || length >= (int)sizeof(info->file_name)) return -ENAMETOOLONG;
        length = snprintf(path, capacity, "%s%s", record_directory(info->type), info->file_name);
        if (length < 0 || (size_t)length >= capacity) return -ENAMETOOLONG;
        if (info->file_type == TEXT_TYPE) return 0;
        if (access(path, F_OK) != 0) return errno == ENOENT ? 0 : record_filesystem_error();
    }
    return -EEXIST;
}

int media_record_create(media_type type, char ch, char mode,
                        record_file_type file_type, char *path,
                        size_t path_capacity, media_record_snapshot *created)
{
    if (created)
    {
        memset(created, 0, sizeof(*created));
        created->index = -1;
    }
    if (path && path_capacity) path[0] = '\0';
    if (!record_index_is_type(type) || !path || !path_capacity || !created) return -EINVAL;
    int status = sd_read_status();
    if (status) return status;
    if (format_sd_card_status()) return -EBUSY;
    struct ak_date date;
    memset(&date, 0, sizeof(date));
    if (ak_get_localdate(&date) < 0) return -EIO;
    media_info incoming;
    memset(&incoming, 0, sizeof(incoming));
    incoming.type = type;
    incoming.ch = ch;
    incoming.mode = mode;
    incoming.file_type = file_type;
    incoming.is_new = 1;

    pthread_mutex_lock(&record_business_mutex);
    int result = record_available_locked();
    if (!result && __atomic_load_n(&SD_card_space_flag, __ATOMIC_ACQUIRE)) result = -EBUSY;
    if (!result) result = record_name_make(&incoming, &date, path, path_capacity);
    int total = result ? result : record_index_count(type, 0);
    if (!result && total < 0) result = total;
    if (!result && total >= SD_RECORD_MAX)
    {
        media_record_snapshot oldest;
        int index;
        for (index = 0; index < total; ++index)
        {
            result = record_index_read(type, index, &oldest);
            if (result || !oldest.info.is_lock) break;
        }
        if (!result && index == total) result = -ENOSPC;
        if (!result)
        {
            result = record_index_remove(&oldest, record_remove_one, NULL);
            /* This removal committed, but this CREATE did not append. */
            if (result == -EUCLEAN) result = -EROFS;
        }
    }
    if (!result) result = record_index_append(type, &incoming, created);
    pthread_mutex_unlock(&record_business_mutex);
    if (result && result != -EUCLEAN) path[0] = '\0';
    return result;
}

struct record_range_remove
{
    int first;
    int limit;
    int removed;
    bool stop_at_video;
    bool stopped;
};

static int record_remove_range(const media_info *info, int index, void *context)
{
    struct record_range_remove *range = context;
    if (range->stopped || index < range->first || range->removed >= range->limit) return 1;
    int result = record_unlink_media(info);
    if (result)
    {
        range->stopped = true;
        return result;
    }
    ++range->removed;
    if (range->stop_at_video && info->file_type == VIDEO_TYPE) range->stopped = true;
    return 0;
}

bool media_tail_delete(media_type type, int index)
{
    if (type != FILE_TYPE_SD_CALL && type != FILE_TYPE_SD_MSG && type != FILE_TYPE_SD_MOTION) return false;
    if (sdcard_is_scanning()) return false;
    pthread_mutex_lock(&record_business_mutex);
    int result = record_available_locked();
    int total = result ? result : record_index_count(type, 0);
    if (!result && total < 0) result = total;
    if (!result && (index < 0 || index > total)) result = -ERANGE;
    struct record_range_remove range = {index, SD_RECORD_MAX, 0, false, false};
    int removed = 0;
    if (!result && index < total)
        result = record_index_remove_where(type, record_remove_range, &range, &removed);
    pthread_mutex_unlock(&record_business_mutex);
    return result == 0;
}

/* Active cleanup policy: greatest count, ties MSG then MOTION, remain in the
 * chosen class until empty, and check space after 500 entries or one VIDEO. */
static int record_space_type(media_type *type)
{
    int call = record_index_count(FILE_TYPE_SD_CALL, 0);
    int msg = record_index_count(FILE_TYPE_SD_MSG, 0);
    int motion = record_index_count(FILE_TYPE_SD_MOTION, 0);
    if (call < 0) return call;
    if (msg < 0) return msg;
    if (motion < 0) return motion;
    if (!(call || msg || motion)) return 0;
    *type = motion > msg ? (motion < call ? FILE_TYPE_SD_CALL : FILE_TYPE_SD_MOTION) :
                          (msg < call ? FILE_TYPE_SD_CALL : FILE_TYPE_SD_MSG);
    return 1;
}

static void SD_card_space_clear(void)
{
    pthread_mutex_lock(&record_business_mutex);
    media_type type;
    int result = record_available_locked();
    int selected = result ? result : record_space_type(&type);
    while (selected > 0)
    {
        if (!is_sdcard_insert()) break;
        struct record_range_remove range = {0, 500, 0, true, false};
        int removed = 0;
        result = record_index_remove_where(type, record_remove_range, &range, &removed);
        if (result || !removed) break;
        if (statfs(SD_BASE_PATH, &diskinfo) != 0) break;
        unsigned long long free_disk = (unsigned long long)diskinfo.f_bfree * diskinfo.f_bsize;
        if ((free_disk >> 20) > 600) break;
        int total = record_index_count(type, 0);
        if (total < 0) break;
        if (!total) selected = record_space_type(&type);
    }
    pthread_mutex_unlock(&record_business_mutex);
}

void detect_sd_free_space(void)
{
    // int count = 10;
    // while (count --)
    {
        if (statfs(SD_BASE_PATH, &diskinfo) != 0) return;
        unsigned long long blocksize = diskinfo.f_bsize;
        unsigned long long totalsize = blocksize * diskinfo.f_blocks;
        unsigned long long freeDisk = diskinfo.f_bfree * blocksize;
        // unsigned long long availableDisk = diskinfo.f_bavail * blocksize;
        if (((totalsize) >> 20) > 1000 && ((freeDisk) >> 20) < 500)
        {
            // Debug_Lib("\033[1;31m blocksize:%llu \033[0m\n",blocksize);
            // Debug_Lib("\033[1;31m totalsize:%llu \033[0m\n",((totalsize)>>20));
            // Debug_Lib("\033[1;31m freeDisk:%llu \033[0m\n",freeDisk);
            // Debug_Lib("\033[1;31m availableDisk:%llu \033[0m\n",availableDisk);
            __atomic_store_n(&SD_card_space_flag, true, __ATOMIC_RELEASE);
        }
        Debug_Lib("\033[1;%dm The SD card memory space is insufficient %lluM. The SD card memory space is cleared. Procedure \033[0m\n", __atomic_load_n(&SD_card_space_flag, __ATOMIC_ACQUIRE) ? 31 : 32, ((freeDisk) >> 20));
        // else{
        //     break;
        // }
    }
}

int sd_free_space_insufficient(void)
{
    if (sd_state() != SD_READY) return 0;
    unsigned long long total_blocks = diskinfo.f_bsize;
    unsigned long long freeDisk = diskinfo.f_bfree * total_blocks;
    return ((freeDisk) >> 20);
}

void get_SD_space(unsigned long *bavail, unsigned long *disk_all_space)
{
    if (sd_state() != SD_READY)
    {
        *bavail = *disk_all_space = 0;
        return;
    }
    unsigned long long total_blocks = diskinfo.f_bsize;

    *disk_all_space = (diskinfo.f_blocks * total_blocks) >> 20; // MB

    *bavail = (diskinfo.f_bavail * total_blocks) >> 20; // MB

    return;
}

static int _video_bad_path_check(const char *file, char *damaged_file)
{
    char bad_file_path[MEDIA_PATH_MAX];
    sprintf(bad_file_path, "%stemp", file);
    if (access(bad_file_path, F_OK) == 0)
    {
        if (damaged_file != NULL)
        {

            strcpy(damaged_file, bad_file_path);
        }
        return 1;
    }
    memset(bad_file_path, 0, sizeof(bad_file_path));
    sprintf(bad_file_path, "%s", file);
    if (access(bad_file_path, F_OK) != 0)
    {
        return 1;
    }
    return 0;
}
static int _photo_bad_path_check(const char *file, char *badfile)
{

    sprintf(badfile, "%s", file);
    if (access(badfile, F_OK) == 0)
    {
        return 0;
    }
    return 1;
}

/* Music/picture lists only store FILE_NAME_MAX bytes. Keep the relative
 * path so nested files can be opened; this also bounds the recursion depth. */
static void scan_background_files(media_type type, char *path, size_t root,
                                  media_info *items, int *total, int limit)
{
    size_t base = strlen(path);
    DIR *dir = opendir(path);
    if (!dir) return;
    struct dirent *entry;
    unsigned visited = 0;
    while (*total < limit && (entry = readdir(dir)) != NULL)
    {
        if (++visited % 64 == 0) ak_sleep_ms(1);
        const char *name = entry->d_name;
        if (!strcmp(name, ".") || !strcmp(name, "..")) continue;
        size_t len = strlen(name);
        if (base + len - root >= FILE_NAME_MAX) continue;
        memcpy(path + base, name, len + 1);
        unsigned char kind = entry->d_type;
        if (kind == DT_UNKNOWN)
        {
            struct stat st;
            if (lstat(path, &st) != 0) continue;
            if (S_ISDIR(st.st_mode)) kind = DT_DIR;
            if (S_ISREG(st.st_mode)) kind = DT_REG;
        }
        if (kind == DT_DIR)
        {
            path[base + len] = '/';
            path[base + len + 1] = '\0';
            scan_background_files(type, path, root, items, total, limit);
            continue;
        }
        if (kind != DT_REG) continue;
        const char *ext = strrchr(name, '.');
        if (!ext) continue;
        if (type == FILE_TYPE_SD_MUSIC)
        {
            if (strcmp(ext, MUSIC_DOT) || _video_bad_path_check(path, NULL)) continue;
        }
        else if (strcmp(ext, PICTURE_DOT) && strcmp(ext, PICTURE_E_DOT) && strcmp(ext, PHOTO_DOT))
            continue;
        media_info *item = &items[(*total)++];
        memset(item, 0, sizeof(*item));
        item->type = type;
        item->file_type = type == FILE_TYPE_SD_MUSIC ? AUDIO_TYPE : PHOTO_TYPE;
        memcpy(item->file_name, path + root, base + len - root + 1);
    }
    closedir(dir);
    path[base] = '\0';
}

static void sd_media_file_load(media_type type, media_info *items, int *total, int *unread, int max)
{
    const char *path;
    switch (type)
    {
    case FILE_TYPE_SD_MIXED:
    case FILE_TYPE_SD_MIXED_PHOTO:
    case FILE_TYPE_SD_MIXED_VIDEO: path = SD_MIXED_CACHE_PATH; break;
    case FILE_TYPE_SD_PHOTO: path = SD_PHOTO_CACHE_PATH; break;
    case FILE_TYPE_SD_VIDEO: path = SD_VIDEO_CACHE_PATH; break;
    case FILE_TYPE_FLASH_PHOTO: path = FALSH_PHOTO_CACHE_PATH; break;
    default: return;
    }

    FILE *fp = fopen(path, "rb");
    if (!fp)
    {
        if (errno == ENOENT)
        {
            fp = fopen(path, "ab");
            if (fp) fclose(fp);
        }
        return;
    }
    media_info item;
    while (*total < max && fread(&item, sizeof(item), 1, fp) == 1)
    {
        if (!item.file_name[0])
        {
            fclose(fp);
            unlink(path);
            return;
        }
        items[(*total)++] = item;
        if (item.is_new) ++*unread;
    }
    fclose(fp);
}

static void sd_file_sync(media_type type)
{
    if (record_index_is_type(type)) return;
    FILE *fp;
    if (type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO)
    {
        fp = fopen(SD_MIXED_CACHE_PATH, "wb");
        if (fp == NULL)
        {

            Debug_Lib(SD_MIXED_PATH "not exit \n\r");
            return;
        }
        fwrite(p_sd_mixed, sd_mixed_total * sizeof(media_info), 1, fp);
        fclose(fp);
        system("sync");
    }
    else if (type == FILE_TYPE_SD_PHOTO)
    {
        fp = fopen(SD_PHOTO_CACHE_PATH, "wb");
        if (fp == NULL)
        {

            Debug_Lib(SD_PHOTO_CACHE_PATH "not exit \n\r");
            return;
        }
        fwrite(p_sd_photo, sd_photo_total * sizeof(media_info), 1, fp);
        fclose(fp);
        system("sync");
    }
    else if (type == FILE_TYPE_FLASH_PHOTO)
    {
        fp = fopen(FALSH_PHOTO_CACHE_PATH, "wb");
        if (fp == NULL)
        {

            Debug_Lib(FALSH_PHOTO_CACHE_PATH "not exit \n\r");
            return;
        }
        fwrite(p_flash_photo, flash_photo_total * sizeof(media_info), 1, fp);
        fclose(fp);
        system("sync");
    }
    else
    {
        fp = fopen(SD_VIDEO_CACHE_PATH, "wb");
        if (fp == NULL)
        {

            Debug_Lib(SD_VIDEO_CACHE_PATH "not exit \n\r");
            return;
        }
        fwrite(p_sd_video, sd_video_total * sizeof(media_info), 1, fp);
        fclose(fp);
        system("sync");
    }
}

static int scan_media_file(media_type type)
{
    if (record_index_is_type(type)) return record_reload_type(type);

    if ((type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO) && (access(SD_MIXED_PATH, F_OK) != 0))
    {

        Debug_Lib("%s non-existent \n\r", SD_MIXED_PATH);
        return -1;
    }
    else if ((type == FILE_TYPE_SD_PHOTO) && (access(SD_PHOTO_PATH, F_OK) != 0))
    {

        Debug_Lib("%s non-existent \n\r", SD_PHOTO_PATH);
        return -1;
    }
    else if ((type == FILE_TYPE_SD_VIDEO) && (access(SD_VIDEO_PATH, F_OK) != 0))
    {

        Debug_Lib("%s non-existent \n\r", SD_VIDEO_PATH);
        return -1;
    }
    else if ((type == FILE_TYPE_SD_MUSIC) && (access(SD_MUSIC_PATH, F_OK) != 0))
    {

        Debug_Lib("%s non-existent \n\r", SD_MUSIC_PATH);
        return -1;
    }
    else if ((type == FILE_TYPE_SD_PICTURE) && (access(SD_PICTURE_PATH, F_OK) != 0))
    {

        Debug_Lib("%s non-existent \n\r", SD_PICTURE_PATH);
        return -1;
    }
    else if ((type == FILE_TYPE_FLASH_PHOTO) && (access(FLASH_PHOTO_PATH, F_OK) != 0))
    {

        Debug_Lib("%s non-existent \n\r", FLASH_PHOTO_PATH);
        system("mkdir " FLASH_PHOTO_PATH);
        return -1;
    }
    else if (type >= FILE_TYPE_NONE)
    {

        Debug_Lib("unknown file type \n\r");
        return -1;
    }

    media_info *p_array = NULL;
    int *p_total = NULL;
    int *p_new_total = NULL;

    Debug_Lib("scan_media_file type: %d \n\r", type);
    if (type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO)
    {

        sd_mixed_total = sd_mixed_new_total = 0;
        p_array = p_sd_mixed;
        p_total = &sd_mixed_total;
        p_new_total = &sd_mixed_new_total;
        sd_media_file_load(type, p_array, p_total, p_new_total, SD_MIXED_MAX);
    }
    else if (type == FILE_TYPE_SD_PHOTO)
    {

        sd_photo_total = sd_photo_new_total = 0;
        p_array = p_sd_photo;
        p_total = &sd_photo_total;
        p_new_total = &sd_photo_new_total;
        sd_media_file_load(type, p_array, p_total, p_new_total, SD_PHOTO_MAX);
    }
    else if (type == FILE_TYPE_SD_VIDEO)
    {

        sd_video_total = sd_video_new_total = 0;
        p_array = p_sd_video;
        p_total = &sd_video_total;
        p_new_total = &sd_video_new_total;
        sd_media_file_load(type, p_array, p_total, p_new_total, SD_VIDEO_MAX);
    }
    else if (type == FILE_TYPE_SD_MUSIC)
    {

        char path[MEDIA_PATH_MAX] = SD_MUSIC_PATH;
        sd_music_total = sd_music_new_total = 0;
        scan_background_files(type, path, strlen(path), p_sd_music, &sd_music_total, SD_MUSIC_MAX);
    }
    else if (type == FILE_TYPE_SD_PICTURE)
    {

        char path[MEDIA_PATH_MAX] = SD_PICTURE_PATH;
        sd_picture_total = sd_picture_new_total = 0;
        scan_background_files(type, path, strlen(path), p_sd_picture, &sd_picture_total, SD_PICTURE_MAX);
    }
    else if (type == FILE_TYPE_FLASH_PHOTO)
    {
        flash_photo_total = flash_photo_new_total = 0;
        p_array = p_flash_photo;
        p_total = &flash_photo_total;
        p_new_total = &flash_photo_new_total;
        sd_media_file_load(type, p_array, p_total, p_new_total, FLASH_PHOTO_MAX);
        system("sync");
    }

    return 0;
}

static long sd_file_create(void)
{
    pthread_mutex_lock(&record_business_mutex);
    bool ready = record_local_mounted && is_sdcard_insert();
    pthread_mutex_unlock(&record_business_mutex);
    if (!ready) return 0;
    /* Reset counts even when mkdir or a directory lookup fails on a new card. */
    sd_mixed_total = sd_mixed_new_total = 0;
    sd_photo_total = sd_photo_new_total = 0;
    sd_video_total = sd_video_new_total = 0;
    sd_music_total = sd_music_new_total = 0;
    sd_picture_total = sd_picture_new_total = 0;
    if (MIX_PHOTOS_AND_VIDEOS_FILE)
        mkdir(SD_MIXED_PATH, 0777);
    else
    {
        mkdir(SD_PHOTO_PATH, 0777);
        mkdir(SD_VIDEO_PATH, 0777);
    }
    if (BG_MIUSIC_FILE_ENABLE) mkdir(SD_MUSIC_PATH, 0777);
    if (BG_PICTURE_FILE_ENABLE) mkdir(SD_PICTURE_PATH, 0777);
    if (REC_CALL_FILE_ENABLE) mkdir(SD_CALL_PATH, 0777);
    if (REC_MSG_FILE_ENABLE) mkdir(SD_MSG_PATH, 0777);
    if (REC_MOTION_FILE_ENABLE) mkdir(SD_MOTION_PATH, 0777);
    if (REC_ALARM_FILE_ENABLE) mkdir(SD_ALARM_PATH, 0777);
    if (MIX_PHOTOS_AND_VIDEOS_FILE)
    {
        scan_media_file(FILE_TYPE_SD_MIXED);
    }
    else
    {
        scan_media_file(FILE_TYPE_SD_PHOTO);
        scan_media_file(FILE_TYPE_SD_VIDEO);
    }
    if (BG_MIUSIC_FILE_ENABLE)
    {
        scan_media_file(FILE_TYPE_SD_MUSIC);
    }
    if (BG_PICTURE_FILE_ENABLE)
    {
        scan_media_file(FILE_TYPE_SD_PICTURE);
    }
    struct ak_timeval records_begin, records_end;
    ak_get_ostime(&records_begin);
    if (REC_CALL_FILE_ENABLE)
    {
        scan_media_file(FILE_TYPE_SD_CALL);
    }
    if (REC_MSG_FILE_ENABLE)
    {
        scan_media_file(FILE_TYPE_SD_MSG);
    }
    if (REC_MOTION_FILE_ENABLE)
    {
        scan_media_file(FILE_TYPE_SD_MOTION);
    }
    if (REC_ALARM_FILE_ENABLE)
    {
        scan_media_file(FILE_TYPE_SD_ALARM);
    }
    /* Index writers handle durability. A hotplug read must not flush all filesystems. */
    ak_get_ostime(&records_end);
    return (long)ak_diff_ms_time(&records_end, &records_begin);
}

/* 1:格式化室内机分区，2:格式化涂鸦分区 ,3.新建并格式化所有分区*/
int format_sd_flag = 0;
extern bool _sdcard_format(int);
static bool sd_format_process(void)
{
    /* Close before directory removal as well as before the formatter itself. */
    media_record_prepare_unmount();
    system("cd /");
#ifdef SDCARD_PARTITION
    if (__atomic_load_n(&format_sd_flag, __ATOMIC_ACQUIRE) == 2)
    {
        system("rm -rf /mnt/tf2/*");
        system("umount " SD_BASE_PATH2);
        return _sdcard_format(2);
    }
#endif
    system("rm -rf /mnt/tf/*");
    system("umount " SD_BASE_PATH);
    return _sdcard_format(1);
}

bool copy_to_sd_flag = false;
static void copy_to_sd_process(void)
{
    if (access(SD_BACKUP_PATH, F_OK) != 0)
    {

        char buf[128] = {0};
        sprintf(buf, "mkdir %s", SD_BACKUP_PATH);
        system(buf);
        ak_sleep_ms(20);
        system("sync");
    }
    system("mv " FLASH_PHOTO_PATH "*.JPG " SD_BACKUP_PATH);
    ak_sleep_ms(20);
    system("sync");
    ak_sleep_ms(20);
}

static bool record_bulk_matches(const char *name)
{
    size_t length = strlen(name);
    return name[0] != '.' && length >= 3 &&
           (!strcmp(name + length - 3, "AVI") || !strcmp(name + length - 3, "JPG"));
}

static int record_remove_all_matching(const media_info *info, int index, void *context)
{
    (void)index;
    bool *media_failure = context;
    if (info->file_type == TEXT_TYPE) return 0;
    /* The legacy bulk scope is *AVI and *JPG. Keep other physical entries and
     * report a partial result instead of silently discarding their metadata. */
    if (!record_bulk_matches(info->file_name)) return -EOPNOTSUPP;
    int result = record_unlink_media(info);
    if (result) *media_failure = true;
    return result;
}

static int record_remove_unindexed(media_type type, int *removed)
{
    *removed = 0;
    const char *directory = record_directory(type);
    DIR *dir = opendir(directory);
    if (!dir) return record_filesystem_error();
    int result = 0;
    for (;;)
    {
        errno = 0;
        struct dirent *entry = readdir(dir);
        if (!entry)
        {
            if (errno && !result) result = record_filesystem_error();
            break;
        }
        if (!record_bulk_matches(entry->d_name)) continue;
        char path[MEDIA_PATH_MAX];
        int length = snprintf(path, sizeof(path), "%s%s", directory, entry->d_name);
        int outcome = length < 0 || length >= (int)sizeof(path) ? -ENAMETOOLONG : record_unlink_path(path);
        if (!outcome) ++*removed;
        else if (!result) result = outcome;
    }
    if (closedir(dir) != 0 && !result) result = record_filesystem_error();
    return result;
}

static int record_delete_all_locked(media_type type)
{
    int result = record_available_locked();
    if (result) return result;
    int removed = 0;
    bool media_failure = false;
    result = record_index_remove_where(type, record_remove_all_matching, &media_failure, &removed);
    int state = record_index_state_get(type);
    if (state == RECORD_INDEX_CLOSED || state == RECORD_INDEX_FAULT || state == RECORD_INDEX_READ_ONLY)
        return result;
    /* A directory retry must not unlink a retained indexed entry after its
     * failed callback. Report partial completion and leave the next retry to
     * an explicit request. Unsupported nonmatches cannot occur in this pass. */
    if (media_failure || (result && result != -EOPNOTSUPP && result != -ENOSPC)) return result;
    int extra_removed = 0;
    int extra_error = record_remove_unindexed(type, &extra_removed);
    /* Full cards can also have only unindexed AVI/JPG available to free space. */
    if (result == -ENOSPC && extra_removed && state == RECORD_INDEX_READY)
        result = record_index_remove_where(type, record_remove_all_matching, &media_failure, &removed);
    return result ? result : extra_error;
}

int delete_file_flag = 0;
static int delete_file_active = 0;
static int delete_file_result = 0;

static void delete_file_process(void)
{
    __atomic_store_n(&delete_file_active, 1, __ATOMIC_RELEASE);
    int requested = __atomic_exchange_n(&delete_file_flag, 0, __ATOMIC_ACQ_REL);
    if (requested & DELETE_ALL_SD_PHOTO)
    { /// photo

        if (access(SD_PHOTO_PATH, F_OK) == 0)
        {

            system("rm " SD_PHOTO_CACHE_PATH);
            system("rm -rf " SD_PHOTO_PATH "*JPG");

            scan_media_file(FILE_TYPE_SD_PHOTO);
            Debug_Lib("\033[31m delete sd photo \n\r");
        }
    }

    if (requested & DELETE_ALL_SD_VIDEO)
    { /// video

        if (access(SD_VIDEO_PATH, F_OK) == 0)
        {

            system("rm " SD_VIDEO_CACHE_PATH);
            system("rm -rf " SD_VIDEO_PATH "*AVI*");

            scan_media_file(FILE_TYPE_SD_VIDEO);

            Debug_Lib("\033[31m delete sd video \n\r");
        }
    }
    if (MIX_PHOTOS_AND_VIDEOS_FILE)
    {
        if (requested & DELETE_ALL_MIXED)
        { /// mixed

            if (access(SD_MIXED_PATH, F_OK) == 0)
            {

                system("rm " SD_MIXED_CACHE_PATH);
                system("rm -rf " SD_MIXED_PATH "*.*");
                scan_media_file(FILE_TYPE_SD_MIXED);
                Debug_Lib("\033[31m delete sd mixed file \n\r");
            }
        }

        if (requested & DELETE_ALL_MIXED_PHOTO)
        {
            for (int i = 0; i < sd_mixed_total; i++)
            {
                media_info *media = media_info_get(FILE_TYPE_SD_MIXED, i);
                if (media->type == FILE_TYPE_SD_MIXED_PHOTO)
                {
                    media_file_delete(FILE_TYPE_SD_MIXED, i);
                    i--;
                }
            }
        }

        if (requested & DELETE_ALL_MIXED_VIDEO)
        {
            for (int i = 0; i < sd_mixed_total; i++)
            {
                media_info *media = media_info_get(FILE_TYPE_SD_MIXED, i);
                if (media->type == FILE_TYPE_SD_MIXED_VIDEO)
                {
                    media_file_delete(FILE_TYPE_SD_MIXED, i);
                    i--;
                }
            }
        }
        scan_media_file(FILE_TYPE_SD_MIXED);
    }

    if (requested & DELETE_ALL_FLASH_PHOTO)
    { /// photo

        if (access(FLASH_PHOTO_PATH, F_OK) == 0)
        {
            system("rm -rf " FLASH_PHOTO_PATH "*JPG");
            system("rm -rf " FLASH_PHOTO_PATH "*jpg");

            system("rm " FALSH_PHOTO_CACHE_PATH);
            scan_media_file(FILE_TYPE_FLASH_PHOTO);

            Debug_Lib("\033[31m delete flash photo \n\r");
        }
    }

    if (requested & DELETE_ALL_MUSIC)
    { /// music
        if (access(SD_MUSIC_PATH, F_OK) == 0)
        {
            system("rm -rf " SD_MUSIC_PATH "*MP3");
            system("rm -rf " SD_MUSIC_PATH "*mp3");
            scan_media_file(FILE_TYPE_SD_MUSIC);

            Debug_Lib("\033[31m delete sd music \n\r");
        }
    }
    if (requested & DELETE_ALL_PICTURE)
    {
        if (access(SD_PICTURE_PATH, F_OK) == 0)
        {
            system("rm -rf " SD_PICTURE_PATH "*JPG");
            system("rm -rf " SD_PICTURE_PATH "*jpg");
            scan_media_file(FILE_TYPE_SD_PICTURE);

            Debug_Lib("\033[31m delete sd music \n\r");
        }
    }

    int result = 0;
    pthread_mutex_lock(&record_business_mutex);
    const enum delete_flag flags[] = {DELETE_ALL_CALL, DELETE_ALL_MSG, DELETE_ALL_MOTION, DELETE_ALL_ALARM};
    for (int n = 0; n < 4; ++n)
    {
        if (requested & flags[n])
        {
            int outcome = record_delete_all_locked(FILE_TYPE_SD_CALL + n);
            if (!result) result = outcome;
        }
    }
    pthread_mutex_unlock(&record_business_mutex);
    if (requested)
    {
        fflush(stdout);
        ak_sleep_ms(20);
        system("sync");
    }
    __atomic_store_n(&delete_file_result, result, __ATOMIC_RELEASE);
    __atomic_store_n(&delete_file_active, 0, __ATOMIC_RELEASE);
}

#include <sys/mount.h>
bool umount_mmcblk(void)
{
    media_record_prepare_unmount();
    char umount_str[128] = {0};
    sprintf(umount_str, "umount %s", SD_BASE_PATH);
    system(umount_str);
    Debug_Lib("\n\n\n:%s\n", umount_str);

#ifdef SDCARD_PARTITION
    memset(umount_str, 0, sizeof(umount_str));
    sprintf(umount_str, "umount %s", SD_BASE_PATH2);
    system(umount_str);
    Debug_Lib("\n\n\n:%s\n", umount_str);
#endif
    return true;
}

static bool record_local_ready(void)
{
    return __atomic_load_n(&record_local_mounted, __ATOMIC_ACQUIRE);
}

bool media_record_local_ready(void)
{
    return sd_state() == SD_READY && !format_sd_card_status() && record_local_ready();
}

bool tuya_sd_storage_ready(void)
{
    /* Called from the live video path. statfs on an uncached second FAT can
     * block it for seconds. Check the actual mount and block device instead. */
    if (!media_record_local_ready()) return false;
#ifdef SDCARD_PARTITION
    if (!__atomic_load_n(&tuya_partition_mounted, __ATOMIC_ACQUIRE)) return false;
    const char *source = MMCBLK_PATH2;
#else
    const char *source = access(MMCBLKP1_NAME, F_OK) == 0 ? MMCBLKP1_NAME : MMCBLK_NAME;
#endif
    struct stat device, root;
    return stat(source, &device) == 0 && S_ISBLK(device.st_mode) &&
           stat(TUYA_SD_PATH, &root) == 0 && S_ISDIR(root.st_mode) &&
           root.st_dev == device.st_rdev;
}

static bool sd_mount_device(const char *source, const char *target, bool hotplug)
{
    bool usefree = hotplug && sdcard_can_usefree(source);
    bool result = mount(source, target, "vfat", 0,
                        usefree ? "errors=continue,usefree" : "errors=continue") == 0;
    if (!result && usefree && errno == EINVAL)
    {
        /* Keep compatibility with kernels that reject the option. */
        usefree = false;
        result = mount(source, target, "vfat", 0, "errors=continue") == 0;
    }
    if (!result && errno == EBUSY)
    {
        struct statfs fs;
        /* Repeated mount calls are normal during formatting. A plain fallback
         * directory must never qualify as an already mounted local VFAT. */
        result = statfs(target, &fs) == 0 && fs.f_type == MSDOS_SUPER_MAGIC;
        usefree = false; /* An existing mount has its own options. */
    }
    if (hotplug)
        printf("[SD] %s mounted=%d usefree=%d\n", target, result, result && usefree);
    if (!strcmp(target, SD_BASE_PATH)) record_mount_result(result);
#ifdef SDCARD_PARTITION
    if (!strcmp(target, SD_BASE_PATH2))
        __atomic_store_n(&tuya_partition_mounted, result, __ATOMIC_RELEASE);
#endif
    return result;
}

bool _mount_mmcblk(int index)
{
    switch (index)
    {
    case 0: return sd_mount_device(MMCBLK_NAME, SD_BASE_PATH0, false);
    case 1: return sd_mount_device(MMCBLKP1_NAME, SD_BASE_PATH, false);
    case 2: return sd_mount_device(MMCBLKP2_NAME, SD_BASE_PATH2, false);
    default: return false;
    }
}
static bool sd_mount_partitions(bool hotplug)
{
    const char *source = access(MMCBLKP1_NAME, F_OK) == 0 ? MMCBLKP1_NAME : MMCBLK_NAME;
    bool local = sd_mount_device(source, SD_BASE_PATH, hotplug);
#ifdef SDCARD_PARTITION
    bool tuya = sd_mount_device(MMCBLK_PATH2, SD_BASE_PATH2, hotplug);
    return local && tuya;
#else
    return local;
#endif
}

bool mount_mmcblk(void)
{
    return sd_mount_partitions(false);
}

bool is_mounted(const char *source, const char *target)
{
    struct stat st;
    if (stat(target, &st) == 0 && S_ISDIR(st.st_mode))
    {
        return true;
    }
    else
    {
        return false;
    }
}

static bool sd_mount_and_load(bool hotplug)
{
    mkdir(SD_BASE_PATH0, 0777);
    mkdir(SD_BASE_PATH, 0777);
#ifdef SDCARD_PARTITION
    mkdir(SD_BASE_PATH2, 0777);
#endif
    struct ak_timeval start, mounted, indexed;
    ak_get_ostime(&start);
    bool both_mounted = sd_mount_partitions(hotplug);
    ak_get_ostime(&mounted);
    if (!record_local_ready() || (hotplug && access(MMCBLK_NAME, F_OK) != 0)) return false;
    struct ak_timeval before_space, after_space;
    ak_get_ostime(&before_space);
    int space_rc = statfs(SD_BASE_PATH, &diskinfo);
    ak_get_ostime(&after_space);
    if (space_rc != 0 || diskinfo.f_type != MSDOS_SUPER_MAGIC ||
        (unsigned long long)diskinfo.f_blocks * diskinfo.f_bsize < SD_MIN_BYTES ||
        (hotplug && access(MMCBLK_NAME, F_OK) != 0))
    {
        media_record_prepare_unmount();
        return false;
    }
    /* A successful mount was explicitly VFAT; EBUSY was checked by
     * sd_mount_device. A second statfs on tf2 here would walk its FAT
     * just to check the type. Tuya queries capacity when it needs it. */
    if (!both_mounted) tuya_stream_storage_stop(true);

    struct ak_timeval local_checked;
    ak_get_ostime(&local_checked);
    long records_ms = sd_file_create();
    ak_get_ostime(&indexed);
    long index_ms = (long)ak_diff_ms_time(&indexed, &local_checked);
    printf("[SD] index=%ld ms (media=%ld records=%ld) mount=%ld local_check=%ld ms statfs=%ld ms both_mounted=%d\n",
           index_ms, index_ms - records_ms, records_ms,
           (long)ak_diff_ms_time(&mounted, &start),
           (long)ak_diff_ms_time(&local_checked, &mounted),
           (long)ak_diff_ms_time(&after_space, &before_space), both_mounted);
    return true;
}

static bool sd_format_request_process(int flag)
{
    if (flag == 3) sdcard_status_change_push(2, 1);
    ak_thread_mutex_lock(&file_list_mutex);
    mount_mmcblk();
    if (record_local_ready())
        sdcard_upgrade_package_copy(MNT_UPGRADE_PACKAGR_PATH, TMP_UPGRADE_PACKAGR_PATH, false);
    bool partitioned = _sd_card_repartition_main();
    if (access(MMCBLKP1_NAME, F_OK) == 0)
    {
        if (_mount_mmcblk(0))
            sdcard_upgrade_package_copy(TMP_UPGRADE_PACKAGR_PATH, MNT0_UPGRADE_PACKAGR_PATH, false);
        extern bool _umount_mnt(void);
        _umount_mnt();
        ak_sleep_ms(100);
    }
    bool formatted = partitioned || sd_format_process();
    /* All flags, including the Tuya-only fallback, reopen the local index only
     * after a confirmed mount. No flag-2 early return can bypass this step. */
    __atomic_store_n(&sd_card_inserted, SD_SCANNING, __ATOMIC_RELEASE);
    bool mounted = sd_mount_and_load(false);
    if (mounted)
        sdcard_upgrade_package_copy(TMP_UPGRADE_PACKAGR_PATH, MNT_UPGRADE_PACKAGR_PATH, true);
    if (mounted) system("sync"); /* Retain the format completion barrier. */
    __atomic_store_n(&sd_card_inserted, mounted ? SD_READY : SD_INVALID, __ATOMIC_RELEASE);
    ak_thread_mutex_unlock(&file_list_mutex);
    __atomic_store_n(&format_sd_flag, 0, __ATOMIC_RELEASE);
    if (flag == 3) sdcard_status_change_push(2, formatted && mounted ? 2 : 3);
    return formatted && mounted;
}

static void *file_list_task(void *arg)
{
    (void)arg;
    /* Linux nice is per thread. Leave the UI, video and audio at their
     * existing priorities when a card needs a full FAT or directory scan. */
    errno = 0;
    if (nice(5) == -1 && errno)
        printf("[SD] worker nice failed errno=%d\n", errno);
    bool sdcard_format_error = false;
    struct ak_timeval curr_t, prev_t;
    ak_get_ostime(&prev_t);
    while (1)
    {
        ak_get_ostime(&curr_t);
        char cur_insert = access(MMCBLK_NAME, F_OK) == 0;
        if (sdcard_format_error && cur_insert && ak_diff_ms_time(&curr_t, &prev_t) > 2000 && !format_sd_card_status())
        {
            prev_t = curr_t;
            sdcard_status_change_push(2, 3);
        }
        if (cur_insert != is_sdcard_insert())
        {
            ak_thread_mutex_lock(&file_list_mutex);
            __atomic_store_n(&sd_card_inserted, cur_insert ? SD_SCANNING : SD_ABSENT, __ATOMIC_RELEASE);
            if (cur_insert)
            {
                extern bool _sdcard_info_check_valid(void);
                struct ak_timeval begin, probed, done;
                ak_get_ostime(&begin);
                sdcard_format_error = !_sdcard_info_check_valid();
                ak_get_ostime(&probed);
                if (!sdcard_format_error) sdcard_format_error = !sd_mount_and_load(true);
                ak_get_ostime(&done);
                /* Never publish an index for a card removed during a slow read. */
                cur_insert = access(MMCBLK_NAME, F_OK) == 0;
                if (sdcard_format_error && cur_insert) media_record_prepare_unmount();
                if (cur_insert && !sdcard_format_error)
                {
                    uint32_t ms = (uint32_t)begin.sec * 1000U + begin.usec / 1000U;
                    __atomic_store_n(&sd_insert_started, ms ? ms : 1U, __ATOMIC_RELEASE);
                }
                __atomic_store_n(&sd_card_inserted, !cur_insert ? SD_ABSENT :
                                 sdcard_format_error ? SD_INVALID : SD_READY, __ATOMIC_RELEASE);
                printf("[SD] probe=%ld ms mount_and_scan=%ld ms ready=%d\n",
                       (long)ak_diff_ms_time(&probed, &begin), (long)ak_diff_ms_time(&done, &probed),
                       cur_insert && !sdcard_format_error);
            }
            if (!cur_insert)
            {
                extern bool _umount_mnt(void);
                _umount_mnt();
                sdcard_format_error = false;
            }
            ak_thread_mutex_unlock(&file_list_mutex);
            if (sdcard_format_error) sdcard_status_change_push(2, 3);
            else if (cur_insert) sdcard_status_change_push(1, 1);
            else sdcard_status_change_push(0, 0);
        }
        int flag = __atomic_load_n(&format_sd_flag, __ATOMIC_ACQUIRE);
        if (flag) sdcard_format_error = !sd_format_request_process(flag);
        if (copy_to_sd_flag)
        {
            copy_to_sd_process();
            scan_media_file(FILE_TYPE_FLASH_PHOTO);
            copy_to_sd_flag = false;
        }
        if (__atomic_load_n(&delete_file_flag, __ATOMIC_ACQUIRE)) delete_file_process();
        if (__atomic_load_n(&SD_card_space_flag, __ATOMIC_ACQUIRE))
        {
            SD_card_space_clear();
            __atomic_store_n(&SD_card_space_flag, false, __ATOMIC_RELEASE);
        }
        ak_sleep_ms(50);
    }
    ak_thread_exit();
    return NULL;
}

#ifdef _DETECT_SPACE_
static void *sdcard_space_det_task(void *arg)
{
    struct ak_timeval tv1, tv2;
    ak_get_ostime(&tv1);
    while (1)
    {
        ak_get_ostime(&tv2);
        if ((tv2.sec - tv1.sec) > 120)
        {
            tv1 = tv2;
            call_dir_size = SD_card_file_size(FILE_TYPE_SD_CALL);
            msg_dir_size = SD_card_file_size(FILE_TYPE_SD_MSG);
            motion_dir_size = SD_card_file_size(FILE_TYPE_SD_MOTION);
        }

        ak_sleep_ms(10);
    }
    ak_thread_exit();
    return NULL;
}
#endif

void start_format_sd_card(int type)
{
    if (type < 1 || type > 3 || sdcard_is_scanning()) return;
    pthread_mutex_lock(&record_business_mutex);
    /* Ignore a busy request, including the worker's remount/clear window.
     * Publish only after closing, so a delayed requester cannot close again
     * after the worker has consumed and completed its request. */
    if (!sdcard_is_scanning() && is_sdcard_insert() &&
        !__atomic_load_n(&format_sd_flag, __ATOMIC_ACQUIRE))
    {
        record_close_locked();
        __atomic_store_n(&format_sd_flag, type, __ATOMIC_RELEASE);
    }
    pthread_mutex_unlock(&record_business_mutex);
}
bool format_sd_card_status(void)
{
    return __atomic_load_n(&format_sd_flag, __ATOMIC_ACQUIRE) != 0;
}
void start_copy_flash_photo_to_sd(void)
{
    copy_to_sd_flag = true;
}
bool copy_flash_photo_to_sd_status(void)
{
    return copy_to_sd_flag;
}
void start_delete_media(enum delete_flag item)
{
    if (item <= 0) return;
    if (!delete_media_status()) __atomic_store_n(&delete_file_result, 0, __ATOMIC_RELEASE);
    __atomic_fetch_or(&delete_file_flag, item, __ATOMIC_ACQ_REL);
}
int delete_media_status(void)
{
    /* The task publishes active before taking pending. Read in reverse order
     * so the handoff cannot briefly appear idle to the waiting UI. */
    int pending = __atomic_load_n(&delete_file_flag, __ATOMIC_ACQUIRE);
    return pending | __atomic_load_n(&delete_file_active, __ATOMIC_ACQUIRE);
}

int delete_media_result(void)
{
    return __atomic_load_n(&delete_file_result, __ATOMIC_ACQUIRE);
}

void forced_scan_media_file(media_type type)
{
    if (sd_state() != SD_READY || format_sd_card_status())
        return;

    scan_media_file(type);
}

void media_file_list_init(void)
{
    // #ifdef SDCARD_PARTITION
    // _sd_card_repartition_main();
    // #endif
    // umount_mmcblk();
    bool _umount_mnt(void);
    _umount_mnt();
    // ak_sleep_ms(100);
    // mount_mmcblk();
    ak_thread_mutex_init(&file_list_mutex, NULL);
    p_flash_photo = (media_info *)ak_mem_alloc(MODULE_ID_APP, sizeof(media_info) * (1 + FLASH_PHOTO_MAX));
    scan_media_file(FILE_TYPE_FLASH_PHOTO);
    if (MIX_PHOTOS_AND_VIDEOS_FILE)
    {
        p_sd_mixed = (media_info *)ak_mem_alloc(MODULE_ID_APP, sizeof(media_info) * (1 + SD_MIXED_MAX));
    }
    else
    {
        p_sd_video = (media_info *)ak_mem_alloc(MODULE_ID_APP, sizeof(media_info) * (1 + SD_VIDEO_MAX));
        p_sd_photo = (media_info *)ak_mem_alloc(MODULE_ID_APP, sizeof(media_info) * (1 + SD_PHOTO_MAX));
    }
    if (BG_MIUSIC_FILE_ENABLE)
    {
        p_sd_music = (media_info *)ak_mem_alloc(MODULE_ID_APP, sizeof(media_info) * (1 + SD_MUSIC_MAX));
    }
    if (BG_PICTURE_FILE_ENABLE)
    {
        p_sd_picture = (media_info *)ak_mem_alloc(MODULE_ID_APP, sizeof(media_info) * (1 + SD_PICTURE_MAX));
    }
    ak_pthread_t task_id;
    ak_thread_create(&task_id, file_list_task, NULL, ANYKA_THREAD_NORMAL_STACK_SIZE, -1);
#ifdef _DETECT_SPACE_
    ak_pthread_t sdcard_space_task;
    ak_thread_create(&sdcard_space_task, sdcard_space_det_task, NULL, ANYKA_THREAD_NORMAL_STACK_SIZE, -1);
#endif
}

bool is_sdcard_insert(void)
{
    return sd_state() != SD_ABSENT;
}

bool create_one_media_file(media_type type, char ch, char mode, record_file_type file_type, char *path)
{
    if (!path) return false;
    if (record_index_is_type(type))
    {
        media_record_snapshot created;
        int result = media_record_create(type, ch, mode, file_type, path, MEDIA_PATH_MAX, &created);
        return result == 0 || result == -EUCLEAN;
    }
    if (type != FILE_TYPE_FLASH_PHOTO && (sd_state() != SD_READY || format_sd_card_status()))
    {
        return false;
    }

    if (__atomic_load_n(&SD_card_space_flag, __ATOMIC_ACQUIRE))
    {
        return false;
    }
    // if(is_sdcard_insert() && sd_free_space_insufficient() == false)
    // {
    //     extern bool sdcard_status_change_push(char,char);
    //     sdcard_status_change_push(sd_card_inserted,0x01);
    //     return false;
    // }
    media_info *p_array = NULL;
    char *file_path = NULL;
    if ((type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO) && MIX_PHOTOS_AND_VIDEOS_FILE)
    {

        if (sd_mixed_total >= SD_MIXED_MAX)
        {
            int i = 0;
            int total = sd_mixed_total;
            for (i = 0; i < total; i++)
            {
                if (p_sd_mixed[i].is_lock == false)
                {
                    media_file_delete(type, i);
                    break;
                }
            }
            if (i == total) // 全部上锁，无法删除最旧一张
            {
                return false;
            }
        }
        file_path = SD_MIXED_PATH;
        p_array = &p_sd_mixed[sd_mixed_total];
        sd_mixed_total++;
        sd_mixed_new_total++;
    }
    else if ((type == FILE_TYPE_SD_VIDEO) && (!MIX_PHOTOS_AND_VIDEOS_FILE))
    {
        Debug_Lib("%s============================>>%d \n\r", __func__, __LINE__);
        if (sd_video_total >= SD_VIDEO_MAX)
        {
            int total = sd_video_total;
            int i = 0;
            for (i = 0; i < total; i++)
            {
                if (p_sd_video[i].is_lock == false)
                {
                    media_file_delete(type, i);
                    break;
                }
            }
            if (i == total)
            {
                return false;
                Debug_Lib("%s============================>>%d \n\r", __func__, __LINE__);
            }
        }
        file_path = SD_VIDEO_PATH;
        p_array = &p_sd_video[sd_video_total];
        sd_video_total++;
        sd_video_new_total++;
    }
    else if ((type == FILE_TYPE_SD_PHOTO) && (!MIX_PHOTOS_AND_VIDEOS_FILE))
    {

        Debug_Lib("%s============================>>%d \n\r", __func__, __LINE__);
        if (sd_photo_total >= SD_VIDEO_MAX)
        {
            int i = 0;
            int total = sd_photo_total;
            for (i = 0; i < total; i++)
            {
                if (p_sd_photo[i].is_lock == false)
                {
                    media_file_delete(type, i);
                    Debug_Lib("%s============================>>%d \n\r", __func__, __LINE__);
                    break;
                }
            }
            if (i == total)
            {
                Debug_Lib("%s============================>>%d \n\r", __func__, __LINE__);
                return false;
            }
        }
        file_path = SD_PHOTO_PATH;
        p_array = &p_sd_photo[sd_photo_total];
        sd_photo_total++;
        sd_photo_new_total++;
    }
    else if ((type == FILE_TYPE_SD_MUSIC) && BG_MIUSIC_FILE_ENABLE)
    {
        Debug_Lib("%s============================>>%d \n\r", __func__, __LINE__);
        file_path = SD_MUSIC_PATH;
        p_array = &p_sd_music[sd_music_total];
        sd_music_total++;
        sd_music_new_total++;
        if (sd_music_total > SD_MUSIC_MAX)
        {
            Debug_Lib("%s============================>>%d \n\r", __func__, __LINE__);
            media_file_delete(type, 0);
        }
    }
    else if ((type == FILE_TYPE_SD_PICTURE) && BG_PICTURE_FILE_ENABLE)
    {
        Debug_Lib("%s============================>>%d \n\r", __func__, __LINE__);
        file_path = SD_PICTURE_PATH;
        p_array = &p_sd_picture[sd_picture_total];
        sd_picture_total++;
        sd_picture_new_total++;
        if (sd_picture_total > SD_PICTURE_MAX)
        {
            Debug_Lib("%s============================>>%d \n\r", __func__, __LINE__);
            media_file_delete(type, 0);
        }
    }
    else if (type == FILE_TYPE_FLASH_PHOTO)
    {
        if (flash_photo_total >= FLASH_PHOTO_MAX)
        {
            int i = 0;
            int total = flash_photo_total;
            for (i = 0; i < total; i++)
            {
                if (p_flash_photo[i].is_lock == false)
                {
                    media_file_delete(type, i);
                    break;
                }
            }
            if (i == total)
            {
                return false;
            }
        }
        file_path = FLASH_PHOTO_PATH;
        p_array = &p_flash_photo[flash_photo_total];
        flash_photo_total++;
        flash_photo_new_total++;
    }
    else
    {
        Debug_Lib("No this type file.\n\r");
        return false;
    }

    memset(p_array, 0, sizeof(*p_array));
    p_array->ch = ch;
    p_array->is_new = 1;
    p_array->mode = mode;
    p_array->type = type;
    p_array->is_lock = 0;
    p_array->file_type = file_type;
    struct ak_date date;
    ak_get_localdate(&date);
    do
    {

        if (file_type == AUDIO_TYPE)
        {
            snprintf(p_array->file_name, sizeof(p_array->file_name), "%04d%02d%02d-%02d%02d%02d-%d%d%d%s", date.year, date.month + 1, date.day + 1,
                     date.hour, date.minute, date.second, ch, mode, file_type, MUSIC_DOT);
        }
        else if (file_type == VIDEO_TYPE)
        {
            snprintf(p_array->file_name, sizeof(p_array->file_name), "%04d%02d%02d-%02d%02d%02d-%d%d%d%s", date.year, date.month + 1, date.day + 1,
                     date.hour, date.minute, date.second, ch, mode, file_type, VIDEO_DOT);
        }
        else if (file_type == PHOTO_TYPE)
        {
            snprintf(p_array->file_name, sizeof(p_array->file_name), "%04d%02d%02d-%02d%02d%02d-%d%d%d%s", date.year, date.month + 1, date.day + 1,
                     date.hour, date.minute, date.second, ch, mode, file_type, PHOTO_DOT);
        }
        else if (file_type == TEXT_TYPE)
        {
            snprintf(p_array->file_name, sizeof(p_array->file_name), "%04d%02d%02d-%02d%02d%02d-%d%d%d", date.year, date.month + 1, date.day + 1,
                     date.hour, date.minute, date.second, ch, mode, file_type);
        }

        strcpy(path, file_path);
        strcat(path, p_array->file_name);
        date.second++;
        date.second %= 60;
        Debug_Lib("%s exist\n\r", path);
        ak_sleep_ms(5);
    } while (access(path, F_OK) == 0);


    if (type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_VIDEO || type == FILE_TYPE_SD_MIXED_PHOTO ||
        type == FILE_TYPE_SD_PHOTO || type == FILE_TYPE_SD_VIDEO || type == FILE_TYPE_FLASH_PHOTO)
        sd_file_sync(type);
    return true;
}

media_info *media_info_get(media_type type, int index)
{
    if (type != FILE_TYPE_FLASH_PHOTO && sd_state() != SD_READY) return NULL;
    if (index < 0 || record_index_is_type(type)) return NULL;
    if ((type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO) && MIX_PHOTOS_AND_VIDEOS_FILE)
    {
        if (index >= sd_mixed_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return NULL;
        }
        return &p_sd_mixed[index];
    }
    else if (type == FILE_TYPE_FLASH_PHOTO)
    {
        if (index >= flash_photo_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return NULL;
        }
        return &p_flash_photo[index];
    }
    else if ((type == FILE_TYPE_SD_PHOTO) && (!MIX_PHOTOS_AND_VIDEOS_FILE))
    {

        if (index >= sd_photo_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return NULL;
        }
        return &p_sd_photo[index];
    }
    else if ((type == FILE_TYPE_SD_VIDEO) && (!MIX_PHOTOS_AND_VIDEOS_FILE))
    {

        if (index >= sd_video_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return NULL;
        }
        return &p_sd_video[index];
    }
    else if ((type == FILE_TYPE_SD_MUSIC) && BG_MIUSIC_FILE_ENABLE)
    {

        if (index >= sd_music_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return NULL;
        }
        return &p_sd_music[index];
    }
    else if ((type == FILE_TYPE_SD_PICTURE) && BG_PICTURE_FILE_ENABLE)
    {

        if (index >= sd_picture_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return NULL;
        }
        return &p_sd_picture[index];
    }
    Debug_Lib("type error ! ,%d\n\r", type);
    return NULL;
}

int media_file_total_get(media_type type, char is_new)
{
    if (type != FILE_TYPE_FLASH_PHOTO && sd_state() != SD_READY) return 0;
    if (record_index_is_type(type))
    {
        int total = record_index_count(type, is_new);
        return total < 0 ? 0 : total;
    }

    if (type == FILE_TYPE_FLASH_PHOTO)
    {

        return is_new ? flash_photo_new_total : flash_photo_total;
    }
    else
    {

        if (type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO)
        {

            return is_new ? sd_mixed_new_total : sd_mixed_total;
        }
        else if (type == FILE_TYPE_SD_PHOTO)
        {

            return is_new ? sd_photo_new_total : sd_photo_total;
        }
        else if (type == FILE_TYPE_SD_VIDEO)
        {

            return is_new ? sd_video_new_total : sd_video_total;
        }
        else if (type == FILE_TYPE_SD_MUSIC)
        {

            return is_new ? sd_music_new_total : sd_music_total;
        }
        else if (type == FILE_TYPE_SD_PICTURE)
        {

            return is_new ? sd_picture_new_total : sd_picture_total;
        }
    }

    Debug_Lib("type error ! \n\r");
    return 0;
}
int media_file_lock_set(media_type type, int index, bool en)
{
    if (type != FILE_TYPE_FLASH_PHOTO && sdcard_is_scanning()) return -EAGAIN;
    media_info *info = NULL;
    if (type == FILE_TYPE_FLASH_PHOTO)
    {
        if (index >= flash_photo_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_flash_photo[index];
    }
    else if ((type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO) && MIX_PHOTOS_AND_VIDEOS_FILE)
    {
        if (index >= sd_mixed_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_sd_mixed[index];
    }
    else if ((type == FILE_TYPE_SD_PHOTO) && (!MIX_PHOTOS_AND_VIDEOS_FILE))
    {
        if (index >= sd_photo_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_sd_photo[index];
    }
    else if ((type == FILE_TYPE_SD_VIDEO) && (!MIX_PHOTOS_AND_VIDEOS_FILE))
    {
        if (index >= sd_video_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_sd_video[index];
    }
    else if ((type == FILE_TYPE_SD_MUSIC) && BG_MIUSIC_FILE_ENABLE)
    {
        if (index >= sd_music_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_sd_music[index];
    }
    else if ((type == FILE_TYPE_SD_PICTURE) && BG_MIUSIC_FILE_ENABLE)
    {
        if (index >= sd_picture_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_sd_picture[index];
    }
    else
    {
        Debug_Lib("get info error type \n\r");
        return -1;
    }

    if (info->is_lock == en)
    {
        return 0;
    }

    info->is_lock = en;

    if (type == FILE_TYPE_SD_PHOTO || type == FILE_TYPE_SD_VIDEO || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO || type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_FLASH_PHOTO)
    {
        sd_file_sync(type);
    }
    return 0;
}

int media_file_new_clear(media_type type, int index)
{
    if (type != FILE_TYPE_FLASH_PHOTO && sdcard_is_scanning()) return -EAGAIN;
    if (index < 0) return -EINVAL;
    if (record_index_is_type(type)) return record_legacy_mutate(type, index, false);

    media_info *info = NULL;
    // char *path = NULL;

    if (type == FILE_TYPE_FLASH_PHOTO)
    {

        if (index >= flash_photo_total)
        {
            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_flash_photo[index];
        //   path = FLASH_PHOTO_PATH;
        if ((info->is_new) && (flash_photo_new_total > 0))
        {

            flash_photo_new_total--;
        }
    }
    else if ((type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO) && MIX_PHOTOS_AND_VIDEOS_FILE)
    {

        if (index >= sd_mixed_total)
        {

            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_sd_mixed[index];
        //  path = SD_MIXED_PATH;
        if ((info->is_new) && (sd_mixed_new_total > 0))
        {
            sd_mixed_new_total--;
        }
    }
    else if ((type == FILE_TYPE_SD_PHOTO) && (!MIX_PHOTOS_AND_VIDEOS_FILE))
    {

        if (index >= sd_photo_total)
        {

            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_sd_photo[index];
        //  path = SD_PHOTO_PATH;
        if ((info->is_new) && (sd_photo_new_total > 0))
        {
            sd_photo_new_total--;
        }
    }
    else if ((type == FILE_TYPE_SD_VIDEO) && (!MIX_PHOTOS_AND_VIDEOS_FILE))
    {

        if (index >= sd_video_total)
        {

            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_sd_video[index];
        // path = SD_VIDEO_PATH;
        if ((info->is_new) && (sd_video_new_total > 0))
        {
            sd_video_new_total--;
        }
    }
    else if ((type == FILE_TYPE_SD_MUSIC) && BG_MIUSIC_FILE_ENABLE)
    {

        if (index >= sd_music_total)
        {

            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_sd_music[index];
        // path = SD_AUDIO_PATH;
        if ((info->is_new) && (sd_music_new_total > 0))
        {
            sd_music_new_total--;
        }
    }
    else if ((type == FILE_TYPE_SD_PICTURE) && BG_MIUSIC_FILE_ENABLE)
    {

        if (index >= sd_picture_total)
        {

            Debug_Lib("get info error %d\n\r", __LINE__);
            return -1;
        }
        info = &p_sd_picture[index];
        //  path = SD_GALLERY_PATH;
        if ((info->is_new) && (sd_picture_new_total > 0))
        {
            sd_picture_new_total--;
        }
    }
    else
    {
        Debug_Lib("get info error type \n\r");
        return -1;
    }

    if (info->is_new == 0)
    {

        return 0;
    }

    info->is_new = 0;
#if 0
    char file_path[MEDIA_PATH_MAX] = {0};
    strcat(file_path, path);
    strcat(file_path, info->file_name);

    struct stat st;
    chmod(file_path, S_IRUSR | S_IWUSR);
    stat(file_path, &st);
#endif
    if (type == FILE_TYPE_SD_PHOTO || type == FILE_TYPE_SD_VIDEO || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO || type == FILE_TYPE_FLASH_PHOTO ||
        type == FILE_TYPE_SD_CALL || type == FILE_TYPE_SD_MSG || type == FILE_TYPE_SD_MOTION || type == FILE_TYPE_SD_ALARM)
    {
        sd_file_sync(type);
    }
    return 0;
}

int media_file_delete(media_type type, int index)
{
    if (type != FILE_TYPE_FLASH_PHOTO && sdcard_is_scanning()) return -EAGAIN;
    if (index < 0) return -EINVAL;
    if (record_index_is_type(type)) return record_legacy_mutate(type, index, true);
    media_info *info = NULL, *p_array = NULL;
    char file_path[64];
    int *total_file = NULL, *new_total_file = NULL;

    if (type == FILE_TYPE_FLASH_PHOTO)
    {
        if (index >= flash_photo_total)
            return -1;

        p_array = p_flash_photo;
        info = &p_flash_photo[index];
        strcpy(file_path, FLASH_PHOTO_PATH);
        strcat(file_path, info->file_name);

        total_file = &flash_photo_total;
        new_total_file = &flash_photo_new_total;
    }
    else
    {

        if (is_sdcard_insert() == 0)
        {

            Debug_Lib("no insert sd ,delete fail \n\r");
            return -1;
        }
        if ((type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO) && (index < sd_mixed_total) && MIX_PHOTOS_AND_VIDEOS_FILE)
        {

            p_array = p_sd_mixed;
            info = &p_sd_mixed[index];
            strcpy(file_path, SD_MIXED_PATH);
            strcat(file_path, info->file_name);

            total_file = &sd_mixed_total;
            new_total_file = &sd_mixed_new_total;
        }
        else if ((type == FILE_TYPE_SD_PHOTO && index < sd_photo_total) && (!MIX_PHOTOS_AND_VIDEOS_FILE))
        {
            p_array = p_sd_photo;
            info = &p_sd_photo[index];
            strcpy(file_path, SD_PHOTO_PATH);
            strcat(file_path, info->file_name);

            total_file = &sd_photo_total;
            new_total_file = &sd_photo_new_total;
        }
        else if ((type == FILE_TYPE_SD_VIDEO && index < sd_video_total) && (!MIX_PHOTOS_AND_VIDEOS_FILE))
        {

            p_array = p_sd_video;
            info = &p_sd_video[index];
            strcpy(file_path, SD_VIDEO_PATH);
            strcat(file_path, info->file_name);

            total_file = &sd_video_total;
            new_total_file = &sd_video_new_total;
        }
        else if ((type == FILE_TYPE_SD_MUSIC && index < sd_music_total) && BG_MIUSIC_FILE_ENABLE)
        {

            p_array = p_sd_music;
            info = &p_sd_music[index];
            strcpy(file_path, SD_MUSIC_PATH);
            strcat(file_path, info->file_name);

            total_file = &sd_music_total;
            new_total_file = &sd_music_new_total;
        }
        else if ((type == FILE_TYPE_SD_PICTURE && index < sd_picture_total) && BG_PICTURE_FILE_ENABLE)
        {

            p_array = p_sd_picture;
            info = &p_sd_picture[index];
            strcpy(file_path, SD_PICTURE_PATH);
            strcat(file_path, info->file_name);

            total_file = &sd_picture_total;
            new_total_file = &sd_picture_new_total;
        }
        else
        {
            Debug_Lib("delete media file error.%d\n\r", type);
            return -1;
        }
    }

    if ((*total_file) <= 0)
    {

        Debug_Lib("delete fail file total %d \n\r", *total_file);
        return -1;
    }
    if ((info->is_new) && ((*new_total_file) > 0))
    {

        (*new_total_file)--;
    }

    remove(file_path);
    Debug_Lib("del %d.%s \n\r", index, file_path);

    if (index < ((*total_file) - 1))
    {

        memmove(&p_array[index], &p_array[index + 1], (((*total_file) - 1) - index) * sizeof(media_info));
    }
    (*total_file)--;

    if (type == FILE_TYPE_SD_PHOTO || type == FILE_TYPE_SD_VIDEO || type == FILE_TYPE_SD_MIXED || type == FILE_TYPE_SD_MIXED_PHOTO || type == FILE_TYPE_SD_MIXED_VIDEO || type == FILE_TYPE_SD_CALL || type == FILE_TYPE_SD_MSG || type == FILE_TYPE_SD_MOTION || type == FILE_TYPE_SD_ALARM || type == FILE_TYPE_FLASH_PHOTO)
    {
        sd_file_sync(type);
    }
    return 0;
}

int record_null_error_file_remove(const char *file, bool is_null)
{
    if (is_sdcard_insert() == 0)
    {
        Debug_Lib("no insert sd\n\r");
        return -1;
    }

    char bad_file[MEDIA_PATH_MAX] = {0};
    if ((_video_bad_path_check(file, bad_file)))
    {

        remove(bad_file);
        int index = sd_video_total - 1;
        media_file_delete(p_sd_video[index].type, index);
        return 1;
    }
    else if (is_null)
    {
        int index = sd_video_total - 1;
        media_file_delete(p_sd_video[index].type, index);
        return 1;
    }
    return 0;
}

int snap_null_error_file_remove(const char *file, bool is_null)
{
    char bad_file[MEDIA_PATH_MAX] = {0};
    if (_photo_bad_path_check(file, bad_file))
    {

        if (strncmp(file, SD_BASE_PATH, strlen(SD_BASE_PATH)) == 0)
        {
            int index = sd_photo_total - 1;
            media_file_delete(p_sd_photo[index].type, index);

            remove(bad_file);
            return 1;
        }
        else
        {

            int index = flash_photo_total - 1;
            media_file_delete(p_flash_photo[index].type, index);

            remove(bad_file);
            return 1;
        }
    }
    else if (is_null)
    {
        Debug_Lib("+++++%s \n\r", file);
        if (is_sdcard_insert() == 0)
        {
            int index = flash_photo_total - 1;
            media_file_delete(p_flash_photo[index].type, index);
            return 1;
        }
        else if (strncmp(file, SD_BASE_PATH, strlen(SD_BASE_PATH)) == 0)
        {
            int index = sd_photo_total - 1;
            media_file_delete(p_sd_photo[index].type, index);
            return 1;
        }
    }
    return 0;
}

int playback_bad_file_check(const char *file, int index)
{
    char bad_file[MEDIA_PATH_MAX] = {0};
    if ((_video_bad_path_check(file, bad_file)))
    {

        remove(bad_file);
        media_file_delete(p_sd_video[index].type, index);

        return 1;
    }
    else if (_photo_bad_path_check(file, bad_file))
    {

        if (strncmp(file, SD_BASE_PATH, strlen(SD_BASE_PATH)) == 0)
        {

            remove(bad_file);
            media_file_delete(p_sd_photo[index].type, index);
            return 1;
        }
        else
        {

            remove(bad_file);
            media_file_delete(p_flash_photo[index].type, index);
            return 1;
        }
    }
    return 0;
}

bool Media_bad_path_check(const char *file, int index)
{
    if (is_sdcard_insert() == 0)
    {
        Debug_Lib("no insert sd\n\r");
        return false;
    }
    int del = -1;
    char bad_file[MEDIA_PATH_MAX] = {0};
    if (MIX_PHOTOS_AND_VIDEOS_FILE)
    {
        if ((_video_bad_path_check(file, bad_file)))
        {
            remove(bad_file);
            del = media_file_delete(p_sd_mixed[index].type, index);
        }
        else if (_photo_bad_path_check(file, bad_file))
        {
            if (strncmp(file, SD_BASE_PATH, strlen(SD_BASE_PATH)) == 0)
            {
                del = media_file_delete(p_sd_mixed[index].type, index);
            }
            else
            {
                del = media_file_delete(p_flash_photo[index].type, index);
            }
        }
    }
    else
    {

        if ((_video_bad_path_check(file, bad_file)))
        {
            remove(bad_file);
            del = media_file_delete(p_sd_video[index].type, index);
        }
        else if (_photo_bad_path_check(file, bad_file))
        {
            if (strncmp(file, SD_BASE_PATH, strlen(SD_BASE_PATH)) == 0)
            {
                del = media_file_delete(p_sd_photo[index].type, index);
            }
            else
            {
                del = media_file_delete(p_flash_photo[index].type, index);
            }
        }
    }
    return (del == -1) ? false : true;
}

static int record_bad_remove(const media_info *info, int index, void *context)
{
    (void)index;
    const char *temporary = context;
    if (temporary && *temporary)
    {
        int result = record_unlink_path(temporary);
        if (result) return result;
    }
    return record_unlink_media(info);
}

static int record_bad_path_check(const char *file, media_type type)
{
    if (!file || strnlen(file, MEDIA_PATH_MAX) == MEDIA_PATH_MAX) return -EINVAL;
    if (sdcard_is_scanning()) return -EAGAIN;
    pthread_mutex_lock(&record_business_mutex);
    int result = record_available_locked();
    int total = result ? result : record_index_count(type, 0);
    if (!result && total < 0) result = total;
    media_record_snapshot selected;
    int matches = 0;
    for (int index = 0; !result && index < total; ++index)
    {
        media_record_snapshot candidate;
        result = record_index_read(type, index, &candidate);
        if (result) break;
        char path[MEDIA_PATH_MAX];
        int length = snprintf(path, sizeof(path), "%s%s", record_directory(type), candidate.info.file_name);
        if (length < 0 || length >= (int)sizeof(path)) { result = -ENAMETOOLONG; break; }
        if (!strcmp(file, path))
        {
            selected = candidate;
            ++matches;
        }
    }
    if (!result && matches > 1) result = -ESTALE;
    if (!result && matches == 1 && selected.info.file_type != TEXT_TYPE)
    {
        char temporary[MEDIA_PATH_MAX] = {0};
        bool bad = false;
        if (selected.info.file_type == VIDEO_TYPE)
        {
            int length = snprintf(temporary, sizeof(temporary), "%stemp", file);
            if (length < 0 || length >= (int)sizeof(temporary)) result = -ENAMETOOLONG;
            else if (access(temporary, F_OK) == 0) bad = true;
            else if (errno == ENOENT) temporary[0] = '\0';
            else result = record_filesystem_error();
        }
        if (!result && access(file, F_OK) != 0)
        {
            if (errno == ENOENT) bad = true;
            else result = record_filesystem_error();
        }
        if (!result && bad) result = record_index_remove(&selected, record_bad_remove, temporary);
    }
    pthread_mutex_unlock(&record_business_mutex);
    return result;
}

int media_bad_path_check(const char *file, char mode)
{
    if (record_index_is_type((media_type)mode)) return record_bad_path_check(file, (media_type)mode);
    Debug_Lib("%s =====================>>%d\n\r", __func__, mode);
    if (is_sdcard_insert() == 0)
    {
        Debug_Lib("no insert sd\n\r");
        return -1;
    }

    char bad_file[MEDIA_PATH_MAX] = {0};
    if (MIX_PHOTOS_AND_VIDEOS_FILE)
    {
        if ((_video_bad_path_check(file, bad_file)))
        {
            remove(bad_file);
            int index = sd_mixed_total - 1;
            media_file_delete(p_sd_mixed[index].type, index);
        }
        else if (_photo_bad_path_check(file, bad_file))
        {
            if (strncmp(file, SD_BASE_PATH, strlen(SD_BASE_PATH)) == 0)
            {
                int index = sd_mixed_total - 1;
                media_file_delete(p_sd_mixed[index].type, index);
            }
            else
            {
                int index = flash_photo_total - 1;
                media_file_delete(p_flash_photo[index].type, index);
            }
        }
    }
    else
    {

        {
            if ((_video_bad_path_check(file, bad_file)))
            {
                remove(bad_file);
                int index = sd_video_total - 1;
                media_file_delete(p_sd_video[index].type, index);
            }
            else if (_photo_bad_path_check(file, bad_file))
            {
                if (strncmp(file, SD_BASE_PATH, strlen(SD_BASE_PATH)) == 0)
                {
                    int index = sd_photo_total - 1;
                    media_file_delete(p_sd_photo[index].type, index);
                }
                else
                {
                    int index = flash_photo_total - 1;
                    media_file_delete(p_flash_photo[index].type, index);
                }
            }
        }

    }

    return 0;
}

/***********************************************
** 作者: leo.liu
** 日期: 2022-11-5 17:11:35
** 说明: 查看sd卡信息
***********************************************/
bool tuya_sd_memory_query(unsigned int *p_total, unsigned int *p_user, unsigned int *p_free)
{
    struct statfs fs;
    *p_total = *p_user = *p_free = 0;
    if (!tuya_sd_storage_ready() || statfs(TUYA_SD_PATH, &fs) != 0 ||
        fs.f_type != MSDOS_SUPER_MAGIC) return false;
    unsigned long long total_size_kb = (unsigned long long)fs.f_blocks * fs.f_bsize / 1024;
    unsigned long long free_size_kb = (unsigned long long)fs.f_bfree * fs.f_bsize / 1024;
    unsigned long long used_size_kb = total_size_kb - free_size_kb;
    // Debug_Lib("%s total_size_kb:%llu  free_size_kb:%llu user_size_kb:%llu \n",__func__,total_size_kb,free_size_kb,used_size_kb);
    *p_user = (unsigned int)(used_size_kb /* /1024 */);
    *p_total = (unsigned int)(total_size_kb /* /1024 */);
    *p_free = (unsigned int)(free_size_kb /* /1024 */);
    return true;
}

static void copy_file(const char *source, const char *destination)
{
    FILE *src, *dest;
    src = fopen(source, "rb");
    if (src == NULL)
    {
        Debug_Lib("无法打开源文件 %s\n", source);
        return;
    }
    dest = fopen(destination, "wb");
    if (dest == NULL)
    {
        Debug_Lib("无法创建目标文件 %s\n", destination);
        fclose(src);
        return;
    }
    char buffer[4096];
    size_t bytes_read;
    while ((bytes_read = fread(buffer, 1, sizeof(buffer), src)) > 0)
    {
        fwrite(buffer, 1, bytes_read, dest);
    }
    Debug_Lib("成功复制文件 %s 至 %s\n", source, destination);
    fclose(src);
    fclose(dest);
}

static bool sd_upgrade_package_name(const char *name)
{
    if (strncmp(name, ANYKAOS_PACKAGE_PREFIX, sizeof(ANYKAOS_PACKAGE_PREFIX) - 1) == 0)
        return true;

    const size_t prefix_len = sizeof(APP_PACKAGE_PREFIX) - 1;
    if (strncmp(name, APP_PACKAGE_PREFIX, prefix_len) != 0)
        return false;

    const char *timestamp = name + prefix_len;
    return strlen(timestamp) == 12 && strspn(timestamp, "0123456789") == 12;
}

static void sdcard_upgrade_package_copy(char *src_dir, char *dst_dir, bool rm_backup)
{
    extern unsigned long long os_get_ms(void);
    unsigned long long x = os_get_ms();

    char src_path[128] = {0};
    char dst_path[128] = {0};
    sprintf(src_path, "%s%s", src_dir, UPGRADE_OLD_PACKAGR_PATH);
    sprintf(dst_path, "%s%s", dst_dir, UPGRADE_OLD_PACKAGR_PATH);
    if (access(src_path, F_OK) == 0)
    {
        Debug_Lib("%s exist!!!\n", src_path);
        if (access(dst_path, F_OK) != 0)
        {
            Debug_Lib("%s no exist!!!  backup", dst_path);
            copy_file(src_path, dst_path);

            if (rm_backup)
                remove(src_path);
        }
        else
        {
            Debug_Lib("%s exist!!! no backup\n", dst_path);
        }
    }

    DIR *src;
    DIR *dst;
    struct dirent *entry;
    char source[256], destination[256];
    src = opendir(src_dir);
    if (src == NULL)
    {
        Debug_Lib("无法打开目录 %s\n", src_dir);
        return;
    }
    dst = opendir(dst_dir);
    if (dst == NULL)
    {
        Debug_Lib("无法打开目录 %s\n", dst_dir);
        closedir(src);
        return;
    }

    while ((entry = readdir(src)) != NULL)
    {
        if (sd_upgrade_package_name(entry->d_name))
        {
            Debug_Lib("backup %s%s", src_dir, entry->d_name);
            snprintf(source, sizeof(source), "%s%s", src_dir, entry->d_name);
            snprintf(destination, sizeof(destination), "%s%s", dst_dir, entry->d_name);
            copy_file(source, destination);

            if (rm_backup)
                remove(source);

            system("sync");
            goto exit;
        }
    }

    Debug_Lib("no upgrade package in %s", src_dir);

exit:
    closedir(dst);
    closedir(src);
    Debug_Lib("%llu elapsed\n", os_get_ms() - x);
}
