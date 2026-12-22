#!/usr/bin/env python3
"""Check the compiled MEIOU/SAT device trees and generated kernel config."""

from pathlib import Path
import shutil
import subprocess
import tempfile
import unittest


SDK = Path(__file__).resolve().parents[1]
KERNEL = SDK / "os/kernel"
MIB = 1024 * 1024
PAGE_SIZE = 4096
BOARDS = (
    "EVB_CBDM_AK3760E_V1.0.1.dts",
    "EVB_CBDM_AK3760E_SAT_V1.0.1.dts",
)


def run(*args):
    result = subprocess.run(
        [str(arg) for arg in args], capture_output=True, text=True, timeout=120
    )
    if result.returncode:
        raise AssertionError(
            "Command failed: " + " ".join(map(str, args)) + "\n"
            + result.stdout + result.stderr
        )
    return result.stdout


def cells(dtb, node, prop):
    return [int(value, 16) for value in run("fdtget", "-t", "x", dtb, node, prop).split()]


def string(dtb, node, prop):
    return run("fdtget", "-t", "s", dtb, node, prop).strip()


def symbol(dtb, name):
    return string(dtb, "/__symbols__", name)


def config_values(path):
    return dict(
        line.split("=", 1) for line in path.read_text().splitlines()
        if line.startswith("CONFIG_") and "=" in line
    )


class MemoryLayout(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        for tool in ("gcc", "dtc", "fdtget", "make"):
            if not shutil.which(tool):
                raise AssertionError("Required validation tool is missing: " + tool)
        cls.temp = tempfile.TemporaryDirectory(prefix="meiou-memory-test-")
        cls.addClassCleanup(cls.temp.cleanup)
        root = Path(cls.temp.name)
        output = root / "kernel"
        output.mkdir()
        run(
            "make", "-s", "-C", KERNEL, "O=" + str(output), "ARCH=arm",
            "anycloud_ak37e_mini_defconfig",
        )
        cls.config = config_values(output / ".config")
        cls.trees = {}
        for board in BOARDS:
            preprocessed = run(
                "gcc", "-E", "-P", "-nostdinc", "-undef", "-D__DTS__",
                "-x", "assembler-with-cpp", "-I", KERNEL / "arch/arm/boot/dts",
                "-I", KERNEL / "include", SDK / "bridge" / board,
            )
            source = root / board
            source.write_text(preprocessed)
            dtb = source.with_suffix(".dtb")
            # Symbols locate the existing labels without hard-coding unit addresses.
            run("dtc", "-@", "-I", "dts", "-O", "dtb", "-o", dtb, source)
            cls.trees[board] = dtb

    def test_product_ion_and_cma_match_the_selected_16_plus_8_mib_layout(self):
        for board, dtb in self.trees.items():
            with self.subTest(board=board):
                self.assertEqual(cells(dtb, symbol(dtb, "dma_reserved"), "reg"),
                                 [0x81400000, 16 * MIB])
                self.assertEqual(cells(dtb, symbol(dtb, "cma_reserved"), "reg"),
                                 [0x82400000, 8 * MIB])

    def test_uboot_logo_frame_fits_inside_ion_until_linux_takes_over(self):
        image = (SDK / "upgrade/platform/env_ak3760e_nor.img").read_bytes()
        entries = image[4:].split(b"\0\0", 1)[0].split(b"\0")
        env = dict(entry.split(b"=", 1) for entry in entries)
        logo_base = int(env[b"lcdloadaddr"], 16)
        for board, dtb in self.trees.items():
            with self.subTest(board=board):
                lcd = symbol(dtb, "lcdc")
                width = cells(dtb, lcd, "lcd-logo-width")[0]
                height = cells(dtb, lcd, "lcd-logo-height")[0]
                ion_base, ion_size = cells(dtb, symbol(dtb, "dma_reserved"), "reg")
                # The U-Boot SJPG decoder writes one packed RGB888 frame.
                self.assertGreaterEqual(logo_base, ion_base)
                self.assertLessEqual(logo_base + width * height * 3, ion_base + ion_size)

    def test_reserved_regions_are_disjoint_and_inside_64_mib_ram(self):
        for board, dtb in self.trees.items():
            with self.subTest(board=board):
                ram_base, ram_size = cells(dtb, "/memory", "reg")
                self.assertEqual([ram_base, ram_size], [0x80000000, 64 * MIB])
                regions = sorted(
                    cells(dtb, symbol(dtb, label), "reg")
                    for label in ("dma_reserved", "cma_reserved")
                )
                for base, size in regions:
                    self.assertGreater(size, 0)
                    self.assertGreaterEqual(base, ram_base)
                    self.assertLessEqual(base + size, ram_base + ram_size)
                self.assertLessEqual(regions[0][0] + regions[0][1], regions[1][0])

    def test_cma_obeys_the_kernel_region_alignment(self):
        # ARM926 uses 4KiB pages; this config has no huge-page pageblocks.
        self.assertNotEqual(self.config.get("CONFIG_HUGETLB_PAGE"), "y")
        alignment = PAGE_SIZE << (int(self.config["CONFIG_FORCE_MAX_ZONEORDER"]) - 1)
        for board, dtb in self.trees.items():
            with self.subTest(board=board):
                base, size = cells(dtb, symbol(dtb, "cma_reserved"), "reg")
                self.assertEqual(base % alignment, 0)
                self.assertEqual(size % alignment, 0)

    def test_default_cma_capacity_matches_the_compiled_device_tree(self):
        self.assertEqual(self.config["CONFIG_DMA_CMA"], "y")
        self.assertEqual(self.config["CONFIG_CMA_SIZE_SEL_MBYTES"], "y")
        fallback = int(self.config["CONFIG_CMA_SIZE_MBYTES"]) * MIB
        for board, dtb in self.trees.items():
            with self.subTest(board=board):
                node = symbol(dtb, "cma_reserved")
                self.assertEqual(fallback, cells(dtb, node, "reg")[1])
                self.assertEqual(string(dtb, node, "compatible"), "shared-dma-pool")
                props = run("fdtget", "-p", dtb, node).splitlines()
                self.assertIn("linux,cma-default", props)
                self.assertIn("reusable", props)
                self.assertNotIn("no-map", props)

    def test_cma_has_room_for_double_and_default_shadow_framebuffers(self):
        allocation_alignment = PAGE_SIZE << int(self.config["CONFIG_CMA_ALIGNMENT"])
        # arch/arm/mm/dma-mapping.c reserves this before device probes.
        atomic_pool_size = 256 * 1024
        for board, dtb in self.trees.items():
            with self.subTest(board=board):
                lcd = symbol(dtb, "lcdc")
                width = cells(dtb, lcd, "lcd-logo-width")[0]
                height = cells(dtb, lcd, "lcd-logo-height")[0]
                buffers = cells(dtb, lcd, "lcd-fb-type")[0] + 1
                capacity = cells(dtb, symbol(dtb, "cma_reserved"), "reg")[1]
                fmt0 = cells(dtb, lcd, "lcd-logo-fmt0")[0]
                fmt1 = cells(dtb, lcd, "lcd-logo-fmt1")[0]
                bpp = 4 if fmt1 else (3 if fmt0 else 2)
                # Budget the actual display format after the atomic pool.
                # 64KiB per allocation bounds the current driver padding;
                # each framebuffer starts on a 1MiB-aligned address.
                main = width * height * bpp * buffers + 64 * 1024
                shadow = width * height * bpp + 64 * 1024
                main_start = ((atomic_pool_size + allocation_alignment - 1)
                              // allocation_alignment * allocation_alignment)
                shadow_start = ((main_start + main + allocation_alignment - 1)
                                // allocation_alignment * allocation_alignment)
                needed = shadow_start + ((shadow + PAGE_SIZE - 1)
                                         // PAGE_SIZE * PAGE_SIZE)
                self.assertGreaterEqual(capacity, needed)

    def test_ion_carveout_has_the_same_range_as_dma_reserved(self):
        for board, dtb in self.trees.items():
            with self.subTest(board=board):
                dma = symbol(dtb, "dma_reserved")
                heap = symbol(dtb, "dma_reserved_heap")
                base, size = cells(dtb, dma, "reg")
                self.assertEqual(cells(dtb, dma, "size"), [size])
                self.assertEqual(cells(dtb, heap, "base-address"), [base])
                self.assertEqual(cells(dtb, heap, "size"), [size])
                self.assertEqual(cells(dtb, heap, "ion-type"), [1])
                self.assertEqual(cells(dtb, "/ion", "memory-region"),
                                 cells(dtb, dma, "phandle"))
                props = run("fdtget", "-p", dtb, dma).splitlines()
                self.assertNotIn("reusable", props)
                self.assertNotIn("linux,cma-default", props)

    def test_upgrade_ramdisk_keeps_using_the_dma_region(self):
        for board, dtb in self.trees.items():
            with self.subTest(board=board):
                self.assertEqual(
                    cells(dtb, symbol(dtb, "ramdisk"), "memory-region"),
                    cells(dtb, symbol(dtb, "dma_reserved"), "phandle"),
                )

    def test_existing_24_bit_display_and_double_buffer_mode_are_preserved(self):
        for board, dtb in self.trees.items():
            with self.subTest(board=board):
                lcd = symbol(dtb, "lcdc")
                for prop, value in (
                    ("lcd-logo-width", 1024), ("lcd-logo-height", 600),
                    ("lcd-logo-fmt0", 1), ("lcd-logo-fmt1", 0), ("lcd-fb-type", 1),
                ):
                    self.assertEqual(cells(dtb, lcd, prop), [value])
                for label in ("adt07029bm30_7_TN", "adt07029bm30_7_IPS",
                              "MIPI_8INCH_IPS_1024x600", "adt07029bm30_10_IPS"):
                    panel = symbol(dtb, label)
                    if board == BOARDS[0]:
                        enabled = label == "adt07029bm30_7_IPS"
                    else:
                        enabled = label != "adt07029bm30_10_IPS"
                    expected_status = "okay" if enabled else "disable"
                    self.assertEqual(string(dtb, panel, "status"), expected_status)
                    self.assertEqual(cells(dtb, panel, "panel-width"), [1024])
                    self.assertEqual(cells(dtb, panel, "panel-height"), [600])

    def test_boot_memory_arguments_remain_64_mib(self):
        for board, dtb in self.trees.items():
            with self.subTest(board=board):
                args = string(dtb, "/chosen", "bootargs").split()
                self.assertIn("mem=64M", args)
                self.assertIn("memsize=64M", args)


if __name__ == "__main__":
    unittest.main(verbosity=2)
