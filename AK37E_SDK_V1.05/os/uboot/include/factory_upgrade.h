/* SPDX-License-Identifier: GPL-2.0+ */
#ifndef __FACTORY_UPGRADE_H
#define __FACTORY_UPGRADE_H

#include <common.h>

/* Only the first two outcomes permit the startup caller to autoboot. */
enum factory_upgrade_result {
	FACTORY_IDLE,
	FACTORY_REJECTED,
	FACTORY_RECOVERY,
	FACTORY_UPDATED
};

static inline int factory_allows_autoboot(enum factory_upgrade_result result)
{
	return result == FACTORY_IDLE || result == FACTORY_REJECTED;
}

#define FACTORY_FB_BYTES (1024U * 600U * 3U)

/* Zero means absent, a positive value is the exact number of loaded bytes. */
long factory_load_image(const char *name, const char *address, const unsigned char **data);
int factory_ram_available(ulong addr, ulong len);
enum factory_upgrade_result factory_sd_upgrade(const char *filename);

#endif
