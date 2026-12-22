/* Linux host substitutes for the board's FAT, SPI, environment and LCD. */
#ifndef FACTORY_SD_HOST_H
#define FACTORY_SD_HOST_H
#include <stdint.h>
#include <stddef.h>
#include <stdlib.h>
#include <stdio.h>
#include <string.h>
#include <sys/types.h>
#include <anycloud_ak37e.h>
#define loff_t long long /* the board ABI uses long long for file offsets */
typedef unsigned int u32;
typedef unsigned char u8;
typedef unsigned long ulong;
typedef int cmd_tbl_t;
struct global_data {
	unsigned long ram_size, fb_base, start_addr_sp;
	void *fdt_blob;
};
struct fdt_header { unsigned char header[40]; };
int fdt_check_header(const void *fdt);
unsigned fdt_totalsize(const void *fdt);
struct spi_flash { unsigned size, erase_size; };
extern struct global_data *gd;
#define DECLARE_GLOBAL_DATA_PTR
#define ARRAY_SIZE(a) (sizeof(a) / sizeof((a)[0]))
#define ARCH_DMA_MINALIGN 64
#define __aligned(a) __attribute__((aligned(a)))
#define FS_TYPE_FAT 1
#define SPI_MODE_0 0
#define CMD_RET_FAILURE 1
#define CMD_RET_SUCCESS 0
#define ENV_SIZE (CONFIG_ENV_SIZE - 4)
#define U_BOOT_CMD(name, max, repeat, fn, ...) \
	int test_##name(void) { return fn(NULL, 0, 1, NULL); }
#define setenv host_setenv
#define getenv host_getenv
#define crc32 host_crc32
char *host_getenv(const char *);
int host_setenv(const char *, const char *);
unsigned long getenv_ulong(const char *, int, unsigned long);
unsigned long simple_strtoul(const char *, char **, unsigned int);
int fs_set_blk_dev(const char *, const char *, int);
int fat_read_file(const char *, void *, int, int);
long fat_file_size(const char *);
int fs_read(const char *, ulong, int, int);
int env_import(const char *, int);
int saveenv(void);
void env_relocate_spec(void);
int do_tftpb(cmd_tbl_t *, int, int, char *const []);
int do_load(cmd_tbl_t *, int, int, char *const [], int);
int run_command(const char *, int);
int do_reset(cmd_tbl_t *, int, int, char *const []);
void mdelay(unsigned long);
struct spi_flash *spi_flash_probe(unsigned, unsigned, unsigned, unsigned);
void spi_flash_free(struct spi_flash *);
int spi_flash_read(struct spi_flash *, u32, size_t, void *);
int spi_flash_write(struct spi_flash *, u32, size_t, const void *);
int spi_flash_erase(struct spi_flash *, u32, size_t);
uint32_t host_crc32(uint32_t, const unsigned char *, size_t);
#endif
