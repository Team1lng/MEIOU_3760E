#ifndef RECORD_INDEX_H
#define RECORD_INDEX_H

#include "file_api.h"

/* .config remains the native, oldest-first array of 40-byte media_info records. */
#define RECORD_INDEX_PAGE_ENTRIES 128
#define RECORD_INDEX_PAGES_PER_TYPE 2
#define RECORD_INDEX_STREAM_ENTRIES 512

typedef enum {
    RECORD_INDEX_CLOSED = 0,
    RECORD_INDEX_READY,
    RECORD_INDEX_READ_ONLY,
    RECORD_INDEX_FAULT,
    RECORD_INDEX_DURABILITY_UNCONFIRMED
} record_index_state;

/* Callbacks run with the writer and category locks held. They may perform plain
 * filesystem operations, but must not call any index, UI or SDK API. Return 0
 * only after successful removal (or intentional metadata-only TEXT removal),
 * >0 to retain, or a negative errno to retain and report an error. The index
 * never checks media existence; duplicate filenames are distinct records.
 */
typedef int (*record_index_remove_callback)(const media_info *info, int index,
                                            void *context);

/* Except state/count/page/is_type, functions return 0 or a negative errno.
 * CLOSED returns -ENODEV; FAULT returns its stored load/read error. READ_ONLY
 * remains readable and rejects writes until reopen. A successful rename followed
 * by a sync/close error returns -EUCLEAN, keeps the visible new contents and any
 * output snapshot, and disables writes until reopen (subsequent attempts return
 * -EROFS while keeping DURABILITY_UNCONFIRMED). Never retry that mutation as if
 * it had rolled back. Raw syscall/callback EUCLEAN is mapped to EIO to reserve
 * this outcome. No temporary file is promoted on open.
 */
int record_index_is_type(media_type type);
/* directory must already exist; a missing .config in an accessible directory is
 * empty. The directory descriptor pins all writes across mount/path changes.
 */
int record_index_open(media_type type, const char *directory);
int record_index_close(media_type type);
int record_index_close_all(void);
int record_index_state_get(media_type type);
int record_index_count(media_type type, int new_only);
int record_index_read(media_type type, int index, media_record_snapshot *out);
/* capacity/output are caller-owned; total and newest-first copies are taken
 * under one lock. Offset at/past total returns 0; negative arguments are errors.
 * Failed calls leave output undefined. A 50-entry page reads at most two of the
 * 128-entry storage pages. No pointer into index memory escapes.
 */
int record_index_page(media_type type, int newest_offset, int capacity,
                      media_record_snapshot *out, int *total);
int record_index_validate(const media_record_snapshot *snapshot,
                          media_record_snapshot *out);
/* delta is in oldest-first index order. step rejects out-of-range targets;
 * step_wrap explicitly wraps. Both validate and copy under one category lock.
 */
int record_index_step(const media_record_snapshot *snapshot, int delta,
                      media_record_snapshot *out);
int record_index_step_wrap(const media_record_snapshot *snapshot, int delta,
                           media_record_snapshot *out);
/* Append never evicts. created/updated may be NULL; in-place snapshot updates
 * are supported. Every committed change invalidates earlier category revisions.
 */
int record_index_append(media_type type, const media_info *info,
                        media_record_snapshot *created);
int record_index_mark_read(const media_record_snapshot *snapshot,
                           media_record_snapshot *updated);
/* remove returns a positive callback result when retained. Validation and
 * writable preflight happen before callbacks. ENOSPC alone permits deletion
 * callbacks to free space, then retries creating the replacement.
 * A pre-rename write error leaves the old index, even if callbacks unlinked
 * files; missing media are never silently purged by the index.
 */
int record_index_remove(const media_record_snapshot *snapshot,
                        record_index_remove_callback callback, void *context);
/* removed is the number of callback successes, even when replacement fails.
 * Callbacks continue after per-record errors; the first callback error is
 * returned after a successful commit. A transaction error takes precedence.
 * Thus a negative return alone does not imply rollback or zero removals.
 */
int record_index_remove_where(media_type type,
                              record_index_remove_callback callback,
                              void *context, int *removed);

#endif
