"""Run the SDK FAT reader against a normal memory-backed FAT16 directory."""
import os
from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest

SDK = Path(os.environ.get("FACTORY_SD_SDK", Path(__file__).resolve().parents[1]))
UBOOT = Path(os.environ.get("FACTORY_SD_UBOOT", SDK / "os/uboot"))

PLATFORM = r"""
#pragma once
#include <ctype.h>
#include <stdint.h>
#include <stdio.h>
#include <malloc.h>
#include <stdlib.h>
#include <string.h>
typedef uint8_t __u8;
typedef uint16_t __u16;
typedef uint32_t __u32;
typedef unsigned long lbaint_t;
typedef struct {
    int dev;
    unsigned long blksz, lba;
    lbaint_t (*block_read)(int, lbaint_t, lbaint_t, void *);
} block_dev_desc_t;
typedef struct {
    lbaint_t start, size, blksz;
    char name[32], type[32];
    int bootable;
} disk_partition_t;
int get_partition_info(block_dev_desc_t *, int, disk_partition_t *);
#define debug(...) ((void)0)
#define min(a,b) ((a) < (b) ? (a) : (b))
#define ARCH_DMA_MINALIGN 64
#define __aligned(n) __attribute__((aligned(n)))
#define ALLOC_CACHE_ALIGN_BUFFER(t, name, n) t name[n] __aligned(ARCH_DMA_MINALIGN)
"""

DEVICE = r"""
#include <common.h>
#include <fat.h>
enum { SECTORS = 8192, FAT_SECTORS = 32, ROOT = 1 + 2 * FAT_SECTORS, DATA = ROOT + 2 };
static unsigned char disk[SECTORS][512];
static int short_directory;
static lbaint_t read_blocks(int dev, lbaint_t sector, lbaint_t count, void *buf)
{
    (void)dev;
    if (sector > SECTORS || count > SECTORS - sector) return 0;
    if (short_directory && sector == ROOT) return 0;
    memcpy(buf, disk[sector], count * 512);
    return count;
}
int main(void)
{
    unsigned char buf[512] __aligned(64);
    block_dev_desc_t dev = {0, 512, SECTORS, read_blocks};
    disk_partition_t part = {.start = 0, .size = SECTORS, .blksz = 512};
    unsigned char *boot = disk[0], *file = disk[ROOT];
    boot[0] = 0xeb; boot[1] = 0x3c; boot[2] = 0x90;
    memcpy(boot + 3, "MSDOS5.0", 8);
    boot[12] = 2;               /* sectors are 512 bytes */
    boot[13] = boot[14] = 1;
    boot[16] = 2; boot[17] = 32; /* two FATs and two root directory sectors */
    boot[20] = SECTORS >> 8; boot[21] = 0xf8; boot[22] = FAT_SECTORS;
    boot[24] = 32; boot[26] = 64; boot[36] = 0x80; boot[38] = 0x29;
    memcpy(boot + 43, "NO NAME    FAT16   ", 19);
    memcpy(disk[1], "\xf8\xff\xff\xff\xff\xff", 6); /* cluster 2 is end-of-chain */
    memcpy(disk[1 + FAT_SECTORS], disk[1], 512);
    boot[510] = 0x55; boot[511] = 0xaa;
    memcpy(file, "DEMO    IMG", 11);
    file[26] = 2; file[28] = 20;
    memcpy(disk[DATA], "factory sample bytes", 20);
    if (fat_set_blk_dev(&dev, &part) ||
        file_fat_read_at("demo.img", 0, buf, sizeof(buf)) != 20 ||
        memcmp(buf, disk[DATA], 20)) return 1;
    short_directory = 1;
    /* The previous valid directory remains in FAT's static DMA buffer. */
    if (file_fat_read_at("demo.img", 0, NULL, 0) >= 0) {
        puts("short directory read unexpectedly accepted");
        return 2;
    }
    return 0;
}
"""


class FatReads(unittest.TestCase):
    def test_short_directory_read_cannot_reuse_previous_metadata(self):
        with tempfile.TemporaryDirectory(prefix="meiou-fat-reader-") as temp:
            t = Path(temp)
            (t / "common.h").write_text(PLATFORM)
            for name in ("config.h", "exports.h", "asm/byteorder.h", "part.h",
                         "linux/compiler.h", "linux/ctype.h"):
                (t / name).parent.mkdir(exist_ok=True)
                (t / name).write_text('#include <common.h>\n')
            shutil.copy(UBOOT / "include/fat.h", t)
            (t / "device.c").write_text(DEVICE)
            subprocess.run(["cc", "-std=gnu99", "-O1", "-ffunction-sections",
                            "-Wl,--gc-sections", "-I", str(t),
                            str(UBOOT / "fs/fat/fat.c"), str(t / "device.c"),
                            "-o", str(t / "fat")], check=True)
            p = subprocess.run([str(t / "fat")], capture_output=True, text=True, timeout=5)
            self.assertEqual(p.returncode, 0, p.stdout + p.stderr)


if __name__ == "__main__":
    unittest.main()
