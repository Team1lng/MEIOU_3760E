#define _GNU_SOURCE
#include <sys/mman.h>
#include <zlib.h>
#include "factory_sd_host.h"
#ifdef HAVE_FACTORY_RESULT
#include <factory_upgrade.h>
#endif

static const char *scenario;
static struct global_data board;
struct global_data *gd = &board;
static struct spi_flash flash = { 0x1000000, 4096 };
static unsigned char *storage, *image;
static int image_size, stats, loads, probes, erases, writes, reads, max_read;
static int imports, saves, resets, marker_sets, payload_reads, persistent_config;
static char version[64];
static char actual_name[256], operations[2048], write_crc[1024];
static const char *trusted_layout = CONFIG_DEFAULT_MTDPARTS + sizeof("mtdparts=") - 1;

int fdt_check_header(const void *fdt) { (void)fdt; return 0; }
unsigned fdt_totalsize(const void *fdt) { (void)fdt; return 76 * 1024; }

static int mode(const char *value) { return !strcmp(scenario, value); }

char *host_getenv(const char *name)
{
	if (!strcmp(name, "loadaddr")) {
		if (mode("absent-loadaddr")) return NULL;
		if (mode("high-valid-ram")) return "0x82008000";
		if (mode("low-ram")) return "0x7ffff000";
		if (mode("top-ram")) return "0x82fffff8";
		if (mode("lcd-ram")) {
			static char address[2 * sizeof(ulong) + 1];
			snprintf(address, sizeof(address), "%lx", gd->fb_base - 8);
			return address;
		}
		if (mode("dtb-ram")) return "0x812ffff8";
		if (mode("wrap-ram")) return "10080008000";
		return "0x80008000";
	}
	if (!strcmp(name, "bootfile")) return "SAT_ANYKA_3760E.IMG";
	if (!strcmp(name, "mtdparts"))
		return (char *)(mode("other-layout") ? "mtdparts=spi0.0:4K@0x0(ENV)" : trusted_layout);
	if (!strcmp(name, "uprade_image_version")) return *version ? version : NULL;
	return NULL;
}

unsigned long getenv_ulong(const char *name, int base, unsigned long fallback)
{
	if (!strcmp(name, "lcdloadaddr")) return gd->fb_base;
	return host_getenv(name) ? strtoul(host_getenv(name), NULL, base) : fallback;
}
unsigned long simple_strtoul(const char *s, char **end, unsigned int base)
{
	return strtoul(s, end, base);
}
int host_setenv(const char *name, const char *value)
{
	if (!strcmp(name, "uprade_image_version")) {
		if (value) ++marker_sets;
		if (mode("set-fail") && value) return 1;
		snprintf(version, sizeof(version), "%s", value ? value : "");
	}
	return 0;
}
uint32_t host_crc32(uint32_t crc, const unsigned char *p, size_t len)
{
	return (uint32_t)crc32_z(crc, p, len);
}
int fs_set_blk_dev(const char *dev, const char *part, int type)
{
	(void)part; (void)type;
	return strcmp(dev, "mmc") || mode("no-card");
}
long fat_file_size(const char *name)
{
	snprintf(actual_name, sizeof(actual_name), "%s", name);
	++stats;
	if (mode("no-file")) return -1;
	if (mode("grew") && stats > 1) return image_size + 1;
	if (mode("huge")) return 0x60000000;
	return image_size;
}
int fs_read(const char *name, ulong addr, int offset, int len)
{
	(void)name; (void)offset;
	++loads;
	if (mode("load-fail")) return -1;
	if (mode("short")) --len;
	if (len > image_size) len = image_size;
	memcpy((void *)addr, image, len);
	return len;
}
int fat_read_file(const char *name, void *buf, int offset, int len)
{
	return buf ? fs_read(name, (ulong)buf, offset, len) : (int)fat_file_size(name);
}
struct spi_flash *spi_flash_probe(unsigned bus, unsigned cs, unsigned hz, unsigned spi_mode)
{
	(void)bus; (void)cs; (void)hz; (void)spi_mode;
	++probes;
	return mode("probe-fail") ? NULL : &flash;
}
void spi_flash_free(struct spi_flash *device) { (void)device; }

int spi_flash_erase(struct spi_flash *device, u32 offset, size_t len)
{
	++erases;
	if (offset > device->size || len > device->size - offset) abort();
	snprintf(operations + strlen(operations), sizeof(operations) - strlen(operations),
		 " %x/%zx", offset, len);
	if (mode("erase-fail") || (mode("second-erase-fail") && erases == 2)) return 1;
	memset(storage + offset, 0xff, len);
	if (mode("uncleared-tail")) storage[offset + len - 1] = 0;
	return 0;
}
int spi_flash_write(struct spi_flash *device, u32 offset, size_t len, const void *data)
{
	++writes;
	if (offset > device->size || len > device->size - offset) abort();
	if (mode("write-fail")) return -1;
	memcpy(storage + offset, data, len);
	snprintf(write_crc + strlen(write_crc), sizeof(write_crc) - strlen(write_crc),
		 " %x/%zx/%08x", offset, len, host_crc32(0, storage + offset, len));
	return 0;
}
int spi_flash_read(struct spi_flash *device, u32 offset, size_t len, void *data)
{
	++reads;
	if (offset > device->size || len > device->size - offset) abort();
	if ((int)len > max_read) max_read = len;
	if (offset == CONFIG_ENV_OFFSET && !saves &&
	    (mode("base-read-fail") || (mode("base-reread-fail") && writes))) return -1;
	if (erases && !saves && offset != CONFIG_ENV_OFFSET) {
		++payload_reads;
		if (mode("read-fail") || (mode("second-read-fail") && payload_reads == 2)) return -1;
		if (mode("missing-transfer") && payload_reads == 2) return 0;
	}
	memcpy(data, storage + offset, len);
	if ((mode("mismatch") && erases && !saves) || (mode("saved-mismatch") && saves))
		((unsigned char *)data)[0] ^= 1;
	return 0;
}
static int imported;
int env_import(const char *buf, int check)
{
	const char *p = buf + 4;
	(void)check;
	++imports;
	while (*p) {
		if (!strcmp(p, "env_platform=anycloud_ak37e_nor_60e")) imported = 1;
		if (!strcmp(p, "factory_id=device-local")) persistent_config = 1;
		p += strlen(p) + 1;
	}
	return !mode("import-fail");
}
static void store_environment(int keep_id, const char *saved_version)
{
	unsigned char *p = storage + CONFIG_ENV_OFFSET, *entry = p + 4;
	uint32_t crc;
	memset(p, 0, CONFIG_ENV_SIZE);
	entry += sprintf((char *)entry, "mtdparts=%s", trusted_layout) + 1;
	if (keep_id)
		entry += sprintf((char *)entry, "factory_id=device-local") + 1;
	if (saved_version)
		sprintf((char *)entry, "uprade_image_version=%s", saved_version);
	crc = host_crc32(0, p + 4, ENV_SIZE);
	memcpy(p, &crc, 4);
}
int saveenv(void)
{
	++saves;
	if (mode("save-fail")) return 1;
	store_environment(persistent_config, version);
	return 0;
}
void mdelay(unsigned long ms) { (void)ms; }
int do_reset(cmd_tbl_t *cmd, int flags, int argc, char *const argv[])
{
	(void)cmd; (void)flags; (void)argc; (void)argv;
	++resets; return 0;
}

/* These wrappers also let the same erase-fault case run against the original SDK. */
void env_relocate_spec(void) {}
int do_load(cmd_tbl_t *cmd, int flags, int argc, char *const argv[], int type)
{
	(void)cmd; (void)flags; (void)argc; (void)type;
	return fs_read(argv[4], strtoul(argv[3], NULL, 16), 0, strtoul(argv[5], NULL, 16)) <= 0;
}
int do_tftpb(cmd_tbl_t *cmd, int flags, int argc, char *const argv[]) { return 1; }
int run_command(const char *cmd, int flags)
{
	unsigned long a, o, n;
	(void)flags;
	if (!strcmp(cmd, "reset")) return do_reset(NULL, 0, 0, NULL);
	if (sscanf(cmd, "sf erase %lx %lx", &o, &n) == 2)
		return spi_flash_erase(&flash, o, n);
	if (sscanf(cmd, "sf write %lx %lx %lx", &a, &o, &n) == 3)
		return spi_flash_write(&flash, o, n, (const void *)a);
	return 0;
}
int test_sd_upgrade(void);
int test_fat_upgrade(void);

int main(int argc, char **argv)
{
	FILE *input;
	int rc;
	if (argc != 4) return 2;
	scenario = argv[2];
	gd->ram_size = 64ul << 20;
	gd->start_addr_sp = 0x83700000;
	gd->fb_base = 0x82200000;
	gd->fdt_blob = (void *)0x81300000;
	if (mmap((void *)0x80000000, gd->ram_size, PROT_READ | PROT_WRITE,
		 MAP_FIXED_NOREPLACE | MAP_PRIVATE | MAP_ANONYMOUS, -1, 0) == MAP_FAILED)
		return 3;
	if (mode("small-flash")) flash.size /= 2;
	if (mode("coarse-erase")) flash.erase_size = 65536;
	storage = calloc(1, flash.size);
	if (storage) store_environment(1, NULL);
	input = fopen(argv[1], "rb");
	if (!storage || !input || fseek(input, 0, SEEK_END)) return 4;
	image_size = ftell(input);
	rewind(input);
	image = malloc(image_size ? image_size : 1);
	if (!image || fread(image, 1, image_size, input) != (size_t)image_size) return 5;
	fclose(input);
	if (mode("same")) strcpy(version, "20261127081034");
	if (mode("prefix")) strcpy(version, "202611270810340");
	#ifdef HAVE_FACTORY_RESULT
	if (!strcmp(argv[3], "boot")) {
		enum factory_upgrade_result result = factory_sd_upgrade(NULL);
		printf("AUTOBOOT %d\n", factory_allows_autoboot(result));
		rc = result;
	} else
#endif
		rc = !strcmp(argv[3], "sd") ? test_sd_upgrade() : test_fat_upgrade();
	printf("RESULT %d %d %d %d %d %d %d %d %d %d %d %d %d %s\n",
		rc, stats, loads, probes, erases, writes, reads, max_read, imports,
		imported, marker_sets, saves, resets, *actual_name ? actual_name : "-");
	printf("WRITE_CRC%s\n", write_crc);
	printf("KEPT_CONFIG %d\n", persistent_config);
	printf("ERASES%s\n", operations);
	free(image); free(storage);
	return 0;
}
