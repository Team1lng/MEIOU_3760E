#!/usr/bin/env python3
"""Exercise real host-side environment and package generation; never flash hardware."""
from pathlib import Path
import os
import re
import shutil
import struct
import subprocess
import hashlib
import tempfile
import unittest
import zlib

SDK = Path(__file__).resolve().parents[1]
ENV = "env_ak3760e_nor.img"
PROFILE = "config_64M_spinor_meiou.txt"
PARTS = [
    ("UBOOT", 0, 0x7D000), ("ENV", 0x7D000, 0x1000),
    ("ENVBK", 0x7E000, 0x1000), ("DTB", 0x7F000, 0x13000),
    ("KERNEL", 0x92000, 0x1A9000), ("LOGO", 0x23B000, 0x32000),
    ("ROOTFS", 0x26D000, 0x271000), ("CONFIG", 0x4DE000, 0x4B000),
    ("USR", 0x529000, 0x320000), ("APP", 0x849000, 0x4E2000),
    ("DATA", 0xD2B000, 0x2D5000),
]
FILES = {
    "UBOOT": "u-boot.bin", "ENV": ENV, "ENVBK": ENV,
    "DTB": "EVB_CBDM_AK3760E_V1.0.1.dtb", "KERNEL": "uImage",
    "LOGO": "anyka_logo.rgb", "ROOTFS": "root.sqsh4",
    "CONFIG": "config.jffs2", "USR": "usr.sqsh4",
    "APP": "app.sqsh4", "DATA": "data.jffs2",
}


def decoded(path):
    data = path.read_bytes()
    if data.startswith(b"\xff\xfe"):
        return data.decode("utf-16")
    try:
        return data.decode("utf-8")
    except UnicodeDecodeError:
        return data.decode("gbk")


def values(path):
    return {
        key.strip(): value.strip()
        for key, value in (line.split("=", 1) for line in decoded(path).splitlines()
                           if "=" in line and not line.lstrip().startswith("#"))
    }


def env_values(data):
    if len(data) != 4096:
        raise AssertionError("environment must occupy exactly 4096 bytes")
    if struct.unpack_from("<I", data)[0] != zlib.crc32(data[4:]):
        raise AssertionError("environment CRC differs from its data")
    return dict(item.decode().split("=", 1)
                for item in data[4:].split(b"\0\0", 1)[0].split(b"\0"))


class BootPipeline(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix="meiou-boot-test-")
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        for name in ("tools/envtool", "tools/burntool", "image", "upgrade/platform",
                     "tools/uart_burntool1.05/platform"):
            (self.root / name).mkdir(parents=True)
        names = ["partition_image.sh", "partition_uart_image.sh", "make_anykaos.sh", "config.mk",
                 "tools/burntool/boot_tool.bin", "tools/burntool/SDK_CPU_DDR2.ini",
                 "tools/burntool/make_boot_header.py", "upgrade/meiou/build_package.py"]
        names += ["tools/envtool/" + p.name for p in (SDK / "tools/envtool").iterdir()
                  if p.name in {"build.sh", "fw_env.config", "fw_setenv", "fw_printenv"}
                  or p.suffix == ".cfg"]
        for name in names:
            (self.root / name).parent.mkdir(parents=True, exist_ok=True)
            if (SDK / name).exists():
                shutil.copy2(SDK / name, self.root / name)

    def run_script(self, name, *args):
        return subprocess.run(["bash", str(self.root / name), *args],
                              cwd=self.root if "/" not in name else (self.root / name).parent,
                              text=True, capture_output=True, timeout=30)

    def create_env(self):
        result = self.run_script("tools/envtool/build.sh")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        output = self.root / "image" / ENV
        self.assertTrue(output.is_file(), "generator did not publish the 3760E environment")
        return output.read_bytes()

    def fixture_images(self):
        # Use the real generated environment in package tests.
        data = self.create_env()
        dest = self.root / "upgrade/platform"
        for part, name in FILES.items():
            if part not in {"ENV", "ENVBK"}:
                (dest / name).write_bytes((part.encode() * 1024)[:2048])
        (dest / ENV).write_bytes(data)
        return dest

    def test_ram_and_programmer_profiles_preserve_product_flash(self):
        config = values(SDK / "config.mk")
        self.assertEqual((config["CHIP_TYPE"], config["DRAM"], config["FLASH_TYPE"]),
                         ("AK3760E", "64M", "NOR"))
        header = (SDK / "os/uboot/include/configs/ak_board.h").read_text()
        self.assertRegex(header, r"(?m)^#define CONFIG_DRAM_64M$")
        profile_path = SDK / "tools/burntool" / PROFILE
        self.assertTrue(profile_path.is_file(), "missing product-specific 64M profile")
        profile = values(profile_path)
        for key, wanted in {"chip model": "AK3760E", "ram size": "64", "ram bank": "4",
                            "ram row": "13", "ram column": "10", "ddr_freq_param": "400",
                            "cpu_freq_param": "800", "download_to_nand count": "11"}.items():
            self.assertEqual(profile[key], wanted, key)
        actual = []
        for index in range(1, 12):
            filename, name, offset, size = map(str.strip, profile[f"download_to_nand{index}"].split(","))
            self.assertEqual(filename, FILES[name])
            actual.append((name, int(offset, 0), int(size, 0)))
        self.assertEqual(actual, PARTS)
        self.assertEqual(values(SDK / "tools/burntool/burn.ini")["File Name"], PROFILE)
        self.assertEqual(values(SDK / "tools/uart_burntool1.05/config.txt")["chip model"], "AK3760E")

    def test_real_environment_crc_memory_partitions_and_distribution(self):
        data = self.create_env()
        env = env_values(data)
        self.assertEqual((env["mem"], env["memsize"]), ("mem=64M", "memsize=64M"))
        self.assertEqual(env["lcdloadaddr"], "0x82200000")
        self.assertEqual(env["mtd_root"], "/dev/mtdblock6")
        self.assertEqual(env["bootfile"], "SAT_ANYKA_3760E.IMG")
        parts = [(name, int(offset, 0), int(size) * 1024)
                 for size, offset, name in re.findall(r"(\d+)K@(0x[0-9a-fA-F]+)\(([^)]+)\)", env["mtdparts"])]
        self.assertEqual(parts, PARTS)
        self.assertNotIn("mem=${memsize}", env["setcmd"])
        self.assertIn("${mem}", env["setcmd"])
        self.assertIn("${memsize}", env["setcmd"])
        self.assertEqual((self.root / "tools/envtool/env.img").read_bytes(), data)
        for output in ("tools/burntool", "upgrade/platform"):
            self.assertEqual((self.root / output / ENV).read_bytes(), data)

    def test_environment_generator_stops_on_tool_failure(self):
        dest = self.root / "image" / ENV
        dest.write_bytes(b"previous reviewed image")
        (self.root / "tools/envtool/fw_setenv").write_text("#!/bin/sh\nexit 17\n")
        result = self.run_script("tools/envtool/build.sh")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(dest.read_bytes(), b"previous reviewed image")

    def assert_ddr64(self, data):
        self.assertEqual(struct.unpack_from("<II", data, 0x6C), (0x21000000, 0x00134DB0))
        original = (SDK / "tools/burntool/boot_tool.bin").read_bytes()[:512]
        expected = bytearray(original)
        struct.pack_into("<I", expected, 0x70, 0x00134DB0)
        self.assertEqual(data[:512], expected, "unexpected vendor header change")

    def test_complete_package_payload_and_environment_copies(self):
        inputs = self.fixture_images()
        result = self.run_script("partition_image.sh", "all")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        output = self.root / "SAT_ANYKA_3760E.IMG"
        self.assertTrue(output.is_file(), "wrong chip name in upgrade filename")
        header, payload = output.read_bytes().split(b"# <- this is end of image parttion\n", 1)
        entries = re.findall(rb"# File Parttion: (\w+), (\d+), (\d+)", header)
        self.assertEqual({name.decode() for name, _, _ in entries}, set(FILES))
        offset = 0
        for name, start, size in entries:
            name = name.decode()
            self.assertEqual(int(start), offset)
            chunk = payload[offset:offset + int(size)]
            original = (inputs / FILES[name]).read_bytes()
            if name == "UBOOT":
                self.assert_ddr64(chunk)
                self.assertEqual(chunk[512:], original[512:])
            else:
                self.assertEqual(chunk, original, name)
            offset += int(size)
        self.assertEqual(offset, len(payload))

    def test_uart_offsets_fill_and_header(self):
        inputs = self.fixture_images()
        result = self.run_script("partition_uart_image.sh")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        data = (self.root / "tools/uart_burntool1.05/platform/uart_uboot.bin").read_bytes()
        self.assertEqual(len(data), 0x92000)
        self.assert_ddr64(data)
        uboot = (inputs / "u-boot.bin").read_bytes()
        dtb = (inputs / FILES["DTB"]).read_bytes()
        self.assertEqual(data[512:len(uboot)], uboot[512:])
        self.assertEqual(data[len(uboot):0x7D000], b"\xff" * (0x7D000 - len(uboot)))
        self.assertEqual(data[0x7D000:0x7E000], (inputs / ENV).read_bytes())
        self.assertEqual(data[0x7E000:0x7F000], (inputs / ENV).read_bytes())
        self.assertEqual(data[0x7F000:0x7F000 + len(dtb)], dtb)
        self.assertEqual(data[0x7F000 + len(dtb):], b"\xff" * (0x13000 - len(dtb)))

    def test_missing_package_input_keeps_previous_output(self):
        inputs = self.fixture_images()
        (inputs / ENV).unlink()
        previous = self.root / "SAT_ANYKA_3760E.IMG"
        previous.write_bytes(b"previous package")
        result = self.run_script("partition_image.sh", "all")
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(previous.read_bytes(), b"previous package")

    def test_uart_rejects_overflow_and_bad_environment(self):
        inputs = self.fixture_images()
        output = self.root / "tools/uart_burntool1.05/platform/uart_uboot.bin"
        for name, size in (("u-boot.bin", 0x7D001), (FILES["DTB"], 0x13001), (ENV, 4095)):
            with self.subTest(name=name):
                path = inputs / name
                original = path.read_bytes()
                path.write_bytes(b"x" * size)
                output.write_bytes(b"previous UART image")
                result = self.run_script("partition_uart_image.sh")
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(output.read_bytes(), b"previous UART image")
                path.write_bytes(original)

    def test_factory_environment_and_field_entrypoints_are_separate(self):
        data = self.create_env()
        path = SDK / "upgrade/upgrade_progress/upgrade.c"
        names = re.findall(r'(?:#define\s+ENV\s+|FILE_ENV=)"([^"]+)"', path.read_text())
        self.assertEqual(names, [ENV])
        self.assertEqual((self.root / "upgrade/platform" / names[0]).read_bytes(), data)
        for path in (SDK / "upgrade/scripts/update.sh", SDK / "upgrade/platform/update.sh",
                     SDK.parent / "1COM-Indoor/upgrade/scripts/update.sh",
                     SDK.parent / "1COM-Indoor/upgrade/platform/update.sh"):
            result = subprocess.run(["sh", str(path)], capture_output=True, text=True)
            self.assertNotEqual(result.returncode, 0, "legacy no-argument flashing must be rejected")

    def test_boot_header_rejects_unknown_table_and_insufficient_span(self):
        inputs = self.fixture_images()
        template = self.root / "tools/burntool/boot_tool.bin"
        original = template.read_bytes()
        cases = []
        for offset, value in ((4, 0), (0x70, 0), (0x0C, 512), (0x0C, 0x7D001)):
            altered = bytearray(original)
            struct.pack_into("<I", altered, offset, value)
            cases.append(bytes(altered))
        cases.append(original[:511])
        for index, altered in enumerate(cases):
            with self.subTest(case=index):
                template.write_bytes(altered)
                output = self.root / "header.bin"
                output.write_bytes(b"previous header")
                result = subprocess.run([
                    "python3", str(self.root / "tools/burntool/make_boot_header.py"),
                    str(template), str(inputs / "u-boot.bin"), str(output)],
                    capture_output=True, text=True, timeout=10)
                self.assertNotEqual(result.returncode, 0)
                self.assertEqual(output.read_bytes(), b"previous header")

    def test_uart_exact_dtb_partition_has_no_extra_padding_byte(self):
        inputs = self.fixture_images()
        dtb = inputs / FILES["DTB"]
        dtb.write_bytes(b"D" * 0x13000)
        result = self.run_script("partition_uart_image.sh")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        data = (self.root / "tools/uart_burntool1.05/platform/uart_uboot.bin").read_bytes()
        self.assertEqual(len(data), 0x92000)
        self.assertEqual(data[0x7F000:], dtb.read_bytes())

    def test_uart_padding_failure_keeps_previous_output(self):
        self.fixture_images()
        commands = self.root / "commands"
        commands.mkdir()
        head = commands / "head"
        head.write_text("#!/bin/sh\nexit 17\n")
        head.chmod(0o755)
        output = self.root / "tools/uart_burntool1.05/platform/uart_uboot.bin"
        output.write_bytes(b"previous UART image")
        env = dict(os.environ, PATH=str(commands) + os.pathsep + os.environ["PATH"])
        result = subprocess.run(["bash", str(self.root / "partition_uart_image.sh")],
                                cwd=self.root, env=env, capture_output=True, text=True, timeout=30)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(output.read_bytes(), b"previous UART image")

    def test_app_only_package_does_not_require_uboot_or_environment(self):
        inputs = self.fixture_images()
        (inputs / "u-boot.bin").unlink()
        (inputs / ENV).unlink()
        result = self.run_script("partition_image.sh", "app")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        data = (self.root / "SAT_ANYKA_3760E.IMG").read_bytes()
        header, payload = data.split(b"# <- this is end of image parttion\n", 1)
        self.assertEqual(re.findall(rb"# File Parttion: (\w+),", header), [b"APP"])
        self.assertEqual(payload, (inputs / "app.sqsh4").read_bytes())

    def read_field_package(self, path):
        content = path.read_bytes()
        header = content[:4096].rstrip(b"\0").decode().splitlines()
        self.assertEqual(header[0], "MEIOU-UPGRADE 1")
        count = int(header[6].split()[1])
        offset = 4096
        images = {}
        for row in header[7:7+count]:
            part, filename, size, digest = row.split()
            size = int(size)
            images[part] = content[offset:offset+size]
            self.assertEqual(hashlib.sha256(images[part]).hexdigest(), digest)
            offset += size
        self.assertEqual(offset, len(content))
        self.assertEqual(header[7+count], "END")
        return images

    def test_system_package_excludes_boot_and_persistent_partitions(self):
        inputs = self.fixture_images()
        (inputs / "env_ak3761e_nor.img").write_bytes(b"stale environment")
        for name in ("app.sqsh4", "usr.sqsh4", "root.sqsh4"):
            image = bytearray(128)
            image[:4] = b"hsqs"
            struct.pack_into("<HH", image, 28, 4, 0)
            struct.pack_into("<Q", image, 40, len(image))
            (inputs / name).write_bytes(image)
        image = bytearray(128)
        image[:4] = bytes.fromhex("27051956")
        struct.pack_into(">I", image, 12, len(image)-64)
        (inputs / "uImage").write_bytes(image)
        image = bytearray(128)
        image[:4] = bytes.fromhex("d00dfeed")
        struct.pack_into(">I", image, 4, len(image))
        (inputs / FILES["DTB"]).write_bytes(image)
        result = self.run_script("make_anykaos.sh", "SAT_ANYKAOS_stage6_test")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        images = self.read_field_package(self.root / "SAT_ANYKAOS_stage6_test")
        self.assertEqual(set(images), {"DTB", "KERNEL", "LOGO", "USR", "APP", "ROOTFS"})
        for name, data in images.items():
            self.assertEqual(data, (inputs / FILES[name]).read_bytes())

    def prepare_application_packager(self):
        app_upgrade = SDK.parent / "1COM-Indoor/upgrade"
        for relative in ("make_image.sh", "tools/mksquashfs", "tools/check_squashfs.py"):
            dest = self.root / "upgrade" / relative
            dest.parent.mkdir(parents=True, exist_ok=True)
            shutil.copy2(app_upgrade / relative, dest)
        wifi = self.root / "rootfs/scripts/wifi"
        wifi.mkdir(parents=True)
        for name in ("rtl8188.sh", "hi3881_reload.sh"):
            shutil.copy2(SDK / "rootfs/scripts/wifi" / name, wifi / name)
        app = self.root / "upgrade/app"
        app.mkdir()
        for name in ("ANYKA37E.BIN", "rom.bin", "sat_leo.ttf", "language.xls"):
            (app / name).write_bytes(name.encode())
        for name in ("onvif", "rings"):
            (app / name).mkdir()
        return app

    def run_application_packager(self, version=None):
        env = dict(os.environ, MEIOU_SDK_ROOT=str(self.root))
        if version is None:
            env.pop("MEIOU_UPGRADE_VERSION", None)
        else:
            env["MEIOU_UPGRADE_VERSION"] = version
        return subprocess.run(["sh", str(self.root / "upgrade/make_image.sh")],
                              cwd=self.root / "upgrade", env=env,
                              capture_output=True, text=True, timeout=30)

    def test_application_package_ignores_stale_platform_files(self):
        inputs = self.fixture_images()
        (inputs / "env_ak3761e_nor.img").write_bytes(b"stale environment")
        self.prepare_application_packager()
        result = self.run_application_packager()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        packages = list(self.root.glob("SAT_*"))
        self.assertEqual(len(packages), 1, packages)
        package = packages[0]
        self.assertRegex(package.name, r"^SAT_3760E_[0-9]{12}$")
        version = package.read_bytes()[:4096].splitlines()[5].decode()
        self.assertRegex(version, r"^version " + package.name.rsplit("_", 1)[1] + r"[0-9]{2}$")
        images = self.read_field_package(package)
        self.assertEqual(set(images), {"APP"})
        self.assertEqual(images["APP"], (inputs / "app.sqsh4").read_bytes())

    def test_application_package_rotates_across_names_and_minutes(self):
        app = self.prepare_application_packager()
        old = self.root / "SAT_ANYKAOS_20261209090000"
        old.write_bytes(b"legacy package")
        backup = self.root / "SAT_3760E_202612090924.bak"
        backup.write_bytes(b"backup")
        system = self.root / "SAT_ANYKAOS_system"
        system.write_bytes(b"MEIOU-UPGRADE 1\nkind system\nversion system\nEND\n")
        minute = self.root / "SAT_3760E_202612090925"
        result = self.run_application_packager("20261209092502")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue(minute.is_file(), minute)
        self.assertFalse(old.exists())
        renamed_copy = self.root / "SAT_3760E_202501010000"
        shutil.copy2(minute, renamed_copy)
        before = self.read_field_package(minute)["APP"]
        (app / "ANYKA37E.BIN").write_bytes(b"second build")
        result = self.run_application_packager("20261209092559")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertNotEqual(self.read_field_package(minute)["APP"], before)
        self.assertIn(b"\nversion 20261209092559\n", minute.read_bytes()[:4096])
        self.assertTrue(renamed_copy.is_file(), "a manually renamed timestamped package was removed")
        saved = minute.read_bytes()
        self.assertNotEqual(self.run_application_packager("bad/version").returncode, 0)
        self.assertEqual(minute.read_bytes(), saved)
        result = self.run_application_packager("202612090926")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertTrue((self.root / "SAT_3760E_202612090926").is_file())
        self.assertFalse(minute.exists())
        result = self.run_application_packager("manual-r2")
        self.assertEqual(result.returncode, 0, result.stderr)
        field, = [p for p in self.root.glob("SAT_3760E_*") if p not in (backup, renamed_copy)]
        self.assertRegex(field.name, r"^SAT_3760E_[0-9]{12}$")
        self.assertIn(b"\nversion manual-r2\n", field.read_bytes()[:4096])
        self.assertEqual(backup.read_bytes(), b"backup")
        self.assertTrue(system.is_file())


if __name__ == "__main__":
    unittest.main(verbosity=2)
