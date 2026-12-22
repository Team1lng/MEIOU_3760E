/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "mtd_backend.h"

#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <mtd/mtd-user.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/ioctl.h>
#include <sys/sysmacros.h>
#include <unistd.h>

/* FLASH_PAGESIZE reported by the board's enabled ak_spiflash driver. */
#define ANYKA_FLASH_PAGE_SIZE 256U

#ifdef MEIOU_UPGRADE_TEST
static const char *test_root;

static int test_path(char *path, size_t size, const char *name)
{
	int length = snprintf(path, size, "%s/%s", test_root, name);
	if (length < 0 || (size_t)length >= size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

static int test_failure(const char *operation, const struct upgrade_device *device)
{
	const char *fault = getenv("MEIOU_UPGRADE_TEST_FAIL");
	char expected[64];
	snprintf(expected, sizeof(expected), "%s:%s", operation,
	         upgrade_partitions[device->partition].name);
	if (fault && !strcmp(fault, expected)) {
		errno = EIO;
		return 1;
	}
	return 0;
}

static int test_log(const char *operation, const struct upgrade_device *device)
{
	char path[PATH_MAX];
	FILE *stream;
	int result;
	if (test_path(path, sizeof(path), "operations.log") < 0)
		return -1;
	stream = fopen(path, "a");
	if (!stream)
		return -1;
	result = fprintf(stream, "%s %s\n", operation, upgrade_partitions[device->partition].name);
	if (fclose(stream) || result < 0)
		return -1;
	return 0;
}
#endif

void upgrade_devices_init(struct upgrade_devices *devices)
{
	unsigned int i;
	memset(devices, 0, sizeof(*devices));
	for (i = 0; i < UPGRADE_PARTITION_COUNT; ++i) {
		devices->device[i].fd = -1;
		devices->device[i].sync_fd = -1;
		devices->device[i].partition = i;
	}
}

static int number(const char **cursor, unsigned int base, uint32_t limit, uint32_t *value)
{
	const char *p = *cursor;
	uint32_t result = 0;
	int any = 0;
	for (;;) {
		unsigned int digit;
		if (*p >= '0' && *p <= '9')
			digit = (unsigned int)(*p - '0');
		else if (base == 16 && *p >= 'a' && *p <= 'f')
			digit = (unsigned int)(*p - 'a') + 10;
		else if (base == 16 && *p >= 'A' && *p <= 'F')
			digit = (unsigned int)(*p - 'A') + 10;
		else
			break;
		if (digit >= base || result > (limit - digit) / base)
			return -1;
		result = result * base + digit;
		any = 1;
		++p;
	}
	if (!any)
		return -1;
	*cursor = p;
	*value = result;
	return 0;
}

static int spaces(const char **cursor)
{
	const char *before = *cursor;
	while (**cursor == ' ' || **cursor == '\t')
		++*cursor;
	return before == *cursor ? -1 : 0;
}

static int check_boot_memory(const char *path)
{
	char buffer[4097];
	size_t length = 0;
	char *cursor, *token;
	unsigned int mem = 0, memsize = 0;
	int descriptor = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (descriptor < 0)
		return upgrade_error("cannot open boot command line: %s", strerror(errno));
	while (length < sizeof(buffer)) {
		ssize_t amount = read(descriptor, buffer + length, sizeof(buffer) - length);
		if (amount < 0 && errno == EINTR)
			continue;
		if (amount < 0) {
			close(descriptor);
			return upgrade_error("cannot read boot command line");
		}
		if (!amount)
			break;
		length += (size_t)amount;
	}
	if (close(descriptor) < 0)
		return upgrade_error("cannot finish reading boot command line");
	if (length >= sizeof(buffer) || memchr(buffer, 0, length))
		return upgrade_error("malformed boot command line");
	buffer[length] = '\0';
	cursor = buffer;
	while ((token = strsep(&cursor, " \t\r\n")) != NULL) {
		if (!strncmp(token, "mem=", 4)) {
			if (strcmp(token, "mem=64M") || ++mem != 1)
				return upgrade_error("boot memory is not the factory 64MiB layout");
		} else if (!strncmp(token, "memsize=", 8)) {
			if (strcmp(token, "memsize=64M") || ++memsize != 1)
				return upgrade_error("boot memsize is not the factory 64MiB layout");
		}
	}
	if (mem != 1 || memsize != 1)
		return upgrade_error("factory boot mem=64M and memsize=64M are required");
	return 0;
}

static int read_map(struct upgrade_devices *devices)
{
	FILE *stream;
	int descriptor;
	char line[256];
	const char *path = "/proc/mtd";
	unsigned int count = 0;
	unsigned int seen = 0;
	int result = -1;
#ifdef MEIOU_UPGRADE_TEST
	char fake_path[PATH_MAX];
	test_root = getenv("MEIOU_UPGRADE_TEST_ROOT");
	if (!test_root || test_root[0] != '/')
		return upgrade_error("MEIOU_UPGRADE_TEST_ROOT must be an explicit absolute test directory");
	if (test_path(fake_path, sizeof(fake_path), "proc_cmdline") < 0 || check_boot_memory(fake_path) < 0)
		return -1;
	if (test_path(fake_path, sizeof(fake_path), "proc_mtd") < 0)
		return upgrade_error("test MTD directory path is too long");
	path = fake_path;
#else
	if (check_boot_memory("/proc/cmdline") < 0)
		return -1;
#endif
	descriptor = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (descriptor < 0)
		return upgrade_error("cannot open MTD map: %s", strerror(errno));
	stream = fdopen(descriptor, "r");
	if (!stream) {
		close(descriptor);
		return upgrade_error("cannot read MTD map: %s", strerror(errno));
	}
	if (!fgets(line, sizeof(line), stream) || strcmp(line, "dev:    size   erasesize  name\n"))
		goto invalid;
	while (fgets(line, sizeof(line), stream)) {
		const char *cursor = line;
		uint32_t index, size, erase;
		char label[32];
		const char *end;
		unsigned int partition, i;
		if (count >= UPGRADE_PARTITION_COUNT || strncmp(cursor, "mtd", 3))
			goto invalid;
		cursor += 3;
		/* Linux MTD character devices use major 90, minor 2 * index. */
		if (number(&cursor, 10, 524287, &index) < 0 || *cursor++ != ':' || spaces(&cursor) < 0 ||
		    number(&cursor, 16, UINT32_MAX, &size) < 0 || spaces(&cursor) < 0 ||
		    number(&cursor, 16, UINT32_MAX, &erase) < 0 || spaces(&cursor) < 0 || *cursor++ != '"')
			goto invalid;
		end = strchr(cursor, '"');
		if (!end || end == cursor || (size_t)(end - cursor) >= sizeof(label) || strcmp(end, "\"\n"))
			goto invalid;
		memcpy(label, cursor, (size_t)(end - cursor));
		label[end - cursor] = '\0';
		for (partition = 0; partition < UPGRADE_PARTITION_COUNT; ++partition)
			if (!strcmp(label, upgrade_partitions[partition].name))
				break;
		if (partition == UPGRADE_PARTITION_COUNT || (seen & (1U << partition)) ||
		    size != upgrade_partitions[partition].size || erase != UPGRADE_ERASE_SIZE)
			goto invalid;
		for (i = 0; i < UPGRADE_PARTITION_COUNT; ++i)
			if ((seen & (1U << i)) && devices->device[i].index == index)
				goto invalid;
		devices->device[partition].index = index;
		seen |= 1U << partition;
		++count;
	}
	if (ferror(stream) || count != UPGRADE_PARTITION_COUNT)
		goto invalid;
	result = 0;
	goto done;
invalid:
	upgrade_error("MTD map is not the complete MEIOU nor16m-v1 layout");
done:
	if (fclose(stream) && !result)
		return upgrade_error("cannot finish reading MTD map: %s", strerror(errno));
	return result;
}

static int device_path(char *path, size_t size, unsigned int index)
{
	int length;
#ifdef MEIOU_UPGRADE_TEST
	length = snprintf(path, size, "%s/mtd%u", test_root, index);
#else
	length = snprintf(path, size, "/dev/mtd%u", index);
#endif
	if (length < 0 || (size_t)length >= size) {
		errno = ENAMETOOLONG;
		return -1;
	}
	return 0;
}

static int get_info(const struct upgrade_device *device, struct mtd_info_user *info)
{
#ifdef MEIOU_UPGRADE_TEST
	char path[PATH_MAX], name[32], line[128];
	const char *cursor;
	uint32_t values[5];
	unsigned int i;
	int descriptor, result = -1;
	FILE *stream;
	struct stat status;
	snprintf(name, sizeof(name), "mtd%u.info", device->index);
	if (test_path(path, sizeof(path), name) < 0)
		return -1;
	descriptor = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (descriptor < 0)
		return -1;
	if (fstat(descriptor, &status) < 0 || !S_ISREG(status.st_mode)) {
		close(descriptor);
		errno = EINVAL;
		return -1;
	}
	stream = fdopen(descriptor, "r");
	if (!stream) {
		close(descriptor);
		return -1;
	}
	if (!fgets(line, sizeof(line), stream))
		goto done;
	cursor = line;
	for (i = 0; i < 5; ++i) {
		if (i && spaces(&cursor) < 0)
			goto done;
		if (number(&cursor, 10, i ? UINT32_MAX : 255, &values[i]) < 0)
			goto done;
	}
	if (strcmp(cursor, "\n") || fgetc(stream) != EOF || ferror(stream))
		goto done;
	memset(info, 0, sizeof(*info));
	info->type = (uint8_t)values[0];
	info->size = values[1];
	info->erasesize = values[2];
	info->writesize = values[3];
	info->flags = values[4];
	result = 0;
done:
	if (fclose(stream))
		result = -1;
	if (result)
		errno = EINVAL;
	return result;
#else
	memset(info, 0, sizeof(*info));
	return ioctl(device->fd, MEMGETINFO, info);
#endif
}

static int device_identity(const struct upgrade_device *device, int fd, struct stat *identity)
{
	if (fstat(fd, identity) < 0)
		return -1;
#ifdef MEIOU_UPGRADE_TEST
	if (!S_ISREG(identity->st_mode) || identity->st_size != upgrade_partitions[device->partition].size) {
#else
	if (!S_ISCHR(identity->st_mode) || major(identity->st_rdev) != 90 ||
	    minor(identity->st_rdev) != 2 * device->index) {
#endif
		errno = EINVAL;
		return -1;
	}
	return 0;
}

static int get_offset(const struct upgrade_device *device, uint32_t *offset)
{
	char path[PATH_MAX], buffer[64];
	const char *cursor;
	struct stat info;
	size_t length = 0;
	int descriptor, path_length;
#ifdef MEIOU_UPGRADE_TEST
	path_length = snprintf(path, sizeof(path), "%s/mtd%u.offset", test_root, device->index);
#else
	path_length = snprintf(path, sizeof(path), "/sys/class/mtd/mtd%u/offset", device->index);
#endif
	if (path_length < 0 || (size_t)path_length >= sizeof(path))
		return -1;
	descriptor = open(path, O_RDONLY | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
	if (descriptor < 0)
		return -1;
	if (fstat(descriptor, &info) < 0 || !S_ISREG(info.st_mode)) {
		close(descriptor);
		return -1;
	}
	while (length < sizeof(buffer)) {
		ssize_t amount = read(descriptor, buffer + length, sizeof(buffer) - length);
		if (amount < 0 && errno == EINTR)
			continue;
		if (amount < 0) {
			close(descriptor);
			return -1;
		}
		if (!amount)
			break;
		length += (size_t)amount;
	}
	if (close(descriptor) < 0 || length >= sizeof(buffer) || memchr(buffer, 0, length))
		return -1;
	buffer[length] = '\0';
	cursor = buffer;
	if (number(&cursor, 10, UINT32_MAX, offset) < 0 || strcmp(cursor, "\n"))
		return -1;
	return 0;
}

int upgrade_devices_open(struct upgrade_devices *devices, const struct upgrade_package *package, int apply)
{
	unsigned int i, j;
	if (read_map(devices) < 0)
		return -1;
	for (i = 0; i < UPGRADE_PARTITION_COUNT; ++i) {
		struct upgrade_device *device = &devices->device[i];
		const struct partition_spec *spec = &upgrade_partitions[i];
		struct mtd_info_user info;
		uint32_t offset;
		char path[PATH_MAX];
		int target = 0;
		for (j = 0; j < package->count; ++j)
			if (package->entries[j].partition == i)
				target = 1;
		device->writable = apply && target && spec->filename;
		if (device_path(path, sizeof(path), device->index) < 0)
			return upgrade_error("MTD device path is too long");
		device->fd = open(path, (device->writable ? O_RDWR : O_RDONLY) | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
		if (device->fd < 0 || device_identity(device, device->fd, &device->identity) < 0)
			return upgrade_error("cannot open/identify %s MTD: %s", spec->name, strerror(errno));
		for (j = 0; j < i; ++j) {
			const struct stat *other = &devices->device[j].identity;
			if (other->st_dev == device->identity.st_dev && other->st_ino == device->identity.st_ino)
				return upgrade_error("MTD labels alias the same device");
		}
		if (upgrade_lock(device->fd, device->writable) < 0)
			return upgrade_error("%s MTD is locked: %s", spec->name, strerror(errno));
		if (get_info(device, &info) < 0)
			return upgrade_error("cannot read %s MEMGETINFO: %s", spec->name, strerror(errno));
		if (info.type != MTD_NORFLASH || info.size != spec->size ||
		    info.erasesize != UPGRADE_ERASE_SIZE || info.writesize != ANYKA_FLASH_PAGE_SIZE ||
		    (target && !(info.flags & MTD_WRITEABLE)))
			return upgrade_error("%s MTD has incorrect NOR geometry or is read-only", spec->name);
		if (get_offset(device, &offset) < 0 || offset != spec->offset)
			return upgrade_error("%s MTD offset is missing or differs from nor16m-v1", spec->name);
		if (device->writable) {
			struct stat identity;
			/* This is a separate open, not dup(): its close must call
			 * mtdchar_close -> mtd_sync before readback on this kernel. */
			device->sync_fd = open(path, O_RDWR | O_NOFOLLOW | O_CLOEXEC | O_NONBLOCK);
			if (device->sync_fd < 0 || device_identity(device, device->sync_fd, &identity) < 0 ||
			    identity.st_dev != device->identity.st_dev || identity.st_ino != device->identity.st_ino)
				return upgrade_error("cannot pre-open %s sync descriptor", spec->name);
		}
	}
	return 0;
}

int upgrade_devices_close(struct upgrade_devices *devices)
{
	unsigned int i;
	int result = 0;
	for (i = 0; i < UPGRADE_PARTITION_COUNT; ++i) {
		struct upgrade_device *device = &devices->device[i];
		if (device->sync_fd >= 0 && close(device->sync_fd) < 0)
			result = -1;
		if (device->fd >= 0 && close(device->fd) < 0)
			result = -1;
		device->sync_fd = -1;
		device->fd = -1;
	}
	return result;
}

int upgrade_device_erase(const struct upgrade_device *device)
{
	struct erase_info_user erase;
	if (!device->writable || !upgrade_partitions[device->partition].filename) {
		errno = EPERM;
		return -1;
	}
#ifdef MEIOU_UPGRADE_TEST
	if (test_log("erase", device) < 0 || test_failure("erase", device))
		return -1;
	memset(upgrade_buffer, 0xff, sizeof(upgrade_buffer));
#endif
	/* The vendor >=64KiB erase path can omit trailing sectors. Submit only
	 * adjacent 4KiB requests and stop on the first failed request. */
	erase.length = UPGRADE_ERASE_SIZE;
	for (erase.start = 0; erase.start < upgrade_partitions[device->partition].size;
	     erase.start += UPGRADE_ERASE_SIZE) {
#ifdef MEIOU_UPGRADE_TEST
		uint32_t done = 0;
		char operation[64];
		snprintf(operation, sizeof(operation), "erase@%u+%u", erase.start, erase.length);
		if ((getenv("MEIOU_UPGRADE_TEST_TRACE_ERASE") && test_log(operation, device) < 0) ||
		    test_failure(operation, device))
			return -1;
		while (done < erase.length) {
			size_t amount = erase.length - done;
			ssize_t written;
			if (amount > sizeof(upgrade_buffer))
				amount = sizeof(upgrade_buffer);
			written = pwrite(device->fd, upgrade_buffer, amount, erase.start + done);
			if (written < 0 && errno == EINTR)
				continue;
			if (written <= 0) {
				if (!written)
					errno = EIO;
				return -1;
			}
			done += (uint32_t)written;
		}
#else
		if (ioctl(device->fd, MEMERASE, &erase) < 0)
			return -1;
#endif
	}
	return 0;
}

ssize_t upgrade_device_write(const struct upgrade_device *device, const void *buffer, size_t length, off_t offset)
{
	if (!device->writable || !upgrade_partitions[device->partition].filename ||
	    offset < 0 || (uint64_t)offset + length > upgrade_partitions[device->partition].size) {
		errno = EPERM;
		return -1;
	}
#ifdef MEIOU_UPGRADE_TEST
	if (test_log("write", device) < 0 || test_failure("write", device))
		return -1;
	if (test_failure("zero", device))
		return 0;
	if (getenv("MEIOU_UPGRADE_TEST_SHORT_WRITE") && length > 73)
		length = 73;
#endif
	return pwrite(device->fd, buffer, length, offset);
}

ssize_t upgrade_device_read(const struct upgrade_device *device, void *buffer, size_t length, off_t offset)
{
#ifdef MEIOU_UPGRADE_TEST
	ssize_t result;
	if (test_log("read", device) < 0 || test_failure("read", device))
		return -1;
	result = pread(device->fd, buffer, length, offset);
	if (result > 0 && !offset && test_failure("readback", device))
		((unsigned char *)buffer)[0] ^= 1;
	return result;
#else
	return pread(device->fd, buffer, length, offset);
#endif
}

int upgrade_device_sync(struct upgrade_device *device)
{
	int result;
	if (!device->writable || device->sync_fd < 0) {
		errno = EPERM;
		return -1;
	}
#ifdef MEIOU_UPGRADE_TEST
	if (test_log("sync", device) < 0 || test_failure("sync", device))
		return -1;
	if (getenv("MEIOU_UPGRADE_TEST_NO_FSYNC")) {
		const char *fault = getenv("MEIOU_UPGRADE_TEST_NO_FSYNC");
		if (!strcmp(fault, "ENOSYS"))
			errno = ENOSYS;
		else if (!strcmp(fault, "EIO"))
			errno = EIO;
		else if (!strcmp(fault, "EBADF"))
			errno = EBADF;
		else if (!strcmp(fault, "EOPNOTSUPP"))
			errno = EOPNOTSUPP;
		else
			errno = EINVAL;
		result = -1;
	} else
#endif
	{
		do {
			result = fsync(device->fd);
		} while (result < 0 && errno == EINTR);
	}
	if (result < 0 && errno != EINVAL && errno != ENOSYS)
		return -1;
	/* Linux 4.4 mtdchar has no .fsync; releasing a writable open invokes
	 * mtd_sync. Keep the locked main descriptor for identity-stable readback.
	 * All descriptors were opened and checked before the first erase. */
#ifdef MEIOU_UPGRADE_TEST
	if (test_log("sync-close", device) < 0)
		return -1;
#endif
	result = close(device->sync_fd);
	device->sync_fd = -1;
#ifdef MEIOU_UPGRADE_TEST
	if (test_failure("sync-close", device))
		return -1;
#endif
	return result;
}
