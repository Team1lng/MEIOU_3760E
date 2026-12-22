/* SPDX-License-Identifier: GPL-2.0-or-later */
#include "upgrade.h"
#include "sha256.h"

#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>
#include <sys/file.h>
#include <unistd.h>

const struct partition_spec upgrade_partitions[UPGRADE_PARTITION_COUNT] = {
	{"UBOOT", NULL, 512000, 0},
	{"ENV", NULL, 4096, 0x7d000},
	{"ENVBK", NULL, 4096, 0x7e000},
	{"DTB", "EVB_CBDM_AK3760E_V1.0.1.dtb", 77824, 0x7f000},
	{"KERNEL", "uImage", 1740800, 0x92000},
	{"LOGO", "anyka_logo.rgb", 204800, 0x23b000},
	{"ROOTFS", "root.sqsh4", 2560000, 0x26d000},
	{"CONFIG", NULL, 307200, 0x4de000},
	{"USR", "usr.sqsh4", 3276800, 0x529000},
	{"APP", "app.sqsh4", 5120000, 0x849000},
	{"DATA", NULL, 2969600, 0xd2b000}
};

static const unsigned int system_order[UPGRADE_MAX_FILES] = {
	PART_DTB, PART_KERNEL, PART_LOGO, PART_USR, PART_APP, PART_ROOTFS
};

unsigned char upgrade_buffer[UPGRADE_BUFFER_SIZE];

int upgrade_error(const char *format, ...)
{
	va_list arguments;
	fputs("meiou-upgrade: ", stderr);
	va_start(arguments, format);
	vfprintf(stderr, format, arguments);
	va_end(arguments);
	fputc('\n', stderr);
	return -1;
}

int upgrade_pread_exact(int fd, void *buffer, size_t length, off_t offset)
{
	unsigned char *next = buffer;
	while (length) {
		ssize_t amount = pread(fd, next, length, offset);
		if (amount < 0 && errno == EINTR)
			continue;
		if (amount <= 0) {
			if (!amount)
				errno = EIO;
			return -1;
		}
		next += amount;
		length -= (size_t)amount;
		offset += amount;
	}
	return 0;
}

int upgrade_lock(int fd, int exclusive)
{
	int result;
	do {
		result = flock(fd, (exclusive ? LOCK_EX : LOCK_SH) | LOCK_NB);
	} while (result < 0 && errno == EINTR);
	/* Some device/filesystem drivers have no flock implementation. The trusted
	 * launcher still owns the operation lock and the source's lifetime. */
	if (result < 0 && (errno == ENOSYS || errno == EOPNOTSUPP))
		return 0;
	return result;
}

static char *next_line(char **cursor)
{
	char *line = *cursor;
	char *end = strchr(line, '\n');
	if (!end)
		return NULL;
	*end = '\0';
	*cursor = end + 1;
	return line;
}

static int expect_line(char **cursor, const char *expected)
{
	char *line = next_line(cursor);
	return line && !strcmp(line, expected) ? 0 : -1;
}

static int parse_length(const char *text, uint32_t capacity, uint32_t *length)
{
	uint32_t value = 0;
	if (!*text)
		return -1;
	for (; *text; ++text) {
		unsigned int digit;
		if (*text < '0' || *text > '9')
			return -1;
		digit = (unsigned int)(*text - '0');
		if (value > (capacity - digit) / 10U)
			return -1;
		value = value * 10U + digit;
	}
	if (!value)
		return -1;
	*length = value;
	return 0;
}

static int parse_digest(const char *text, unsigned char digest[32])
{
	unsigned int i;
	if (strlen(text) != 64)
		return -1;
	for (i = 0; i < 64; ++i) {
		unsigned int digit;
		if (text[i] >= '0' && text[i] <= '9')
			digit = (unsigned int)(text[i] - '0');
		else if (text[i] >= 'a' && text[i] <= 'f')
			digit = (unsigned int)(text[i] - 'a') + 10;
		else
			return -1;
		if (!(i & 1))
			digest[i / 2] = (unsigned char)(digit << 4);
		else
			digest[i / 2] |= (unsigned char)digit;
	}
	return 0;
}

static int parse_entry(char *line, struct upgrade_entry *entry)
{
	char *tokens[4];
	unsigned int i;
	const struct partition_spec *spec = &upgrade_partitions[entry->partition];
	if (!line)
		return -1;
	tokens[0] = line;
	for (i = 0; i < 3; ++i) {
		char *space = strchr(tokens[i], ' ');
		if (!space || space == tokens[i])
			return -1;
		*space = '\0';
		tokens[i + 1] = space + 1;
	}
	if (strchr(tokens[3], ' ') || strcmp(tokens[0], spec->name) ||
	    !spec->filename || strcmp(tokens[1], spec->filename))
		return -1;
	if (parse_length(tokens[2], spec->size, &entry->length) < 0 ||
	    parse_digest(tokens[3], entry->digest) < 0)
		return -1;
	return 0;
}

static int version_valid(const char *text)
{
	size_t length = strlen(text);
	size_t i;
	if (length < 1 || length > 64)
		return 0;
	for (i = 0; i < length; ++i) {
		unsigned char c = (unsigned char)text[i];
		if (!((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') ||
		      (c >= '0' && c <= '9') || c == '.' || c == '_' || c == '-'))
			return 0;
	}
	return 1;
}

static int parse_header(struct upgrade_package *package, unsigned char *header, int app_only)
{
	unsigned char *padding = memchr(header, 0, UPGRADE_HEADER_SIZE);
	unsigned int i;
	char *cursor = (char *)header;
	char *line;
	int system;
	off_t total = UPGRADE_HEADER_SIZE;
	if (!padding || padding == header || padding[-1] != '\n')
		return upgrade_error("invalid manifest termination");
	for (i = 0; i < UPGRADE_HEADER_SIZE; ++i) {
		if (header + i >= padding) {
			if (header[i])
				return upgrade_error("nonzero manifest padding");
		} else if (header[i] != '\n' && (header[i] < 32 || header[i] > 126)) {
			return upgrade_error("manifest must contain ASCII lines");
		}
	}
	if (expect_line(&cursor, "MEIOU-UPGRADE 1") < 0 ||
	    expect_line(&cursor, "product MEIOU") < 0 ||
	    expect_line(&cursor, "chip AK3760E") < 0 ||
	    expect_line(&cursor, "layout nor16m-v1") < 0)
		return upgrade_error("wrong product, chip, layout or package format");
	line = next_line(&cursor);
	if (line && !strcmp(line, "kind app"))
		system = 0;
	else if (line && !strcmp(line, "kind system"))
		system = 1;
	else
		return upgrade_error("invalid package kind");
	if (app_only && system)
		return upgrade_error("app mode rejects system packages");
	line = next_line(&cursor);
	if (!line || strncmp(line, "version ", 8) || !version_valid(line + 8))
		return upgrade_error("invalid package version");
	package->count = system ? UPGRADE_MAX_FILES : 1;
	if (expect_line(&cursor, system ? "files 6" : "files 1") < 0)
		return upgrade_error("incorrect manifest file count");
	for (i = 0; i < package->count; ++i) {
		struct upgrade_entry *entry = &package->entries[i];
		entry->partition = system ? system_order[i] : PART_APP;
		entry->offset = total;
		if (parse_entry(next_line(&cursor), entry) < 0)
			return upgrade_error("invalid or out-of-order manifest entry %u", i + 1);
		total += entry->length;
	}
	if (expect_line(&cursor, "END") < 0 || *cursor)
		return upgrade_error("extra or missing manifest fields");
	if (total != package->snapshot.st_size)
		return upgrade_error("package size differs from manifest");
	return 0;
}

static uint32_t get_be32(const unsigned char *bytes)
{
	return ((uint32_t)bytes[0] << 24) | ((uint32_t)bytes[1] << 16) |
	       ((uint32_t)bytes[2] << 8) | (uint32_t)bytes[3];
}

static uint32_t get_le32(const unsigned char *bytes)
{
	return ((uint32_t)bytes[3] << 24) | ((uint32_t)bytes[2] << 16) |
	       ((uint32_t)bytes[1] << 8) | (uint32_t)bytes[0];
}

static int image_header_valid(const struct upgrade_entry *entry, const unsigned char *bytes)
{
	uint64_t used;
	switch (entry->partition) {
	case PART_APP:
	case PART_USR:
	case PART_ROOTFS:
		if (entry->length < 96 || memcmp(bytes, "hsqs", 4) ||
		    memcmp(bytes + 28, "\x04\0\0\0", 4))
			return 0;
		used = get_le32(bytes + 40) | ((uint64_t)get_le32(bytes + 44) << 32);
		return used >= 96 && used <= entry->length;
	case PART_KERNEL:
		return entry->length >= 64 && get_be32(bytes) == 0x27051956U &&
		       get_be32(bytes + 12) == entry->length - 64;
	case PART_DTB:
		return entry->length >= 40 && get_be32(bytes) == 0xd00dfeedU &&
		       get_be32(bytes + 4) >= 40 && get_be32(bytes + 4) <= entry->length;
	case PART_LOGO:
		return 1;
	default:
		return 0;
	}
}

int upgrade_package_unchanged(const struct upgrade_package *package)
{
	struct stat now;
	const struct stat *before = &package->snapshot;
	if (fstat(package->fd, &now) < 0)
		return upgrade_error("cannot stat open package: %s", strerror(errno));
	if (now.st_dev != before->st_dev || now.st_ino != before->st_ino ||
	    now.st_size != before->st_size || now.st_mtim.tv_sec != before->st_mtim.tv_sec ||
	    now.st_mtim.tv_nsec != before->st_mtim.tv_nsec ||
	    now.st_ctim.tv_sec != before->st_ctim.tv_sec || now.st_ctim.tv_nsec != before->st_ctim.tv_nsec)
		return upgrade_error("package changed while open");
	return 0;
}

int upgrade_package_open(struct upgrade_package *package, const char *path, int app_only)
{
	unsigned char header[UPGRADE_HEADER_SIZE];
	sha256_context complete;
	unsigned int i;
	package->fd = open(path, O_RDONLY | O_NOFOLLOW | O_NONBLOCK | O_CLOEXEC);
	if (package->fd < 0)
		return upgrade_error("cannot open package: %s", strerror(errno));
	if (fstat(package->fd, &package->snapshot) < 0)
		return upgrade_error("cannot stat package: %s", strerror(errno));
	if (!S_ISREG(package->snapshot.st_mode) || package->snapshot.st_size < UPGRADE_HEADER_SIZE ||
	    package->snapshot.st_size > UPGRADE_MAX_PACKAGE_SIZE)
		return upgrade_error("package is not a bounded regular file");
	if (upgrade_lock(package->fd, 0) < 0)
		return upgrade_error("package is locked: %s", strerror(errno));
	if (upgrade_pread_exact(package->fd, header, sizeof(header), 0) < 0)
		return upgrade_error("cannot read package header: %s", strerror(errno));
	sha256_starts(&complete);
	sha256_update(&complete, header, sizeof(header));
	if (parse_header(package, header, app_only) < 0)
		return -1;
	for (i = 0; i < package->count; ++i) {
		const struct upgrade_entry *entry = &package->entries[i];
		sha256_context partition;
		unsigned char digest[32];
		uint32_t done = 0;
		sha256_starts(&partition);
		while (done < entry->length) {
			uint32_t amount = entry->length - done;
			if (amount > sizeof(upgrade_buffer))
				amount = sizeof(upgrade_buffer);
			if (upgrade_pread_exact(package->fd, upgrade_buffer, amount, entry->offset + done) < 0)
				return upgrade_error("cannot read %s payload: %s",
				                     upgrade_partitions[entry->partition].name, strerror(errno));
			if (!done && !image_header_valid(entry, upgrade_buffer))
				return upgrade_error("invalid %s image header", upgrade_partitions[entry->partition].name);
			sha256_update(&partition, upgrade_buffer, amount);
			sha256_update(&complete, upgrade_buffer, amount);
			done += amount;
		}
		sha256_finish(&partition, digest);
		if (memcmp(digest, entry->digest, sizeof(digest)))
			return upgrade_error("%s payload SHA256 mismatch", upgrade_partitions[entry->partition].name);
	}
	sha256_finish(&complete, package->digest);
	return upgrade_package_unchanged(package);
}
