#ifndef _GNU_SOURCE
#define _GNU_SOURCE
#endif
#include "record_index.h"

#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stddef.h>
#include <stdio.h>
#include <string.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <unistd.h>

_Static_assert(sizeof(media_info) == 40, "legacy recording index record size");
_Static_assert(offsetof(media_info, type) == 28, "legacy recording category offset");
_Static_assert(offsetof(media_info, is_lock) == 32, "legacy recording lock offset");
_Static_assert(offsetof(media_info, file_type) == 36, "legacy recording format offset");

typedef struct {
    int first;
    int count;
    media_info records[RECORD_INDEX_PAGE_ENTRIES];
} record_page;

typedef struct {
    pthread_mutex_t lock;
    media_type type;
    record_index_state state;
    int error;
    int directory_fd;
    int fd;
    int total;
    int new_total;
    int victim;
    uint64_t epoch;
    uint64_t revision;
    record_page pages[RECORD_INDEX_PAGES_PER_TYPE];
} record_store;

#define STORE_INITIALIZER(category) \
    { .lock = PTHREAD_MUTEX_INITIALIZER, .type = category, .directory_fd = -1, .fd = -1 }
static record_store stores[] = {
    STORE_INITIALIZER(FILE_TYPE_SD_CALL),
    STORE_INITIALIZER(FILE_TYPE_SD_MSG),
    STORE_INITIALIZER(FILE_TYPE_SD_MOTION),
    STORE_INITIALIZER(FILE_TYPE_SD_ALARM)
};

/* Lock order is writer_lock, then a single category lock. Readers take only
 * their category lock. All scratch belongs to the writer; there are no heap
 * allocations, background threads or pointers returned into these buffers.
 */
static pthread_mutex_t writer_lock = PTHREAD_MUTEX_INITIALIZER;
static media_info stream_buffer[RECORD_INDEX_STREAM_ENTRIES];
static unsigned char removal_mask[(SD_RECORD_MAX + 7) / 8];
static uint64_t temporary_serial;

_Static_assert(sizeof(stores) + sizeof(writer_lock) + sizeof(stream_buffer) +
               sizeof(removal_mask) + sizeof(temporary_serial) < 128U * 1024U,
               "recording index static memory budget");

typedef struct {
    int write_fd;
    int read_fd;
    int owns_name;
    char name[64];
} replacement;

static record_store *store_get(media_type type)
{
    switch (type) {
    case FILE_TYPE_SD_CALL: return &stores[0];
    case FILE_TYPE_SD_MSG: return &stores[1];
    case FILE_TYPE_SD_MOTION: return &stores[2];
    case FILE_TYPE_SD_ALARM: return &stores[3];
    default: return NULL;
    }
}

int record_index_is_type(media_type type)
{
    return store_get(type) != NULL;
}

/* Reserve -EUCLEAN for the explicit post-rename outcome of this API. */
static int io_error(void)
{
    return errno == EUCLEAN ? -EIO : -errno;
}

static int capability_error(int error)
{
    return error == -EROFS || error == -EACCES || error == -EPERM;
}

static int close_fd(int *fd)
{
    if (*fd < 0) return 0;
    int closing = *fd;
    *fd = -1;
    /* Linux releases the descriptor even on EINTR. Retrying close can close
     * an unrelated descriptor subsequently opened by another thread.
     */
    return close(closing) == 0 ? 0 : io_error();
}

static int stat_fd(int fd, struct stat *st)
{
    int result;
    do { result = fstat(fd, st); } while (result < 0 && errno == EINTR);
    return result == 0 ? 0 : io_error();
}

static int stat_name(int directory, const char *name, struct stat *st)
{
    int result;
    do { result = fstatat(directory, name, st, AT_SYMLINK_NOFOLLOW); }
    while (result < 0 && errno == EINTR);
    return result == 0 ? 0 : io_error();
}

static int access_name(int directory, const char *name, int mode)
{
    int result;
    do { result = faccessat(directory, name, mode, 0); }
    while (result < 0 && errno == EINTR);
    return result == 0 ? 0 : io_error();
}

static int sync_fd(int fd)
{
    int result;
    do { result = fsync(fd); } while (result < 0 && errno == EINTR);
    return result == 0 ? 0 : io_error();
}

static int read_complete(int fd, void *buffer, size_t size, off_t offset)
{
    unsigned char *bytes = buffer;
    size_t done = 0;
    while (done < size) {
        ssize_t result = pread(fd, bytes + done, size - done, offset + (off_t)done);
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) return io_error();
        if (!result || (size_t)result > size - done) return -EIO;
        done += (size_t)result;
    }
    return 0;
}

static int write_complete(int fd, const void *buffer, size_t size)
{
    const unsigned char *bytes = buffer;
    size_t done = 0;
    while (done < size) {
        ssize_t result = write(fd, bytes + done, size - done);
        if (result < 0 && errno == EINTR) continue;
        if (result < 0) return io_error();
        if (!result || (size_t)result > size - done) return -EIO;
        done += (size_t)result;
    }
    return 0;
}

static int valid_record(const media_info *info, media_type type)
{
    const unsigned char *name = (const unsigned char *)info->file_name;
    if (!name[0] || info->type != type || (unsigned)info->file_type > TEXT_TYPE) return 0;

    /* Scan each legacy name once. Padding after the first NUL is opaque. */
    if (name[0] == '.' && (!name[1] || (name[1] == '.' && !name[2]) ||
                           !memcmp(name, ".config", 7))) return 0;
    for (size_t n = 0; n < sizeof(info->file_name); ++n) {
        unsigned char c = name[n];
        if (c == 0) return 1;
        if (c == '/' || c == '\\' || c < 32 || c == 127) return 0;
    }
    return 0;
}

static void pages_clear(record_store *store)
{
    memset(store->pages, 0, sizeof(store->pages));
    for (int n = 0; n < RECORD_INDEX_PAGES_PER_TYPE; ++n) store->pages[n].first = -1;
    store->victim = 0;
}

static int fault_store(record_store *store, int error)
{
    store->state = RECORD_INDEX_FAULT;
    store->error = error;
    pages_clear(store);
    return error;
}

static int readable(record_store *store)
{
    if (store->state == RECORD_INDEX_CLOSED) return -ENODEV;
    if (store->state == RECORD_INDEX_FAULT) return store->error;
    return 0;
}

static int writable(record_store *store)
{
    int result = readable(store);
    if (result) return result;
    if (store->state == RECORD_INDEX_READ_ONLY) return store->error;
    if (store->state == RECORD_INDEX_DURABILITY_UNCONFIRMED) return -EROFS;
    return 0;
}

static int write_error(record_store *store, int error)
{
    if ((store->state == RECORD_INDEX_READY || store->state == RECORD_INDEX_READ_ONLY) &&
        capability_error(error)) {
        store->state = RECORD_INDEX_READ_ONLY;
        store->error = error;
    }
    return error;
}

static int filesystem_writable(record_store *store)
{
    struct statvfs fs;
    int result;
    do { result = fstatvfs(store->directory_fd, &fs); }
    while (result < 0 && errno == EINTR);
    if (result < 0) return io_error();
    if (fs.f_flag & ST_RDONLY) return -EROFS;
    result = access_name(store->directory_fd, ".", W_OK | X_OK);
    if (!result && store->fd >= 0) result = access_name(store->directory_fd, ".config", W_OK);
    return result;
}

static int source_check(record_store *store, int check_name)
{
    struct stat descriptor, name;
    if (store->fd < 0) {
        if (!check_name) return store->total ? fault_store(store, -EIO) : 0;
        int result = stat_name(store->directory_fd, ".config", &name);
        if (result == -ENOENT) return 0;
        return fault_store(store, result ? result : -ESTALE);
    }
    int result = stat_fd(store->fd, &descriptor);
    if (result) return fault_store(store, result);
    if (!S_ISREG(descriptor.st_mode) || descriptor.st_size != (off_t)store->total * (off_t)sizeof(media_info))
        return fault_store(store, -EBADMSG);
    if (check_name) {
        result = stat_name(store->directory_fd, ".config", &name);
        if (result) return fault_store(store, result);
        if (!S_ISREG(name.st_mode) || name.st_dev != descriptor.st_dev ||
            name.st_ino != descriptor.st_ino || name.st_size != descriptor.st_size)
            return fault_store(store, -ESTALE);
    }
    return 0;
}

static int read_block(const record_store *store, int first, int count, media_info *out, int *unread)
{
    int result = read_complete(store->fd, out, (size_t)count * sizeof(*out),
                               (off_t)first * sizeof(*out));
    if (result) return result;
    for (int n = 0; n < count; ++n) {
        if (!valid_record(&out[n], store->type)) return -EBADMSG;
        if (unread) *unread += out[n].is_new != 0;
    }
    return 0;
}

static int read_records(record_store *store, int first, int count, media_info *out, int *unread)
{
    int result = read_block(store, first, count, out, unread);
    return result ? fault_store(store, result) : 0;
}

static void snapshot_copy(record_store *store, int index, const media_info *info,
                           media_record_snapshot *out)
{
    memcpy(&out->info, info, sizeof(*info));
    out->epoch = store->epoch;
    out->revision = store->revision;
    out->index = index;
}

static int read_locked(record_store *store, int index, media_record_snapshot *out)
{
    int result = readable(store);
    if (result) return result;
    if (index < 0 || index >= store->total) return -ERANGE;
    int first = (index / RECORD_INDEX_PAGE_ENTRIES) * RECORD_INDEX_PAGE_ENTRIES;
    int slot;
    for (slot = 0; slot < RECORD_INDEX_PAGES_PER_TYPE; ++slot)
        if (store->pages[slot].first == first && store->pages[slot].count > 0) break;
    if (slot == RECORD_INDEX_PAGES_PER_TYPE) {
        result = source_check(store, 0);
        if (result) return result;
        slot = store->victim;
        record_page *page = &store->pages[slot];
        page->first = -1;
        page->count = 0;
        int count = store->total - first;
        if (count > RECORD_INDEX_PAGE_ENTRIES) count = RECORD_INDEX_PAGE_ENTRIES;
        result = read_records(store, first, count, page->records, NULL);
        if (result) return result;
        page->first = first;
        page->count = count;
    }
    store->victim = (slot + 1) % RECORD_INDEX_PAGES_PER_TYPE;
    snapshot_copy(store, index, &store->pages[slot].records[index - first], out);
    return 0;
}

static int same_record(const media_info *a, const media_info *b)
{
    return !strncmp(a->file_name, b->file_name, FILE_NAME_MAX) &&
           a->mode == b->mode && a->ch == b->ch && a->is_new == b->is_new &&
           a->type == b->type && a->is_lock == b->is_lock && a->file_type == b->file_type;
}

static int validate_locked(record_store *store, const media_record_snapshot *selected,
                            media_record_snapshot *out)
{
    if (selected->epoch != store->epoch || selected->revision != store->revision) return -ESTALE;
    int result = read_locked(store, selected->index, out);
    if (result) return result;
    return same_record(&selected->info, &out->info) ? 0 : -ESTALE;
}

static int close_locked(record_store *store)
{
    int result = close_fd(&store->fd);
    int directory_result = close_fd(&store->directory_fd);
    if (!result) result = directory_result;
    pages_clear(store);
    store->state = RECORD_INDEX_CLOSED;
    store->error = 0;
    store->total = 0;
    store->new_total = 0;
    store->revision = 0;
    if (++store->epoch == 0) ++store->epoch;
    return result;
}

/* The 128 MiB loader walks .config once in file order and counts unread
 * records while loading. Keep just the last pages on 64 MiB, taking them
 * from that same pass even when the last page starts in the next block. */
static int scan_legacy_index(record_store *store)
{
    _Static_assert(RECORD_INDEX_STREAM_ENTRIES % RECORD_INDEX_PAGE_ENTRIES == 0,
                   "scan blocks must contain whole cache pages");
    const int pages = (store->total + RECORD_INDEX_PAGE_ENTRIES - 1) / RECORD_INDEX_PAGE_ENTRIES;
    const int skip = pages > RECORD_INDEX_PAGES_PER_TYPE ? pages - RECORD_INDEX_PAGES_PER_TYPE : 0;
    int unread = 0;
    for (int first = 0; first < store->total; first += RECORD_INDEX_STREAM_ENTRIES) {
        int count = store->total - first;
        if (count > RECORD_INDEX_STREAM_ENTRIES) count = RECORD_INDEX_STREAM_ENTRIES;
        int result = read_records(store, first, count, stream_buffer, &unread);
        if (result) return result;
        for (int p = skip; p < pages; ++p) {
            int start = p * RECORD_INDEX_PAGE_ENTRIES;
            if (start < first || start >= first + count) continue;
            record_page *page = &store->pages[p - skip];
            page->first = start;
            page->count = first + count - start;
            if (page->count > RECORD_INDEX_PAGE_ENTRIES) page->count = RECORD_INDEX_PAGE_ENTRIES;
            memcpy(page->records, stream_buffer + (start - first), (size_t)page->count * sizeof(media_info));
        }
    }
    store->new_total = unread;
    return 0;
}

int record_index_open(media_type type, const char *directory)
{
    record_store *store = store_get(type);
    if (!store || !directory || !*directory) return -EINVAL;
    if (strnlen(directory, MEDIA_PATH_MAX) == MEDIA_PATH_MAX) return -ENAMETOOLONG;
    pthread_mutex_lock(&writer_lock);
    pthread_mutex_lock(&store->lock);
    int result = close_locked(store);
    if (result) goto failed;
    do { store->directory_fd = open(directory, O_RDONLY | O_DIRECTORY | O_CLOEXEC); }
    while (store->directory_fd < 0 && errno == EINTR);
    if (store->directory_fd < 0) { result = io_error(); goto failed; }
    result = access_name(store->directory_fd, ".", R_OK | X_OK);
    if (result) goto failed;
    do {
        store->fd = openat(store->directory_fd, ".config", O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    } while (store->fd < 0 && errno == EINTR);
    if (store->fd < 0 && errno != ENOENT) { result = io_error(); goto failed; }
    if (store->fd >= 0) {
        struct stat st;
        result = stat_fd(store->fd, &st);
        if (result) goto failed;
        if (!S_ISREG(st.st_mode)) { result = -EBADMSG; goto failed; }
        if (st.st_size < 0 || st.st_size > (off_t)SD_RECORD_MAX * (off_t)sizeof(media_info)) {
            result = -EFBIG;
            goto failed;
        }
        if (st.st_size % sizeof(media_info)) { result = -EBADMSG; goto failed; }
        store->total = (int)(st.st_size / sizeof(media_info));
        result = scan_legacy_index(store);
        if (result) goto failed;
        result = source_check(store, 1);
        if (result) goto failed;
    }
    store->state = RECORD_INDEX_READY;
    store->revision = 1;
    result = filesystem_writable(store);
    if (capability_error(result)) {
        write_error(store, result);
        result = 0;
    }
    if (result) goto failed;
    goto finished;
failed:
    /* A rejected load retains its fault status, not open descriptors. Preserve
     * the primary load error while still checking both close outcomes.
     */
    {
        int closed = close_fd(&store->fd);
        if (!result) result = closed;
        closed = close_fd(&store->directory_fd);
        if (!result) result = closed;
    }
    fault_store(store, result);
finished:
    pthread_mutex_unlock(&store->lock);
    pthread_mutex_unlock(&writer_lock);
    return result;
}

int record_index_close(media_type type)
{
    record_store *store = store_get(type);
    if (!store) return -EINVAL;
    pthread_mutex_lock(&writer_lock);
    pthread_mutex_lock(&store->lock);
    int result = close_locked(store);
    pthread_mutex_unlock(&store->lock);
    pthread_mutex_unlock(&writer_lock);
    return result;
}

int record_index_close_all(void)
{
    int result = 0;
    pthread_mutex_lock(&writer_lock);
    for (unsigned n = 0; n < sizeof(stores) / sizeof(stores[0]); ++n) {
        pthread_mutex_lock(&stores[n].lock);
        int closed = close_locked(&stores[n]);
        if (!result) result = closed;
        pthread_mutex_unlock(&stores[n].lock);
    }
    pthread_mutex_unlock(&writer_lock);
    return result;
}

int record_index_state_get(media_type type)
{
    record_store *store = store_get(type);
    if (!store) return -EINVAL;
    pthread_mutex_lock(&store->lock);
    int state = store->state;
    pthread_mutex_unlock(&store->lock);
    return state;
}

int record_index_count(media_type type, int new_only)
{
    record_store *store = store_get(type);
    if (!store) return -EINVAL;
    pthread_mutex_lock(&store->lock);
    int result = readable(store);
    if (!result) result = new_only ? store->new_total : store->total;
    pthread_mutex_unlock(&store->lock);
    return result;
}

int record_index_read(media_type type, int index, media_record_snapshot *out)
{
    record_store *store = store_get(type);
    if (!store || !out) return -EINVAL;
    pthread_mutex_lock(&store->lock);
    int result = read_locked(store, index, out);
    pthread_mutex_unlock(&store->lock);
    return result;
}

int record_index_page(media_type type, int newest_offset, int capacity,
                      media_record_snapshot *out, int *total)
{
    record_store *store = store_get(type);
    if (!store || newest_offset < 0 || capacity < 0 || (!out && capacity) || !total) return -EINVAL;
    pthread_mutex_lock(&store->lock);
    int result = readable(store);
    if (result) goto finished;
    *total = store->total;
    int count = newest_offset >= store->total ? 0 : store->total - newest_offset;
    if (count > capacity) count = capacity;
    for (int n = 0; n < count; ++n) {
        result = read_locked(store, store->total - 1 - newest_offset - n, &out[n]);
        if (result) goto finished;
    }
    result = count;
finished:
    pthread_mutex_unlock(&store->lock);
    return result;
}

int record_index_validate(const media_record_snapshot *snapshot, media_record_snapshot *out)
{
    if (!snapshot || !out) return -EINVAL;
    media_record_snapshot selected;
    memcpy(&selected, snapshot, sizeof(selected));
    record_store *store = store_get(selected.info.type);
    if (!store) return -EINVAL;
    pthread_mutex_lock(&store->lock);
    int result = validate_locked(store, &selected, out);
    pthread_mutex_unlock(&store->lock);
    return result;
}

static int step_snapshot(const media_record_snapshot *snapshot, int delta, int wrap,
                          media_record_snapshot *out)
{
    if (!snapshot || !out) return -EINVAL;
    media_record_snapshot selected, current;
    memcpy(&selected, snapshot, sizeof(selected));
    record_store *store = store_get(selected.info.type);
    if (!store) return -EINVAL;
    pthread_mutex_lock(&store->lock);
    int result = validate_locked(store, &selected, &current);
    if (!result) {
        int64_t index = (int64_t)current.index + delta;
        if (wrap) {
            index %= store->total;
            if (index < 0) index += store->total;
        }
        if (index < 0 || index >= store->total) result = -ERANGE;
        else result = read_locked(store, (int)index, out);
    }
    pthread_mutex_unlock(&store->lock);
    return result;
}

int record_index_step(const media_record_snapshot *snapshot, int delta, media_record_snapshot *out)
{
    return step_snapshot(snapshot, delta, 0, out);
}

int record_index_step_wrap(const media_record_snapshot *snapshot, int delta, media_record_snapshot *out)
{
    return step_snapshot(snapshot, delta, 1, out);
}

static int replacement_cleanup(record_store *store, replacement *file, int result)
{
    int closed = close_fd(&file->write_fd);
    if (!result) result = closed;
    closed = close_fd(&file->read_fd);
    if (!result) result = closed;
    if (file->owns_name) {
        int unlinked;
        do { unlinked = unlinkat(store->directory_fd, file->name, 0); }
        while (unlinked < 0 && errno == EINTR);
        if (unlinked < 0 && !result) result = io_error();
        file->owns_name = 0;
    }
    return write_error(store, result);
}

static int replacement_create(record_store *store, replacement *file)
{
    /* Bounded collision attempts, never reuse/promote an uncommitted leftover. */
    for (int attempt = 0; attempt < 32; ++attempt) {
        int length = snprintf(file->name, sizeof(file->name), ".config.tmp.%ld.%llu",
                               (long)getpid(), (unsigned long long)++temporary_serial);
        if (length < 0 || (size_t)length >= sizeof(file->name)) return -ENAMETOOLONG;
        do {
            file->write_fd = openat(store->directory_fd, file->name,
                                    O_WRONLY | O_CREAT | O_EXCL | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC, 0666);
        } while (file->write_fd < 0 && errno == EINTR);
        if (file->write_fd >= 0) {
            file->owns_name = 1;
            struct stat st;
            int result = stat_fd(file->write_fd, &st);
            if (result) return result;
            return S_ISREG(st.st_mode) && st.st_size == 0 ? 0 : -EBADMSG;
        }
        if (errno != EEXIST) return write_error(store, io_error());
    }
    return -EEXIST;
}

static int replacement_begin(record_store *store, replacement *file, int deleting)
{
    memset(file, 0, sizeof(*file));
    file->write_fd = file->read_fd = -1;
    int result = writable(store);
    if (!result) result = filesystem_writable(store);
    if (result) return write_error(store, result);
    result = source_check(store, 1);
    if (result) return result;
    result = replacement_create(store, file);
    /* Deletion can free the space needed for the replacement on a full card.
     * Capability errors never permit callbacks; ENOSPC is the only exception.
     */
    if (deleting && result == -ENOSPC) return 0;
    return result;
}

static int removed_bit(int index)
{
    return (removal_mask[index / 8] >> (index % 8)) & 1;
}

static void remove_bit_set(int index)
{
    removal_mask[index / 8] |= (unsigned char)(1U << (index % 8));
}

static int replacement_commit(record_store *store, replacement *file, int total, int new_total, int appending)
{
    struct stat written, readable_file;
    int result = stat_fd(file->write_fd, &written);
    if (!result && (!S_ISREG(written.st_mode) || written.st_size != (off_t)total * (off_t)sizeof(media_info)))
        result = -EIO;
    /* The writer lock pins the descriptors. Keep serving the current
     * generation while the card flushes the private replacement. */
    if (!result) {
        if (appending) pthread_mutex_unlock(&store->lock);
        result = sync_fd(file->write_fd);
        if (appending) pthread_mutex_lock(&store->lock);
        if (!result) result = writable(store);
    }
    int closed = close_fd(&file->write_fd);
    if (!result) result = closed;
    if (result) return result;
    do {
        file->read_fd = openat(store->directory_fd, file->name, O_RDONLY | O_NONBLOCK | O_NOFOLLOW | O_CLOEXEC);
    } while (file->read_fd < 0 && errno == EINTR);
    if (file->read_fd < 0) return io_error();
    result = stat_fd(file->read_fd, &readable_file);
    if (result) return result;
    if (!S_ISREG(readable_file.st_mode) || readable_file.st_size != written.st_size ||
        readable_file.st_dev != written.st_dev || readable_file.st_ino != written.st_ino) return -ESTALE;
    result = source_check(store, 1);
    if (result) return result;
    do { result = renameat(store->directory_fd, file->name, store->directory_fd, ".config"); }
    while (result < 0 && errno == EINTR);
    if (result < 0) return io_error();

    /* From here the visible file is new. Publish that state even when a later
     * fsync/close reports failure; pretending rollback could target a new row.
     */
    file->owns_name = 0;
    int old_fd = store->fd;
    store->fd = file->read_fd;
    file->read_fd = -1;
    store->total = total;
    store->new_total = new_total;
    if (++store->revision == 0) {
        ++store->revision;
        if (++store->epoch == 0) ++store->epoch;
    }
    pages_clear(store);
    if (appending) pthread_mutex_unlock(&store->lock);
    result = sync_fd(store->directory_fd);
    if (appending) pthread_mutex_lock(&store->lock);
    closed = close_fd(&old_fd);
    if (!result) result = closed;
    if (result) {
        if (store->state != RECORD_INDEX_FAULT) {
            store->state = RECORD_INDEX_DURABILITY_UNCONFIRMED;
            store->error = -EUCLEAN;
        }
        return -EUCLEAN;
    }
    return 0;
}

static int rewrite(record_store *store, replacement *file, const media_info *append,
                    int mark_read, int deleting)
{
    int result;
    if (file->write_fd < 0) {
        result = replacement_create(store, file);
        if (result) return result;
    }
    int total = 0;
    int new_total = 0;
    /* An append never removes media. Readers can use the old fd and page
     * cache throughout the copy. Only writer_lock owns stream_buffer, the
     * source fd and total. A reader may still report a fault, so recheck. */
    int source_error = 0;
    result = 0;
    if (append) pthread_mutex_unlock(&store->lock);
    for (int first = 0; first < store->total; first += RECORD_INDEX_STREAM_ENTRIES) {
        int count = store->total - first;
        if (count > RECORD_INDEX_STREAM_ENTRIES) count = RECORD_INDEX_STREAM_ENTRIES;
        source_error = read_block(store, first, count, stream_buffer, NULL);
        if (source_error) break;
        int kept = 0;
        for (int n = 0; n < count; ++n) {
            if (deleting && removed_bit(first + n)) continue;
            if (first + n == mark_read) stream_buffer[n].is_new = 0;
            new_total += stream_buffer[n].is_new != 0;
            if (kept != n) memcpy(&stream_buffer[kept], &stream_buffer[n], sizeof(media_info));
            ++kept;
        }
        result = write_complete(file->write_fd, stream_buffer, (size_t)kept * sizeof(media_info));
        if (result) break;
        total += kept;
    }
    if (append) {
        if (!source_error && !result) result = write_complete(file->write_fd, append, sizeof(*append));
        pthread_mutex_lock(&store->lock);
        if (!result) result = writable(store);
        ++total;
        new_total += append->is_new != 0;
    }
    if (source_error) return fault_store(store, source_error);
    if (result) return result;
    return replacement_commit(store, file, total, new_total, append != NULL);
}

int record_index_append(media_type type, const media_info *info, media_record_snapshot *created)
{
    record_store *store = store_get(type);
    if (!store || !info) return -EINVAL;
    media_info incoming;
    memcpy(&incoming, info, sizeof(incoming));
    if (!valid_record(&incoming, type)) return -EINVAL;
    pthread_mutex_lock(&writer_lock);
    pthread_mutex_lock(&store->lock);
    int result = writable(store);
    if (!result && store->total >= SD_RECORD_MAX) result = -ENOSPC;
    if (!result) {
        replacement file;
        result = replacement_begin(store, &file, 0);
        if (!result) result = rewrite(store, &file, &incoming, -1, 0);
        if ((!result || result == -EUCLEAN) && created && !file.owns_name)
            snapshot_copy(store, store->total - 1, &incoming, created);
        result = replacement_cleanup(store, &file, result);
    }
    pthread_mutex_unlock(&store->lock);
    pthread_mutex_unlock(&writer_lock);
    return result;
}

int record_index_mark_read(const media_record_snapshot *snapshot, media_record_snapshot *updated)
{
    if (!snapshot) return -EINVAL;
    media_record_snapshot selected, current;
    memcpy(&selected, snapshot, sizeof(selected));
    record_store *store = store_get(selected.info.type);
    if (!store) return -EINVAL;
    pthread_mutex_lock(&writer_lock);
    pthread_mutex_lock(&store->lock);
    int result = validate_locked(store, &selected, &current);
    if (!result) result = writable(store);
    if (!result && current.info.is_new) {
        replacement file;
        result = replacement_begin(store, &file, 0);
        if (!result) result = rewrite(store, &file, NULL, current.index, 0);
        if ((!result || result == -EUCLEAN) && !file.owns_name) {
            current.info.is_new = 0;
            current.epoch = store->epoch;
            current.revision = store->revision;
        }
        result = replacement_cleanup(store, &file, result);
    }
    if ((!result || result == -EUCLEAN) && updated) memcpy(updated, &current, sizeof(current));
    pthread_mutex_unlock(&store->lock);
    pthread_mutex_unlock(&writer_lock);
    return result;
}

int record_index_remove(const media_record_snapshot *snapshot, record_index_remove_callback callback,
                        void *context)
{
    if (!snapshot || !callback) return -EINVAL;
    media_record_snapshot selected, current;
    memcpy(&selected, snapshot, sizeof(selected));
    record_store *store = store_get(selected.info.type);
    if (!store) return -EINVAL;
    pthread_mutex_lock(&writer_lock);
    pthread_mutex_lock(&store->lock);
    int result = validate_locked(store, &selected, &current);
    if (!result) {
        replacement file;
        int callback_result = 0;
        result = replacement_begin(store, &file, 1);
        if (!result) {
            callback_result = callback(&current.info, current.index, context);
            if (callback_result == -EUCLEAN) callback_result = -EIO;
            if (!callback_result) {
                memset(removal_mask, 0, sizeof(removal_mask));
                remove_bit_set(current.index);
                result = rewrite(store, &file, NULL, -1, 1);
            }
        }
        result = replacement_cleanup(store, &file, result);
        if (!result) result = callback_result;
    }
    pthread_mutex_unlock(&store->lock);
    pthread_mutex_unlock(&writer_lock);
    return result;
}

int record_index_remove_where(media_type type, record_index_remove_callback callback,
                              void *context, int *removed)
{
    if (removed) *removed = 0;
    record_store *store = store_get(type);
    if (!store || !callback || !removed) return -EINVAL;
    pthread_mutex_lock(&writer_lock);
    pthread_mutex_lock(&store->lock);
    replacement file;
    int result = replacement_begin(store, &file, 1);
    int callback_error = 0;
    if (!result) {
        memset(removal_mask, 0, sizeof(removal_mask));
        for (int first = 0; first < store->total; first += RECORD_INDEX_STREAM_ENTRIES) {
            int count = store->total - first;
            if (count > RECORD_INDEX_STREAM_ENTRIES) count = RECORD_INDEX_STREAM_ENTRIES;
            result = read_records(store, first, count, stream_buffer, NULL);
            if (result) break;
            for (int n = 0; n < count; ++n) {
                int outcome = callback(&stream_buffer[n], first + n, context);
                if (!outcome) {
                    remove_bit_set(first + n);
                    ++*removed;
                } else if (outcome < 0 && !callback_error) {
                    callback_error = outcome == -EUCLEAN ? -EIO : outcome;
                }
            }
        }
        if (!result && *removed) result = rewrite(store, &file, NULL, -1, 1);
    }
    result = replacement_cleanup(store, &file, result);
    if (!result) result = callback_error;
    pthread_mutex_unlock(&store->lock);
    pthread_mutex_unlock(&writer_lock);
    return result;
}
