#ifndef MEIOU_UPGRADE_DOWNLOAD_H
#define MEIOU_UPGRADE_DOWNLOAD_H

#include <stddef.h>
#include <stdint.h>

#define MEIOU_OTA_MAX_BYTES (4096U + 5120000U)
#define MEIOU_OTA_RESERVE_BYTES (2U * 1024U * 1024U)
#define MEIOU_OTA_PATH "/tmp/meiou-ota.pkg"
#define MEIOU_UPGRADE_ENGINE "/usr/sbin/meiou-upgrade"
#define MEIOU_UPGRADE_LAUNCH "/sbin/meiou-upgrade-launch"

typedef struct meiou_download meiou_download;

meiou_download *meiou_download_begin(const char *path, uint32_t expected);
int meiou_download_write(meiou_download *download, uint32_t total,
                         uint32_t offset, const void *data, size_t length);
/* Always releases the context. A failure removes only its own partial file. */
int meiou_download_finish(meiou_download *download, int download_succeeded);

#endif
