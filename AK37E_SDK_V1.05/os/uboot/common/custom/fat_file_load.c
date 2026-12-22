/* SPDX-License-Identifier: GPL-2.0+ */
#include <common.h>
#include <fs.h>
#include <fat.h>
#include <libfdt.h>
#include <factory_upgrade.h>

DECLARE_GLOBAL_DATA_PTR;

#define DEFAULT_UPGRADE_DEVICE "spi"
#define TFTP_SERVER_CONFIG "tftpboot.conf"

int do_tftpb(cmd_tbl_t *cmdtp, int flag, int argc, char *const argv[]);

static int load_address(const char *text, ulong *addr)
{
	ulong value = 0;
	int digit;

	if (!text)
		return -1;
	if (text[0] == '0' && (text[1] == 'x' || text[1] == 'X'))
		text += 2;
	if (!*text)
		return -1;
	for (; *text; ++text) {
		if (*text >= '0' && *text <= '9')
			digit = *text - '0';
		else if (*text >= 'a' && *text <= 'f')
			digit = *text - 'a' + 10;
		else if (*text >= 'A' && *text <= 'F')
			digit = *text - 'A' + 10;
		else
			return -1;
		if (value > (0xffffffffUL >> 4))
			return -1;
		value = (value << 4) | digit;
	}
	*addr = value;
	return 0;
}

static int overlaps(ulong a, ulong alen, ulong b, ulong blen)
{
	return a >= b ? a - b < blen : b - a < alen;
}

/* Protect relocated U-Boot, heap/stack and the device tree in use by the board. */
int factory_ram_available(ulong addr, ulong len)
{
	ulong base = CONFIG_SYS_SDRAM_BASE, usable;
	ulong fdt = (ulong)gd->fdt_blob, fdt_size;

	if (!len || gd->ram_size <= CONFIG_SYS_SDRAM_PROTECT_SIZE ||
	    gd->ram_size > ~0UL - base)
		return 0;
	usable = gd->ram_size - CONFIG_SYS_SDRAM_PROTECT_SIZE;
	if (gd->start_addr_sp < base || gd->start_addr_sp - base < CONFIG_STACKSIZE)
		return 0;
	if (gd->start_addr_sp - base - CONFIG_STACKSIZE < usable)
		usable = gd->start_addr_sp - base - CONFIG_STACKSIZE;
	if (addr < base || addr - base >= usable || len > usable - (addr - base))
		return 0;
	if (!fdt || addr + len <= fdt)
		return 1;
	if (fdt < base || fdt - base > gd->ram_size - sizeof(struct fdt_header) ||
	    fdt_check_header(gd->fdt_blob))
		return 0;
	fdt_size = fdt_totalsize(gd->fdt_blob);
	return fdt_size >= sizeof(struct fdt_header) && fdt_size <= gd->ram_size - (fdt - base) &&
	       !overlaps(addr, len, fdt, fdt_size);
}

long factory_load_image(const char *name, const char *address, const unsigned char **data)
{
	long size;
	ulong addr;

	*data = NULL;
	if (fs_set_blk_dev("mmc", "0", FS_TYPE_FAT))
		return 0;
	size = fat_file_size(name);
	if (size < 0)
		return 0;
	if (!size || load_address(address, &addr) ||
	    !factory_ram_available(addr, size) ||
	    overlaps(addr, size, gd->fb_base, FACTORY_FB_BYTES)) {
		puts("SD upgrade: file does not fit the load window\n");
		return -1;
	}
	/* The SDK fs_read() checks the byte count and closes the selected device. */
	if (fs_read(name, addr, 0, size) != size ||
	    fs_set_blk_dev("mmc", "0", FS_TYPE_FAT) || fat_file_size(name) != size) {
		puts("SD upgrade: incomplete file read\n");
		return -1;
	}
	*data = (const unsigned char *)addr;
	return size;
}

static int get_conf_info(char *headr, const char *dest, char *info)
{
    char *enter = NULL;
    while (1)
    {
        headr = strstr(headr, dest);
        if (headr == NULL)
        {
            return 0;
        }

        headr += strlen(dest);
        if (headr)
        {
            enter = strchr(headr, '\n');
            if (enter)
                memcpy(info, headr, enter - headr);
            else
                memcpy(info, headr, strlen(headr));
            return 1;
        }
    }
    return 1;
}

static int tftpboot_service_addr_check(void)
{
    int ret;
    if ((ret = fs_set_blk_dev(DEFAULT_UPGRADE_DEVICE, "0:0", FS_TYPE_FAT)))
        return -1;

    printf("[%s][%d]%d\n", __func__, __LINE__, ret);
    char buf[128] = {0};
    ret = fat_read_file(TFTP_SERVER_CONFIG, buf, 0, sizeof(buf) - 1);
    if (ret < 0)
    {
        printf("** Unable to read config file %s **\n", TFTP_SERVER_CONFIG);
        return -1;
    }

    char serverip[16] = {0};
    char bootfile[32] = {0};
    int is_tftpfile_valid = 0;
    if (get_conf_info(buf, "serverip=", serverip))
    {
        is_tftpfile_valid = 1;
        printf("%s serverip:%s\n", TFTP_SERVER_CONFIG, serverip);
        setenv("serverip", serverip);
    }
    if (get_conf_info(buf, "bootfile=", bootfile))
    {
        is_tftpfile_valid = 1;
        setenv("bootfile", bootfile);
        printf("%s bootfile:%s\n", TFTP_SERVER_CONFIG, bootfile);
    }

    if (is_tftpfile_valid)
    {
        saveenv();
        return 0;
    }
    return -1;
}

loff_t tftpboot_upgrade_check(char **dev, char **part, char **file_name)
{
    if (tftpboot_service_addr_check() == -1)
    {
        // fs_unlink(TFTP_SERVER_CONFIG); /* 删除文件 */
        return 0;
    }
    *dev = DEFAULT_UPGRADE_DEVICE;
    *part = "0:0";
    *file_name = TFTP_SERVER_CONFIG;

    loff_t size = do_tftpb(NULL, 0, 1, 0);
    if (!size)
    {
        char *filesize = getenv("filesize");
        size = simple_strtoul(filesize, NULL, 16);
        printf("do_tftpb:%lld\n", size);
    }
    return size == 1 || size < 0 ? 0 : size;
}
