"""Exercise the board upgrade commands on Linux with memory-backed FAT and NOR."""
import os
from pathlib import Path
import shutil
import struct
import subprocess
import tempfile
import unittest
import zlib

HERE = Path(__file__).resolve().parent
SDK = Path(os.environ.get("FACTORY_SD_SDK", HERE.parent))
UBOOT = Path(os.environ.get("FACTORY_SD_UBOOT", SDK / "os/uboot"))
VERSION = b"20261127081034"
END = b"# <- this is end of image parttion\n"
KEYS = "rc stats loads probes erases writes reads max_read imports imported marker_sets saves resets".split()


def image(entries, payload, version=VERSION):
    header = b"#<upgrade_bin_version=" + version + b">\n"
    return header + b"".join(b"# File Parttion: %s, %s, %s\n" % entry
                             for entry in entries) + END + payload


def file_of(*parts):
    entries, payload = [], b""
    for name, data in parts:
        entries.append((name.encode(), str(len(payload)).encode(), str(len(data)).encode()))
        payload += data
    return image(entries, payload)


class FactoryUpgrade(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.temp = tempfile.TemporaryDirectory(prefix="meiou-factory-sd-")
        cls.addClassCleanup(cls.temp.cleanup)
        cls.work = Path(cls.temp.name)
        for header in ("common.h", "fs.h", "fat.h", "spi_flash.h", "environment.h", "libfdt.h"):
            (cls.work / header).write_text('#include "factory_sd_host.h"\n')
        switches = []
        if (UBOOT / "include/factory_upgrade.h").exists():
            switches.extend(["-DHAVE_FACTORY_RESULT", "-Werror"])
            shutil.copy(UBOOT / "include/factory_upgrade.h", cls.work)
        cls.exe = cls.work / "upgrade"
        sources = ["common/custom/fat_file_load.c", "common/custom/fat_upgrade.c",
                   "common/cmd_sd_upgrade.c"]
        subprocess.run(["cc", "-std=gnu99", "-g", "-O1", *switches, "-I", str(cls.work),
                        "-I", str(HERE), "-I", str(SDK / "os/uboot/include/configs"),
                        *(str(UBOOT / path) for path in sources),
                        str(HERE / "factory_sd_host.c"), "-lz", "-o", str(cls.exe)], check=True)

    def run_board(self, data, mode="ok", command="fat"):
        path = self.work / "input.IMG"
        path.write_bytes(data)
        p = subprocess.run([str(self.exe), str(path), mode, command], text=True,
                           capture_output=True, timeout=15, check=True)
        lines = p.stdout.splitlines()
        values = next(line for line in lines if line.startswith("RESULT ")).split()[1:]
        result = dict(zip(KEYS, map(int, values[:-1])))
        result["name"] = values[-1]
        result["kept"] = int(next(line for line in lines if line.startswith("KEPT_CONFIG ")).split()[1])
        result["targets"] = lines[-1].split()[1:]
        result["write_crc"] = next(line for line in lines if line.startswith("WRITE_CRC")).split()[1:]
        if command == "boot":
            result["autoboot"] = int(next(line for line in lines if line.startswith("AUTOBOOT ")).split()[1])
        return result

    def test_erase_failure_stops_before_writing_or_resetting(self):
        r = self.run_board(file_of(("APP", b"sample")), "erase-fail")
        self.assertEqual((r["erases"], r["writes"], r["marker_sets"], r["saves"], r["resets"]),
                         (1, 0, 0, 0, 0))
        self.assertNotEqual(r["rc"], 0)

    def test_factory_image_writes_all_eleven_partitions(self):
        package = (SDK / "SAT_ANYKA_3760E.IMG").read_bytes()
        r = self.run_board(package)
        self.assertEqual(r["targets"], [
            "0/7d000", "7d000/1000", "7e000/1000", "7f000/13000", "92000/1a9000",
            "23b000/32000", "26d000/271000", "529000/320000", "4de000/4b000",
            "849000/4e2000", "d2b000/2d5000"])
        self.assertEqual((r["writes"], r["imports"], r["imported"], r["saves"], r["resets"]),
                         (11, 1, 1, 1, 1))
        header, body = package.split(END, 1)
        checks = []
        for target, line in zip(r["targets"], header.splitlines()[1:]):
            _, source, size = line.rsplit(b", ", 2)
            source, size = int(source), int(size)
            checks.append(f"{target.split('/')[0]}/{size:x}/{zlib.crc32(body[source:source + size]):08x}")
        self.assertEqual(r["write_crc"], checks)
        self.assertGreater(r["reads"], 11)
        self.assertLessEqual(r["max_read"], 8192)

    def test_partial_factory_commands_and_exact_version(self):
        data = file_of(("APP", bytes(range(256)) * 50), ("CONFIG", b"cfg"), ("DATA", b"d"))
        for command, name in (("fat", "SAT_ANYKA_3760E.IMG"), ("sd", "SAT_ANYKA.IMG")):
            with self.subTest(command=command):
                r = self.run_board(data, "prefix", command)
                self.assertEqual((r["targets"], r["writes"], r["saves"], r["resets"], r["name"]),
                                 (["849000/4e2000", "4de000/4b000", "d2b000/2d5000"],
                                  3, 1, 1, name))
                self.assertGreater(r["reads"], 3)
        r = self.run_board(data, "same")
        self.assertEqual((r["rc"], r["erases"], r["resets"]), (0, 0, 0))

    def test_manual_default_load_address_and_free_upper_window(self):
        data = file_of(("DATA", b"sample"))
        manual = self.run_board(data, "absent-loadaddr", "sd")
        self.assertEqual((manual["writes"], manual["resets"]), (1, 1))
        automatic = self.run_board(data, "absent-loadaddr")
        self.assertEqual((automatic["writes"], automatic["resets"]), (0, 0))
        higher = self.run_board(data, "high-valid-ram")
        self.assertEqual((higher["writes"], higher["resets"]), (1, 1))

    def test_preflight_rejects_incomplete_or_ambiguous_manifests_before_first_erase(self):
        first = (b"APP", b"0", b"1")
        rows = [
            ([], b""), ([first], b""), ([first], b"xy"),
            ([first, (b"APP", b"1", b"1")], b"xy"),
            ([first, (b"DATA", b"2", b"1")], b"xyz"),
            ([first, (b"DATA", b"0", b"1")], b"xy"),
            ([first, (b"UNKNOWN", b"1", b"1")], b"xy"),
            ([first, (b"ENVX", b"1", b"1")], b"xy"),
            ([first, (b"KERNEL", b"1", b"0")], b"x"),
            ([first, (b"CONFIG", b"1", b"307201")], b"x" * 307202),
            ([(b"APP", b"4294967296", b"1")], b"x"),
            ([(b"APP", b"0", b"4294967297")], b"x"),
            ([(b"APP", b"0x0", b"1")], b"x"),
            ([(b"APP", b"0", b"-1")], b"x"),
        ]
        cases = [image(entries, payload) for entries, payload in rows]
        cases += [image([first], b"x", b""), image([first], b"x", b"1" * 32),
                  image([first], b"x").replace(END, b""),
                  image([first], b"x").replace(b"# File", b"# file")]
        for i, data in enumerate(cases):
            with self.subTest(case=i):
                r = self.run_board(data)
                self.assertEqual((r["erases"], r["writes"], r["marker_sets"], r["resets"]),
                                 (0, 0, 0, 0))
                self.assertNotEqual(r["rc"], 0)

    def test_image_ram_window_and_complete_fat_read(self):
        data = file_of(("APP", b"sample"))
        for mode in ("low-ram", "top-ram", "dtb-ram", "lcd-ram", "wrap-ram", "huge"):
            with self.subTest(mode=mode):
                r = self.run_board(data, mode)
                self.assertEqual((r["loads"], r["erases"], r["resets"]), (0, 0, 0))
                self.assertNotEqual(r["rc"], 0)
        for mode in ("load-fail", "short", "grew"):
            with self.subTest(mode=mode):
                r = self.run_board(data, mode)
                self.assertEqual((r["loads"], r["erases"], r["resets"]), (1, 0, 0))
                self.assertNotEqual(r["rc"], 0)
        for mode in ("no-card", "no-file"):
            r = self.run_board(data, mode)
            self.assertEqual((r["rc"], r["loads"], r["erases"], r["resets"]), (0, 0, 0, 0))

    def test_flash_geometry_and_factory_environment(self):
        data = file_of(("APP", b"sample"))
        for mode in ("probe-fail", "small-flash", "coarse-erase", "other-layout"):
            with self.subTest(mode=mode):
                r = self.run_board(data, mode)
                self.assertEqual((r["erases"], r["writes"], r["saves"], r["resets"]), (0, 0, 0, 0))
        env = (SDK / "tools/burntool/env_ak3760e_nor.img").read_bytes()
        changed = env[4:].replace(b"0x849000(APP)", b"0x529000(APP)")
        for bad in (env[:-1], b"\0" * len(env), struct.pack("<I", zlib.crc32(changed)) + changed):
            for name in ("ENV", "ENVBK"):
                with self.subTest(name=name, size=len(bad)):
                    r = self.run_board(file_of(("UBOOT", b"first"), (name, bad)))
                    self.assertEqual((r["erases"], r["writes"], r["saves"], r["resets"]), (0, 0, 0, 0))

    def test_erase_tail_is_blank_before_committing_filesystems(self):
        r = self.run_board(file_of(("CONFIG", b"cfg"), ("DATA", b"d")), "uncleared-tail")
        self.assertEqual((r["erases"], r["writes"], r["marker_sets"], r["resets"]), (1, 1, 0, 0))

    def test_selected_empty_jffs2_ranges_are_erased_and_verified(self):
        for parts, targets, writes, partition_reads in (
            ([("DATA", b"")], ["d2b000/2d5000"], 0, 725),
            ([("CONFIG", b""), ("DATA", b"")],
             ["4de000/4b000", "d2b000/2d5000"], 0, 75 + 725),
            ([("CONFIG", b""), ("APP", b"application"), ("DATA", b"")],
             ["4de000/4b000", "849000/4e2000", "d2b000/2d5000"], 1, 75 + 1250 + 725),
        ):
            with self.subTest(parts=parts):
                r = self.run_board(file_of(*parts))
                self.assertEqual(r["targets"], targets)
                self.assertEqual((r["writes"], r["reads"], r["saves"], r["resets"]),
                                 (writes, partition_reads + 3, 1, 1))
        r = self.run_board(file_of(("CONFIG", b""), ("APP", b"later")), "uncleared-tail")
        self.assertEqual((r["erases"], r["writes"], r["saves"], r["resets"]), (1, 0, 0, 0))

    def test_partial_update_preserves_the_existing_persistent_environment(self):
        data = file_of(("APP", b"sample"))
        r = self.run_board(data)
        self.assertEqual((r["kept"], r["saves"], r["resets"]), (1, 1, 1))
        r = self.run_board(data, "base-read-fail", "boot")
        self.assertEqual((r["erases"], r["marker_sets"], r["autoboot"]), (0, 0, 1))
        r = self.run_board(data, "base-reread-fail", "boot")
        self.assertEqual((r["writes"], r["marker_sets"], r["resets"], r["autoboot"]), (1, 0, 0, 0))

    def test_startup_policy_observes_when_the_nor_may_have_changed(self):
        data = file_of(("APP", b"sample"))
        for mode in ("no-file", "no-card", "load-fail", "short", "other-layout", "probe-fail", "same"):
            with self.subTest(mode=mode):
                self.assertEqual(self.run_board(data, mode, "boot")["autoboot"], 1)
        for mode in ("erase-fail", "write-fail", "read-fail", "mismatch", "save-fail", "ok"):
            with self.subTest(mode=mode):
                self.assertEqual(self.run_board(data, mode, "boot")["autoboot"], 0)

    def test_flash_and_version_failures_keep_recovery_available(self):
        data = file_of(("APP", b"x" * 20000), ("DATA", b"last"))
        expected = {"write-fail": (1, 1), "read-fail": (1, 1), "mismatch": (1, 1),
                    "second-read-fail": (1, 1), "missing-transfer": (1, 1), "second-erase-fail": (2, 1)}
        for mode, counts in expected.items():
            with self.subTest(mode=mode):
                r = self.run_board(data, mode)
                self.assertEqual((r["erases"], r["writes"]), counts)
                self.assertEqual((r["marker_sets"], r["saves"], r["resets"]), (0, 0, 0))
                self.assertNotEqual(r["rc"], 0)
        for mode, saves in (("set-fail", 0), ("save-fail", 1), ("saved-mismatch", 1)):
            with self.subTest(mode=mode):
                r = self.run_board(data, mode)
                self.assertEqual((r["writes"], r["saves"], r["resets"]), (2, saves, 0))
                self.assertNotEqual(r["rc"], 0)
        env = (SDK / "tools/burntool/env_ak3760e_nor.img").read_bytes()
        r = self.run_board(file_of(("ENV", env)), "import-fail")
        self.assertEqual((r["writes"], r["marker_sets"], r["saves"], r["resets"]), (1, 0, 0, 0))


if __name__ == "__main__":
    unittest.main()
