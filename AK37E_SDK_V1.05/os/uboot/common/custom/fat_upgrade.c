/* SPDX-License-Identifier: GPL-2.0+ */
#include <common.h>
#include <environment.h>
#include <factory_upgrade.h>
#include <spi_flash.h>

DECLARE_GLOBAL_DATA_PTR;

#define PART_COUNT 11
#define HEADER_LIMIT 1024
#define VERSION_KEY "uprade_image_version" /* spelling used by deployed units */
#define VERSION_DIGITS 14
#define END_LINE "# <- this is end of image parttion\n"

static const char default_parts[] = CONFIG_DEFAULT_MTDPARTS;
static const char *const trusted_parts = default_parts + sizeof("mtdparts=") - 1;
static unsigned char verify_buf[CONFIG_ENV_SIZE] __aligned(ARCH_DMA_MINALIGN);

struct cursor {
	const unsigned char *p;
	const unsigned char *end;
};

struct target {
	const unsigned char *name;
	unsigned int name_len;
	u32 offset, size;
};

struct item {
	struct target *part;
	u32 offset, size;
};

struct factory_plan {
	struct target layout[PART_COUNT];
	struct item items[PART_COUNT];
	unsigned int count;
	const unsigned char *payload;
	u32 payload_size;
	int has_env;
	char version[VERSION_DIGITS + 1];
};

static int consume(struct cursor *in, const char *text)
{
	size_t len = strlen(text);
	if ((size_t)(in->end - in->p) < len || memcmp(in->p, text, len))
		return 0;
	in->p += len;
	return 1;
}

static int number(struct cursor *in, unsigned int base, u32 *result)
{
	const unsigned char *start = in->p;
	u32 value = 0, digit;

	while (in->p < in->end) {
		unsigned char c = *in->p;
		if (c >= '0' && c <= '9')
			digit = c - '0';
		else if (base == 16 && c >= 'A' && c <= 'F')
			digit = c - 'A' + 10;
		else if (base == 16 && c >= 'a' && c <= 'f')
			digit = c - 'a' + 10;
		else
			break;
		if (value > (~(u32)0 - digit) / base)
			return 0;
		value = value * base + digit;
		++in->p;
	}
	*result = value;
	return in->p != start;
}

/* Resolve targets exclusively from the board's compiled default partition map. */
static int read_layout(struct factory_plan *plan, const struct spi_flash *flash)
{
	const char *active = getenv("mtdparts");
	struct cursor in;
	unsigned int i;
	u32 previous_end = 0;

	if (!active || strcmp(active, trusted_parts) || !flash->erase_size)
		return 0;
	in.p = (const unsigned char *)trusted_parts;
	in.end = in.p + strlen(trusted_parts);
	if (!consume(&in, "mtdparts=spi0.0:"))
		return 0;
	for (i = 0; i < PART_COUNT; ++i) {
		struct target *part = &plan->layout[i];
		const unsigned char *close;
		u32 kib;
		if ((i && !consume(&in, ",")) || !number(&in, 10, &kib) ||
		    !kib || kib > (~(u32)0 / 1024) || !consume(&in, "K@0x") ||
		    !number(&in, 16, &part->offset) || !consume(&in, "("))
			return 0;
		part->size = kib * 1024;
		if (part->offset < previous_end || part->offset > flash->size ||
		    part->size > flash->size - part->offset ||
		    part->offset % flash->erase_size || part->size % flash->erase_size)
			return 0;
		previous_end = part->offset + part->size;
		close = memchr(in.p, ')', in.end - in.p);
		if (!close || close == in.p)
			return 0;
		part->name = in.p;
		part->name_len = close - in.p;
		in.p = close + 1;
	}
	return in.p == in.end;
}

static int named(const struct target *part, const char *name)
{
	return part->name_len == strlen(name) && !memcmp(part->name, name, part->name_len);
}

enum env_use { INCOMING_ENV, CURRENT_ENV, COMMITTED_ENV };

/* Verify the standard 4096-byte CRC environment without importing or changing it. */
static int check_env(const unsigned char *data, u32 size, const char *version,
		     enum env_use use)
{
	const unsigned char *p, *end, *nul;
	u32 crc;
	int have_layout = 0, have_version = 0, version_matches = 0;

	if (size != CONFIG_ENV_SIZE)
		return 0;
	memcpy(&crc, data, sizeof(crc));
	p = data + sizeof(crc);
	end = data + size;
	if (crc != crc32(0, p, end - p))
		return 0;
	while (p < end && *p) {
		size_t len;
		nul = memchr(p, 0, end - p);
		if (!nul || !memchr(p, '=', nul - p) || *p == '=' ||
		    *p == ' ' || *p == '\t' || *p == '#')
			return 0;
		len = nul - p;
		if (len >= sizeof("mtdparts=") - 1 &&
		    !memcmp(p, "mtdparts=", sizeof("mtdparts=") - 1)) {
			if (have_layout || strcmp((const char *)p + sizeof("mtdparts=") - 1,
						  trusted_parts))
				return 0;
			have_layout = 1;
		}
		if (len >= sizeof(VERSION_KEY "=") - 1 &&
		    !memcmp(p, VERSION_KEY "=", sizeof(VERSION_KEY "=") - 1)) {
			if (have_version || memchr(p, '\\', len))
				return 0;
			have_version = 1;
			version_matches = !strcmp((const char *)p + sizeof(VERSION_KEY "=") - 1,
						  version);
		}
		p = nul + 1;
	}
	/* Incoming ENV/BK must not pre-record completion of this image. */
	if (p == end || !have_layout)
		return 0;
	if (use == INCOMING_ENV)
		return !version_matches;
	return use == CURRENT_ENV || version_matches;
}

static int read_manifest(struct factory_plan *plan, const unsigned char *image, u32 size)
{
	struct cursor in = { image, image + (size < HEADER_LIMIT ? size : HEADER_LIMIT) };
	unsigned int i, j;
	u32 next = 0;

	if (!consume(&in, "#<upgrade_bin_version=") || in.end - in.p < VERSION_DIGITS)
		return 0;
	for (i = 0; i < VERSION_DIGITS; ++i) {
		if (*in.p < '0' || *in.p > '9')
			return 0;
		plan->version[i] = *in.p++;
	}
	plan->version[VERSION_DIGITS] = 0;
	if (!consume(&in, ">\n"))
		return 0;
	while (!consume(&in, END_LINE)) {
		const unsigned char *comma;
		struct item *item;
		if (plan->count == PART_COUNT || !consume(&in, "# File Parttion: "))
			return 0;
		comma = memchr(in.p, ',', in.end - in.p);
		if (!comma)
			return 0;
		for (i = 0; i < PART_COUNT; ++i)
			if (plan->layout[i].name_len == comma - in.p &&
			    !memcmp(in.p, plan->layout[i].name, comma - in.p))
				break;
		if (i == PART_COUNT)
			return 0;
		item = &plan->items[plan->count];
		item->part = &plan->layout[i];
		for (j = 0; j < plan->count; ++j)
			if (plan->items[j].part == item->part)
				return 0;
		in.p = comma;
		if (!consume(&in, ", ") || !number(&in, 10, &item->offset) ||
		    !consume(&in, ", ") || !number(&in, 10, &item->size) ||
		    !consume(&in, "\n") || item->offset != next ||
		    item->size > item->part->size || item->size > size - next)
			return 0;
		/* mkfs.jffs2 emits no data for an empty CONFIG or DATA directory. */
		if (!item->size && !named(item->part, "CONFIG") && !named(item->part, "DATA"))
			return 0;
		next += item->size;
		++plan->count;
	}
	if (!plan->count || next != size - (u32)(in.p - image))
		return 0;
	plan->payload = in.p;
	plan->payload_size = next;
	for (i = 0; i < plan->count; ++i) {
		const struct item *item = &plan->items[i];
		const unsigned char *src = plan->payload + item->offset;
		if (named(item->part, "ENV") || named(item->part, "ENVBK")) {
			if (!check_env(src, item->size, plan->version, INCOMING_ENV))
				return 0;
			if (named(item->part, "ENV"))
				plan->has_env = 1;
		}
	}
	return 1;
}

static void draw_rect(int x, int y, int w, int h, unsigned int color)
{
	unsigned char *row = (unsigned char *)gd->fb_base + (y * 1024 + x) * 3;
	int i, j;
	for (i = 0; i < h; ++i, row += 1024 * 3) {
		unsigned char *pixel = row;
		for (j = 0; j < w; ++j) {
			*pixel++ = color;
			*pixel++ = color >> 8;
			*pixel++ = color >> 16;
		}
	}
}

static int program_item(struct spi_flash *flash, const struct item *item,
			const unsigned char *src)
{
	u32 done = 0;
	if (spi_flash_erase(flash, item->part->offset, item->part->size)) {
		puts("SD upgrade: erase failed\n");
		return -1;
	}
	if (item->size && spi_flash_write(flash, item->part->offset, item->size, src)) {
		puts("SD upgrade: write failed\n");
		return -1;
	}
	while (done < item->part->size) {
		u32 i, compare = 0, len = item->part->size - done;
		if (len > sizeof(verify_buf))
			len = sizeof(verify_buf);
		if (done < item->size) {
			compare = item->size - done;
			if (compare > len)
				compare = len;
		}
		/* A short DMA transfer must not pass using bytes from the previous block. */
		for (i = 0; i < compare; ++i)
			verify_buf[i] = ~src[done + i];
		memset(verify_buf + compare, 0, len - compare);
		if (spi_flash_read(flash, item->part->offset + done, len, verify_buf) ||
		    (compare && memcmp(verify_buf, src + done, compare))) {
			puts("SD upgrade: readback failed\n");
			return -1;
		}
		/* Old JFFS2 nodes beyond the new image must also have been erased. */
		for (i = compare; i < len; ++i) {
			if (verify_buf[i] != 0xff) {
				puts("SD upgrade: partition tail is not erased\n");
				return -1;
			}
		}
		done += len;
	}
	return 0;
}

static int read_primary_env(struct spi_flash *flash, const char *version, enum env_use use)
{
	memset(verify_buf, 0, sizeof(verify_buf));
	return !spi_flash_read(flash, CONFIG_ENV_OFFSET, CONFIG_ENV_SIZE, verify_buf) &&
	       check_env(verify_buf, CONFIG_ENV_SIZE, version, use);
}

static int save_version(struct spi_flash *flash, const struct factory_plan *plan)
{
	const char *active;

	/* Preserve exactly the installed ENV before adding the version, also for APP-only. */
	if (!read_primary_env(flash, plan->version, CURRENT_ENV) ||
	    !env_import((const char *)verify_buf, 0))
		return -1;
	active = getenv("mtdparts");
	if (!active || strcmp(active, trusted_parts) || setenv(VERSION_KEY, plan->version))
		return -1;
	if (saveenv() || !read_primary_env(flash, plan->version, COMMITTED_ENV)) {
		setenv(VERSION_KEY, NULL); /* let an operator retry in this same session */
		return -1;
	}
	return 0;
}

enum factory_upgrade_result factory_sd_upgrade(const char *filename)
{
	const unsigned char *image;
	const char *previous, *address = getenv("loadaddr");
	struct factory_plan plan = { .count = 0 };
	struct spi_flash *flash;
	enum factory_upgrade_result result = FACTORY_REJECTED;
	unsigned int i;
	int display;
	u32 done = 0, bytes_per_pixel;
	long size;

	if (filename && !address)
		address = "0x80008000"; /* legacy sd_upgrade default */
	if (!filename) {
		filename = getenv("bootfile");
		if (!filename)
			filename = "SAT_ANYKA.IMG";
	}
	size = factory_load_image(filename, address, &image);
	if (size <= 0)
		return size ? FACTORY_REJECTED : FACTORY_IDLE;

	flash = spi_flash_probe(CONFIG_SF_DEFAULT_BUS, CONFIG_SF_DEFAULT_CS,
				CONFIG_SF_DEFAULT_SPEED, CONFIG_SF_DEFAULT_MODE);
	if (!flash)
		return FACTORY_REJECTED;
	if (!read_layout(&plan, flash) || !read_manifest(&plan, image, size)) {
		puts("SD upgrade: invalid image or target layout\n");
		goto out;
	}
	previous = getenv(VERSION_KEY);
	if (previous && !strcmp(previous, plan.version)) {
		result = FACTORY_IDLE;
		goto out;
	}
	if (!plan.has_env && !read_primary_env(flash, plan.version, CURRENT_ENV)) {
		puts("SD upgrade: cannot verify existing environment\n");
		goto out;
	}
	display = factory_ram_available(gd->fb_base, FACTORY_FB_BYTES);
	if (display) {
		draw_rect(0, 0, 1024, 600, 0);
		draw_rect(312, 290, 400, 20, 0xffffff);
	}
	bytes_per_pixel = (plan.payload_size + 399) / 400;
	result = FACTORY_RECOVERY; /* even a failed first erase can alter the NOR */
	for (i = 0; i < plan.count; ++i) {
		const struct item *item = &plan.items[i];
		printf("SD upgrade: offset 0x%x, %u bytes\n", item->part->offset, item->size);
		if (program_item(flash, item, plan.payload + item->offset))
			goto out;
		done += item->size;
		if (display && done < plan.payload_size)
			draw_rect(312, 290, done / bytes_per_pixel, 20, 0xff9326);
	}
	if (save_version(flash, &plan)) {
		puts("SD upgrade: could not persist verified version\n");
		goto out;
	}
	if (display)
		draw_rect(312, 290, 400, 20, 0xff9326);
	result = FACTORY_UPDATED;
out:
	spi_flash_free(flash);
	if (result == FACTORY_UPDATED) {
		mdelay(3000);
		do_reset(NULL, 0, 0, NULL);
	}
	return result;
}

static int do_fat_upgrade(cmd_tbl_t *cmdtp, int flag, int argc, char *const argv[])
{
	enum factory_upgrade_result result = factory_sd_upgrade(NULL);
	return result == FACTORY_IDLE || result == FACTORY_UPDATED ? CMD_RET_SUCCESS : CMD_RET_FAILURE;
}

U_BOOT_CMD(fat_upgrade, 1, 0, do_fat_upgrade,
	   "upgrade SPI NOR from a factory IMG on the SD card", "");
