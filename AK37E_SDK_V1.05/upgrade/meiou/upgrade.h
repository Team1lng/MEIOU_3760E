/* SPDX-License-Identifier: GPL-2.0-or-later */
#ifndef MEIOU_UPGRADE_H
#define MEIOU_UPGRADE_H

#include <stdint.h>
#include <stddef.h>
#include <sys/stat.h>
#include <sys/types.h>

#define UPGRADE_HEADER_SIZE 4096U
#define UPGRADE_BUFFER_SIZE 65536U
#define UPGRADE_PARTITION_COUNT 11U
#define UPGRADE_MAX_FILES 6U
#define UPGRADE_ERASE_SIZE 4096U
#define UPGRADE_MAX_PACKAGE_SIZE (4096U + 77824U + 1740800U + 204800U + 3276800U + 5120000U + 2560000U)

enum partition_id {
	PART_UBOOT, PART_ENV, PART_ENVBK, PART_DTB, PART_KERNEL, PART_LOGO,
	PART_ROOTFS, PART_CONFIG, PART_USR, PART_APP, PART_DATA
};

struct partition_spec {
	const char *name;
	const char *filename; /* NULL means permanently protected by this tool. */
	uint32_t size;
	uint32_t offset;
};

struct upgrade_entry {
	unsigned int partition;
	uint32_t length;
	off_t offset;
	unsigned char digest[32];
};

struct upgrade_package {
	int fd;
	struct stat snapshot;
	unsigned int count;
	struct upgrade_entry entries[UPGRADE_MAX_FILES];
	unsigned char digest[32];
};

extern const struct partition_spec upgrade_partitions[UPGRADE_PARTITION_COUNT];
/* One reusable I/O buffer. No allocation proportional to package/image size. */
extern unsigned char upgrade_buffer[UPGRADE_BUFFER_SIZE];

int upgrade_error(const char *format, ...);
int upgrade_pread_exact(int fd, void *buffer, size_t length, off_t offset);
int upgrade_lock(int fd, int exclusive);
int upgrade_package_open(struct upgrade_package *package, const char *path, int app_only);
int upgrade_package_unchanged(const struct upgrade_package *package);
int upgrade_runtime_ready(void);
int upgrade_watchdog_off(void);
int upgrade_run_status(char *const arguments[]);

#endif
