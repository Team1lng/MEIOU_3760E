/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef MEIOU_MTD_BACKEND_H
#define MEIOU_MTD_BACKEND_H

#include "upgrade.h"

struct upgrade_device {
	int fd;
	int sync_fd; /* Separate open: its release invokes this kernel's mtd_sync. */
	unsigned int index;
	unsigned int partition;
	int writable;
	struct stat identity;
};

struct upgrade_devices {
	struct upgrade_device device[UPGRADE_PARTITION_COUNT];
};

void upgrade_devices_init(struct upgrade_devices *devices);
int upgrade_devices_open(struct upgrade_devices *devices, const struct upgrade_package *package, int apply);
int upgrade_devices_close(struct upgrade_devices *devices);
int upgrade_device_erase(const struct upgrade_device *device);
ssize_t upgrade_device_write(const struct upgrade_device *device, const void *buffer, size_t length, off_t offset);
ssize_t upgrade_device_read(const struct upgrade_device *device, void *buffer, size_t length, off_t offset);
int upgrade_device_sync(struct upgrade_device *device);

#endif
