#!/usr/bin/env python3
"""Host integration tests. All MTD operations use ordinary temporary files."""
from pathlib import Path
import fcntl
import hashlib
import os
import shutil
import struct
import subprocess
import sys
import tempfile
import unittest
import zlib


SDK = Path(__file__).resolve().parents[1]
SOURCE = SDK / "upgrade/meiou"
BUILDER = SOURCE / "build_package.py"
HEADER_SIZE = 4096
PARTS = [
    ("UBOOT", 512000), ("ENV", 4096), ("ENVBK", 4096),
    ("DTB", 77824), ("KERNEL", 1740800), ("LOGO", 204800),
    ("ROOTFS", 2560000), ("CONFIG", 307200), ("USR", 3276800),
    ("APP", 5120000), ("DATA", 2969600),
]
CAPACITY = dict(PARTS)
OFFSETS = {
    "UBOOT": 0, "ENV": 0x7D000, "ENVBK": 0x7E000, "DTB": 0x7F000,
    "KERNEL": 0x92000, "LOGO": 0x23B000, "ROOTFS": 0x26D000,
    "CONFIG": 0x4DE000, "USR": 0x529000, "APP": 0x849000, "DATA": 0xD2B000,
}
FILES = {
    "DTB": "EVB_CBDM_AK3760E_V1.0.1.dtb", "KERNEL": "uImage",
    "LOGO": "anyka_logo.rgb", "USR": "usr.sqsh4",
    "APP": "app.sqsh4", "ROOTFS": "root.sqsh4",
}
SYSTEM = list(FILES)
PROTECTED = {"UBOOT", "ENV", "ENVBK", "CONFIG", "DATA"}


def fixture(part, length=9017):
    """Real image header structures, including uImage CRCs, with synthetic data."""
    data = bytearray((part.encode() * (length // len(part) + 1))[:length])
    if part in {"APP", "USR", "ROOTFS"}:
        data[:96] = bytes(96)
        struct.pack_into("<IIIIIHHHHHHQQ", data, 0,
                         0x73717368, 1, 0, 131072, 0, 4, 17, 0, 1, 4, 0, 0, length)
    elif part == "KERNEL":
        data[:64] = bytes(64)
        struct.pack_into(">7I4B32s", data, 0, 0x27051956, 0, 0, length - 64,
                         0x80008000, 0x80008000, zlib.crc32(data[64:]),
                         5, 2, 2, 0, b"MEIOU test kernel")
        struct.pack_into(">I", data, 4, zlib.crc32(data[:64]))
    elif part == "DTB":
        data[:40] = struct.pack(">10I", 0xD00DFEED, length, 56, length - 16,
                                40, 17, 16, 0, 16, length - 72)
        data[40:56] = bytes(16)
    return bytes(data)


def package(kind="app", payloads=None, version="1.0-test"):
    names = ["APP"] if kind == "app" else SYSTEM
    payloads = payloads or {p: fixture(p) for p in names}
    lines = ["MEIOU-UPGRADE 1", "product MEIOU", "chip AK3760E", "layout nor16m-v1",
             "kind " + kind, "version " + version, "files " + str(len(names))]
    for part in names:
        data = payloads[part]
        lines.append(f"{part} {FILES[part]} {len(data)} {hashlib.sha256(data).hexdigest()}")
    header = ("\n".join(lines) + "\nEND\n").encode("ascii")
    return header.ljust(HEADER_SIZE, b"\0") + b"".join(payloads[p] for p in names)


def rewrite_header(data, transform):
    text = data[:HEADER_SIZE].split(b"\0", 1)[0].decode("ascii")
    header = transform(text).encode("ascii")
    if len(header) >= HEADER_SIZE:
        raise AssertionError("test header exceeds protocol limit")
    return header.ljust(HEADER_SIZE, b"\0") + data[HEADER_SIZE:]


class BuilderTests(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory(prefix="meiou-builder-test-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.inputs = self.root / "inputs"
        self.inputs.mkdir()
        self.output = self.root / "update.mup"

    def populate(self, kind="system"):
        for part in (["APP"] if kind == "app" else SYSTEM):
            (self.inputs / FILES[part]).write_bytes(fixture(part))

    def build(self, kind="app", version="1.0-test"):
        return subprocess.run([sys.executable, "-B", str(BUILDER), "--kind", kind,
                               "--version", version, "--input-dir", str(self.inputs),
                               "--output", str(self.output)], text=True,
                              capture_output=True, timeout=10)

    def assert_rejected(self, result):
        self.assertNotEqual(result.returncode, 0, result.stdout)
        self.assertEqual(self.output.read_bytes(), b"previous reviewed package")
        self.assertEqual(list(self.root.glob(".update.mup.*")), [])

    def test_app_builder_emits_exact_canonical_package(self):
        self.populate("app")
        result = self.build()
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.output.read_bytes(), package())
        self.assertEqual(result.stdout, hashlib.sha256(package()).hexdigest() + "\n")

    def test_system_builder_uses_whitelist_and_rootfs_last(self):
        self.populate()
        for name in ("u-boot.bin", "config.jffs2", "data.jffs2", "update.sh", "old.tar.gz"):
            (self.inputs / name).write_bytes(b"must never enter a field upgrade")
        result = self.build("system")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(self.output.read_bytes(), package("system"))

    def test_invalid_versions_do_not_replace_existing_output(self):
        self.populate()
        self.output.write_bytes(b"previous reviewed package")
        for version in ("", "../next", "x y", "x\ny", "v" * 65, "版本"):
            with self.subTest(version=version):
                self.assert_rejected(self.build(version=version))

    def test_unsafe_inputs_do_not_replace_existing_output(self):
        self.output.write_bytes(b"previous reviewed package")
        path = self.inputs / FILES["APP"]
        self.assert_rejected(self.build())
        for kind in ("empty", "oversize", "symlink", "directory", "fifo"):
            with self.subTest(kind=kind):
                if kind == "empty":
                    path.touch()
                elif kind == "oversize":
                    with path.open("wb") as stream:
                        stream.write(fixture("APP"))
                        stream.truncate(CAPACITY["APP"] + 1)
                elif kind == "symlink":
                    original = self.root / "original"
                    original.write_bytes(fixture("APP"))
                    path.symlink_to(original)
                elif kind == "directory":
                    path.mkdir()
                else:
                    os.mkfifo(path)
                self.assert_rejected(self.build())
                if kind == "directory":
                    path.rmdir()
                else:
                    path.unlink()

    def test_invalid_image_magic_is_rejected_even_with_valid_file_size(self):
        self.populate()
        self.output.write_bytes(b"previous reviewed package")
        for part in ("APP", "USR", "ROOTFS", "KERNEL", "DTB"):
            with self.subTest(part=part):
                path = self.inputs / FILES[part]
                original = path.read_bytes()
                path.write_bytes(b"oops" + original[4:])
                self.assert_rejected(self.build("system"))
                path.write_bytes(original)

    def test_missing_last_system_file_preserves_atomic_output(self):
        self.populate()
        (self.inputs / FILES["ROOTFS"]).unlink()
        self.output.write_bytes(b"previous reviewed package")
        self.assert_rejected(self.build("system"))

    def test_output_symlink_and_input_alias_are_rejected(self):
        self.populate("app")
        source = self.inputs / FILES["APP"]
        self.output.symlink_to(source)
        result = self.build()
        self.assertNotEqual(result.returncode, 0)
        self.assertTrue(self.output.is_symlink())
        self.assertEqual(source.read_bytes(), fixture("APP"))
        self.output.unlink()
        os.link(source, self.output)
        self.assertNotEqual(self.build().returncode, 0)
        self.assertEqual(source.read_bytes(), fixture("APP"))


class EngineTests(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.build_temp = tempfile.TemporaryDirectory(prefix="meiou-engine-build-")
        cls.addClassCleanup(cls.build_temp.cleanup)
        cls.binary = Path(cls.build_temp.name) / "meiou-upgrade-test"
        cls.build_error = None
        if not (SOURCE / "Makefile").is_file():
            cls.build_error = "static upgrade engine Makefile is missing"
            return
        result = subprocess.run(["make", "-C", str(SOURCE), "host-test",
                                 "OUTPUT=" + str(cls.binary)],
                                text=True, capture_output=True, timeout=30)
        if result.returncode:
            cls.build_error = result.stdout + result.stderr

    def setUp(self):
        self.assertIsNone(self.build_error, self.build_error)
        temp = tempfile.TemporaryDirectory(prefix="meiou-engine-test-")
        self.addCleanup(temp.cleanup)
        self.root = Path(temp.name)
        self.devices = self.root / "devices"
        self.devices.mkdir()
        # Deliberately differ from legacy fixed mtd indices and /proc row order.
        self.ids = {name: 23 + i * 2 for i, (name, _) in enumerate(PARTS)}
        self.initial = {}
        rows = ["dev:    size   erasesize  name\n"]
        for i, (name, size) in enumerate(reversed(PARTS)):
            index = self.ids[name]
            rows.append(f'mtd{index}: {size:08x} 00001000 "{name}"\n')
            data = bytes([0x20 + i]) * size
            self.device(name).write_bytes(data)
            self.initial[name] = hashlib.sha256(data).hexdigest()
            # The selected Anyka ak_spiflash driver reports FLASH_PAGESIZE=256.
            self.info(name).write_text(f"3 {size} 4096 256 1024\n")
            self.offset(name).write_text(str(OFFSETS[name]) + "\n")
        self.map_path = self.devices / "proc_mtd"
        self.map_path.write_text("".join(rows))
        (self.devices / "proc_cmdline").write_text("console=ttySAK0 mem=64M memsize=64M root=/dev/mtdblock6\n")
        (self.devices / "watchdog").touch()
        (self.devices / "watchdog.info").write_text("ANYKA ak Watchdog\n")
        (self.devices / "watchdog.state").write_text("stopped\n")
        self.path = self.root / "firmware package.mup"
        self.path.write_bytes(package())

    def device(self, name):
        return self.devices / ("mtd" + str(self.ids[name]))

    def info(self, name):
        return self.devices / ("mtd" + str(self.ids[name]) + ".info")

    def offset(self, name):
        return self.devices / ("mtd" + str(self.ids[name]) + ".offset")

    def run_engine(self, action="--check", mode="app", **env):
        environment = {k: v for k, v in os.environ.items()
                       if not k.startswith("MEIOU_UPGRADE_TEST_")}
        environment["MEIOU_UPGRADE_TEST_ROOT"] = str(self.devices)
        environment.update(env)
        arguments = [str(self.binary), action]
        if action != "--watchdog-off":
            arguments += [mode, str(self.path)]
        return subprocess.run(arguments,
                              text=True, capture_output=True, env=environment, timeout=15)

    def operations(self):
        path = self.devices / "operations.log"
        return path.read_text().splitlines() if path.exists() else []

    def assert_unchanged(self, names=None):
        for name in names or [p[0] for p in PARTS]:
            path = self.device(name)
            if path.is_file():
                self.assertEqual(hashlib.sha256(path.read_bytes()).hexdigest(),
                                 self.initial[name], name)

    def assert_preflight_rejection(self, data=None, mode="sd"):
        if data is not None:
            self.path.write_bytes(data)
        result = self.run_engine("--apply", mode)
        self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
        self.assertEqual(result.stdout, "")
        self.assertTrue(result.stderr)
        self.assertEqual(self.operations(), [], "preflight failure reached destructive I/O")
        self.assert_unchanged()

    def assert_written(self, name, payload=None):
        payload = payload or fixture(name)
        actual = self.device(name).read_bytes()
        self.assertEqual(actual[:len(payload)], payload, name)
        self.assertEqual(actual[len(payload):], b"\xff" * (CAPACITY[name] - len(payload)), name)

    def test_check_hashes_entire_package_and_does_not_write_devices(self):
        for kind, mode in (("app", "app"), ("app", "sd"), ("system", "sd")):
            with self.subTest(kind=kind, mode=mode):
                data = package(kind)
                self.path.write_bytes(data)
                result = self.run_engine(mode=mode)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout, hashlib.sha256(data).hexdigest() + "\n")
                self.assertEqual(self.operations(), [])
                self.assert_unchanged()

    def test_app_apply_follows_labels_and_preserves_all_other_partitions(self):
        # Exercise the real 256-byte write geometry with a partial final page.
        payload = fixture("APP", 65536 * 2 + 33)
        self.path.write_bytes(package(payloads={"APP": payload}))
        result = self.run_engine("--apply")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_written("APP", payload)
        self.assert_unchanged([name for name, _ in PARTS if name != "APP"])
        self.assertEqual([s for s in self.operations() if s.startswith("erase ")], ["erase APP"])

    def test_unselected_byte_programmable_nor_geometry_is_rejected(self):
        for name, size in PARTS:
            self.info(name).write_text(f"3 {size} 4096 1 1024\n")
        self.assert_preflight_rejection()

    def test_system_apply_preserves_protected_partitions_and_writes_rootfs_last(self):
        self.path.write_bytes(package("system"))
        result = self.run_engine("--apply", "sd", MEIOU_UPGRADE_TEST_TRACE_ERASE="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        for name in SYSTEM:
            self.assert_written(name)
        self.assert_unchanged(PROTECTED)
        self.assertEqual([s for s in self.operations() if s.startswith("erase ")],
                         ["erase " + name for name in SYSTEM])
        # Inspect requests from the same iteration used for production MEMERASE.
        # Exact adjacency and length cover both ends of every target, including
        # tails that the vendor driver's >=64KiB erase path can silently omit.
        self.assertEqual([s for s in self.operations() if s.startswith("erase@")],
                         [f"erase@{offset}+4096 {name}" for name in SYSTEM
                          for offset in range(0, CAPACITY[name], 4096)])

    def test_app_mode_rejects_system_package_before_erase(self):
        self.assert_preflight_rejection(package("system"), mode="app")

    def test_corrupt_late_payload_is_rejected_before_first_erase(self):
        data = bytearray(package("system"))
        data[-1] ^= 1
        self.assert_preflight_rejection(data)

    def test_truncated_extra_and_oversize_packages_are_rejected(self):
        original = package("system")
        for data in (original[:-1], original + b"x", original[:4095], b"", original[:4096]):
            with self.subTest(length=len(data)):
                self.assert_preflight_rejection(data)
        self.path.write_bytes(package())
        with self.path.open("r+b") as stream:
            stream.truncate(1 << 33)
        self.assert_preflight_rejection()

    def test_header_identifiers_fields_order_and_padding_are_strict(self):
        replacements = [
            ("MEIOU-UPGRADE 1", "MEIOU-UPGRADE 2"), ("product MEIOU", "product OTHER"),
            ("chip AK3760E", "chip AK3760"), ("layout nor16m-v1", "layout nor16m-v2"),
            ("kind app", "kind system"), ("version 1.0-test", "version ../evil"),
            ("version 1.0-test", "version " + "v" * 65),
            ("files 1", "files 2"), ("files 1", "files 0"),
            ("files 1", "unknown x\nfiles 1"), ("chip AK3760E", "chip AK3760E\nchip AK3760E"),
            ("APP app.sqsh4", "APP ../app.sqsh4"), ("APP app.sqsh4", "ENV app.sqsh4"),
            ("APP app.sqsh4", "OTHER app.sqsh4"), ("APP app.sqsh4", "APP  app.sqsh4"),
            ("END\n", "END\nignored\n"), ("END\n", ""), ("kind app\n", "kind app\r\n"),
        ]
        for old, new in replacements:
            with self.subTest(new=new):
                self.assert_preflight_rejection(rewrite_header(package(), lambda h: h.replace(old, new)))
        for position, value in ((4095, 1), (5, 0), (20, 255)):
            with self.subTest(position=position):
                data = bytearray(package())
                data[position] = value
                self.assert_preflight_rejection(data)

    def test_manifest_lengths_and_hashes_are_bounded_and_strict(self):
        original = package()
        for length in ("0", "-1", "+9017", "1x", "1.5", "4294967296", "9" * 100,
                       str(CAPACITY["APP"] + 1)):
            with self.subTest(length=length):
                self.assert_preflight_rejection(rewrite_header(original, lambda h: h.replace(" 9017 ", f" {length} ")))
        digest = hashlib.sha256(fixture("APP")).hexdigest()
        for value in (digest.upper(), digest[:-1], "g" * 64, "0" * 64):
            with self.subTest(digest=value):
                self.assert_preflight_rejection(rewrite_header(original, lambda h: h.replace(digest, value)))

    def test_missing_duplicate_and_protected_system_entries_are_rejected(self):
        original = package("system")
        for change in (lambda h: h.replace("ROOTFS root.sqsh4", "APP app.sqsh4"),
                       lambda h: h.replace("USR usr.sqsh4", "CONFIG config.jffs2"),
                       lambda h: h.replace("files 6", "files 5"),
                       lambda h: h.replace("DTB EVB_CBDM_AK3760E_V1.0.1.dtb", "DTB wrong.dtb")):
            self.assert_preflight_rejection(rewrite_header(original, change))

    def test_invalid_payload_magic_is_rejected_despite_correct_sha256(self):
        for part in ("APP", "USR", "ROOTFS", "KERNEL", "DTB"):
            with self.subTest(part=part):
                payloads = {p: fixture(p) for p in SYSTEM}
                payloads[part] = b"oops" + payloads[part][4:]
                self.assert_preflight_rejection(package("system", payloads))

    def test_package_must_be_regular_unlinked_from_symlinks_and_unlocked(self):
        original = self.root / "original.mup"
        self.path.rename(original)
        self.path.symlink_to(original)
        self.assert_preflight_rejection()
        self.path.unlink()
        os.mkfifo(self.path)
        self.assert_preflight_rejection()
        self.path.unlink()
        self.path.mkdir()
        self.assert_preflight_rejection()
        self.path.rmdir()
        original.rename(self.path)
        with self.path.open("rb") as stream:
            fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.assert_preflight_rejection()

    def test_complete_mtd_map_is_required_including_protected_partitions(self):
        original = self.map_path.read_text()
        data_row = next(line for line in original.splitlines(True) if '"DATA"' in line)
        app_row = next(line for line in original.splitlines(True) if '"APP"' in line)
        for changed in (original.replace(data_row, ""), original + app_row,
                        original.replace('"DATA"', '"UNKNOWN"'),
                        original.replace('"DATA"', '"APP"'),
                        original.replace("mtd" + str(self.ids["ENV"]) + ":", "mtd" + str(self.ids["ENVBK"]) + ":"),
                        original + 'mtd99: 00001000 00001000 "OTHER"\n',
                        original.replace("mtd" + str(self.ids["APP"]) + ":", "mtd9999999999999999999999:"),
                        original.replace("004e2000", "004e1000"),
                        original.replace("00001000", "00002000")):
            with self.subTest(map=changed):
                self.map_path.write_text(changed)
                self.assert_preflight_rejection()
        self.map_path.write_text(original)

    def test_nonfactory_memory_command_line_is_rejected_before_erase(self):
        path = self.devices / "proc_cmdline"
        for value in ("mem=128M memsize=128M\n", "mem=64M memsize=128M\n", "mem=64M\n",
                      "memsize=64M\n", "mem=64M mem=64M memsize=64M\n",
                      "mem=64M memsize=64M memsize=128M\n", "mem=64M memsize=64M\0mem=128M\n", ""):
            with self.subTest(cmdline=value):
                path.write_text(value)
                self.assert_preflight_rejection()

    def test_every_device_geometry_is_preflighted_before_any_erase(self):
        for name in ("DATA", "ROOTFS", "APP"):
            original = self.info(name).read_text()
            for info in (f"4 {CAPACITY[name]} 4096 256 1024\n",
                         f"3 {CAPACITY[name] - 4096} 4096 256 1024\n",
                         f"3 {CAPACITY[name]} 65536 256 1024\n",
                         f"3 {CAPACITY[name]} 4096 0 1024\n",
                         f"3 {CAPACITY[name]} 4096 1 1024\n",
                         f"3 {CAPACITY[name]} 4096 128 1024\n",
                         f"3 {CAPACITY[name]} 4096 257 1024\n",
                         f"3 {CAPACITY[name]} 4096 2048 1024\n"):
                with self.subTest(name=name, info=info):
                    self.info(name).write_text(info)
                    self.assert_preflight_rejection(package("system"))
            self.info(name).write_text(original)
        self.info("APP").write_text(f"3 {CAPACITY['APP']} 4096 256 0\n")
        self.assert_preflight_rejection()

    def test_shifted_same_size_partition_offsets_are_rejected_before_erase(self):
        for name in ("APP", "ROOTFS", "DATA"):
            with self.subTest(partition=name):
                self.offset(name).write_text(str(OFFSETS[name] + 4096) + "\n")
                self.assert_preflight_rejection()
                self.offset(name).write_text(str(OFFSETS[name]) + "\n")

    def test_missing_or_malformed_partition_offset_is_rejected_before_erase(self):
        path = self.offset("APP")
        path.unlink()
        self.assert_preflight_rejection()
        for value in ("-1\n", "0x849000\n", "99999999999999999999999999999999\n",
                      str(OFFSETS["APP"]) + "\ntrailing", str(OFFSETS["APP"]) + "\n\0", ""):
            with self.subTest(offset=value):
                path.write_text(value)
                self.assert_preflight_rejection()

    def test_missing_last_target_descriptor_prevents_all_erases(self):
        self.device("ROOTFS").unlink()
        self.assert_preflight_rejection(package("system"))

    def test_symlink_target_descriptor_is_rejected(self):
        target = self.device("APP")
        saved = self.root / "saved-app"
        target.rename(saved)
        target.symlink_to(saved)
        self.assert_preflight_rejection()

    def test_device_lock_conflict_prevents_all_erases(self):
        with self.device("ROOTFS").open("rb") as stream:
            fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
            self.assert_preflight_rejection(package("system"))

    def test_erase_write_sync_and_readback_failure_stop_next_partition(self):
        # Each failure runs against fresh device contents in its own invocation.
        for operation in ("erase", "write", "zero", "sync", "sync-close", "readback", "read"):
            with self.subTest(operation=operation):
                for i, (name, size) in enumerate(reversed(PARTS)):
                    self.device(name).write_bytes(bytes([0x20 + i]) * size)
                log = self.devices / "operations.log"
                if log.exists():
                    log.unlink()
                self.path.write_bytes(package("system"))
                result = self.run_engine("--apply", "sd", MEIOU_UPGRADE_TEST_FAIL=operation + ":KERNEL")
                self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
                self.assertEqual(result.stdout, "")
                self.assert_written("DTB")
                self.assert_unchanged(PROTECTED | {"LOGO", "USR", "APP", "ROOTFS"})
                self.assertEqual([s for s in self.operations() if s.startswith("erase ")],
                                 ["erase DTB", "erase KERNEL"])

    def test_internal_sector_failure_stops_erases_writes_and_next_targets(self):
        self.path.write_bytes(package("system"))
        for failed_offset in (4096, 65536, CAPACITY["KERNEL"] - 4096):
            with self.subTest(failed_offset=failed_offset):
                for i, (name, size) in enumerate(reversed(PARTS)):
                    self.device(name).write_bytes(bytes([0x20 + i]) * size)
                original = self.device("KERNEL").read_bytes()
                log = self.devices / "operations.log"
                if log.exists():
                    log.unlink()
                result = self.run_engine(
                    "--apply", "sd", MEIOU_UPGRADE_TEST_TRACE_ERASE="1",
                    MEIOU_UPGRADE_TEST_FAIL=f"erase@{failed_offset}+4096:KERNEL")
                self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
                self.assertEqual(result.stdout, "")
                self.assert_written("DTB")
                self.assert_unchanged(PROTECTED | {"LOGO", "USR", "APP", "ROOTFS"})
                operations = self.operations()
                expected = [f"erase@{offset}+4096 DTB"
                            for offset in range(0, CAPACITY["DTB"], 4096)]
                expected += [f"erase@{offset}+4096 KERNEL"
                             for offset in range(0, failed_offset + 4096, 4096)]
                self.assertEqual([s for s in operations if s.startswith("erase@")], expected)
                self.assertNotIn("write KERNEL", operations)
                self.assertNotIn("sync KERNEL", operations)
                actual = self.device("KERNEL").read_bytes()
                self.assertEqual(actual[:failed_offset], b"\xff" * failed_offset)
                self.assertEqual(actual[failed_offset:], original[failed_offset:])

    def test_short_writes_are_completed_and_verified(self):
        result = self.run_engine("--apply", MEIOU_UPGRADE_TEST_SHORT_WRITE="1")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assert_written("APP")
        self.assert_unchanged(PROTECTED)

    def test_nor_driver_without_fsync_uses_preopened_close_sync_before_readback(self):
        for error in ("EINVAL", "ENOSYS"):
            with self.subTest(error=error):
                result = self.run_engine("--apply", MEIOU_UPGRADE_TEST_NO_FSYNC=error)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assert_written("APP")
                operations = self.operations()
                self.assertLess(operations.index("sync-close APP"), operations.index("read APP"))
                self.assert_unchanged(PROTECTED)

    def test_fsync_errors_other_than_unsupported_stop_next_partition(self):
        self.path.write_bytes(package("system"))
        for error in ("EIO", "EBADF", "EOPNOTSUPP"):
            with self.subTest(error=error):
                log = self.devices / "operations.log"
                if log.exists():
                    log.unlink()
                result = self.run_engine("--apply", "sd", MEIOU_UPGRADE_TEST_NO_FSYNC=error)
                self.assertEqual(result.returncode, 3, result.stdout + result.stderr)
                self.assertEqual([s for s in self.operations() if s.startswith("erase ")], ["erase DTB"])
                self.assert_unchanged(PROTECTED | {"KERNEL", "LOGO", "USR", "APP", "ROOTFS"})

    def test_test_backend_requires_explicit_root_and_never_falls_back_to_host_mtd(self):
        result = self.run_engine(MEIOU_UPGRADE_TEST_ROOT="")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("MEIOU_UPGRADE_TEST_ROOT", result.stderr)
        self.assertEqual(self.operations(), [])

    def test_watchdog_off_disables_known_anyka_timer_and_closes_exclusive_owner(self):
        result = self.run_engine("--watchdog-off")
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertEqual(result.stdout, "")
        self.assertEqual((self.devices / "watchdog.state").read_text(), "stopped\n")
        self.assertEqual(self.operations(), ["watchdog-open", "watchdog-support", "watchdog-off", "watchdog-close"])
        self.assert_unchanged()
        # The temporary driver descriptor must be closed before the launcher can proceed.
        with (self.devices / "watchdog").open("rb") as stream:
            fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)

    def test_watchdog_off_rejects_unknown_identity_without_vendor_ioctl(self):
        (self.devices / "watchdog.info").write_text("Some other watchdog\n")
        result = self.run_engine("--watchdog-off")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertEqual(result.stdout, "")
        self.assertEqual(self.operations(), ["watchdog-open", "watchdog-support", "watchdog-close"])
        self.assertEqual((self.devices / "watchdog.state").read_text(), "running\n")
        self.assert_unchanged()

    def test_watchdog_off_failure_never_reaches_flash_and_reports_failure(self):
        expected = {
            "open": [],
            "support": ["watchdog-open", "watchdog-support", "watchdog-close"],
            "disable": ["watchdog-open", "watchdog-support", "watchdog-off", "watchdog-close"],
            "close": ["watchdog-open", "watchdog-support", "watchdog-off", "watchdog-close"],
        }
        for operation, operations in expected.items():
            with self.subTest(operation=operation):
                log = self.devices / "operations.log"
                if log.exists():
                    log.unlink()
                (self.devices / "watchdog.state").write_text("stopped\n")
                result = self.run_engine("--watchdog-off", MEIOU_UPGRADE_TEST_WATCHDOG_FAIL=operation)
                self.assertEqual(result.returncode, 2, result.stdout + result.stderr)
                self.assertTrue(result.stderr)
                self.assertEqual(result.stdout, "")
                self.assertEqual(self.operations(), operations)
                state = "running\n" if operation in {"support", "disable"} else "stopped\n"
                self.assertEqual((self.devices / "watchdog.state").read_text(), state)
                self.assert_unchanged()

    def test_watchdog_off_rejects_active_owner_and_symlink_device(self):
        path = self.devices / "watchdog"
        with path.open("rb") as stream:
            fcntl.flock(stream, fcntl.LOCK_EX | fcntl.LOCK_NB)
            result = self.run_engine("--watchdog-off")
            self.assertEqual(result.returncode, 2, result.stderr)
            self.assertEqual(self.operations(), [])
            self.assertEqual((self.devices / "watchdog.state").read_text(), "stopped\n")
        saved = self.devices / "watchdog-real"
        path.rename(saved)
        path.symlink_to(saved)
        result = self.run_engine("--watchdog-off")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertEqual(self.operations(), [])
        self.assert_unchanged()

    def test_watchdog_test_command_never_falls_back_to_real_host_device(self):
        result = self.run_engine("--watchdog-off", MEIOU_UPGRADE_TEST_ROOT="")
        self.assertEqual(result.returncode, 2, result.stderr)
        self.assertIn("MEIOU_UPGRADE_TEST_ROOT", result.stderr)
        self.assertEqual(self.operations(), [])

    def start_status_runner(self, status_fd, program, extra_fds=()):
        # The bootstrap changes dispositions in the child, then execs the native
        # engine. SIGPIPE starts at its default so a broken result pipe must be
        # handled by the engine instead of accidentally relying on Python's policy.
        bootstrap = '''import os, signal, sys
fd = int(sys.argv[1])
if fd != 3:
    os.dup2(fd, 3)
    os.close(fd)
os.set_inheritable(3, True)
signal.signal(signal.SIGCHLD, signal.SIG_IGN)
signal.signal(signal.SIGPIPE, signal.SIG_DFL)
os.execv(sys.argv[2], [sys.argv[2], "--run-status", "3", *sys.argv[3:]])
'''
        environment = {k: v for k, v in os.environ.items()
                       if not k.startswith("MEIOU_UPGRADE_TEST_")}
        return subprocess.Popen([sys.executable, "-c", bootstrap, str(status_fd), str(self.binary), *program],
                                pass_fds=(status_fd, *extra_fds), env=environment,
                                stdin=subprocess.PIPE, stdout=subprocess.PIPE, stderr=subprocess.PIPE)

    def read_status_pipe(self, descriptor):
        os.set_blocking(descriptor, False)
        try:
            outcome = os.read(descriptor, 2)
            self.assertEqual(os.read(descriptor, 1), b"", "status descriptor did not reach EOF")
        except BlockingIOError:
            self.fail("status pipe stayed open after its runner exited")
        return outcome

    def test_status_runner_preserves_real_exit_status_with_inherited_sigchld_ignore(self):
        programs = [(["/bin/true"], 0), (["/bin/false"], 1),
                    ([str(self.root / "missing-program")], 1),
                    ([sys.executable, "-c", "import os, signal; os.kill(os.getpid(), signal.SIGTERM)"], 1)]
        for program, outcome in programs:
            with self.subTest(program=program):
                reader, writer = os.pipe()
                try:
                    process = self.start_status_runner(writer, program)
                    os.close(writer)
                    writer = -1
                    stdout, stderr = process.communicate(timeout=10)
                    self.assertEqual(process.returncode, outcome, stderr.decode())
                    self.assertEqual(self.read_status_pipe(reader), bytes([outcome]))
                    self.assertEqual(stdout, b"")
                    self.assertEqual(self.operations(), [])
                finally:
                    os.close(reader)
                    if writer >= 0:
                        os.close(writer)

    def test_status_runner_closes_inherited_descriptors_and_preserves_standard_io(self):
        harness = Path(self.build_temp.name) / "status-fd-probe.c"
        probe = Path(self.build_temp.name) / "status-fd-probe"
        harness.write_text('''#include <fcntl.h>
#include <unistd.h>
int main(void) {
    int fd; char buffer[128]; ssize_t length;
    for (fd = 3; fd < 256; ++fd)
        if (fcntl(fd, F_GETFD) >= 0) return 7;
    length = read(0, buffer, sizeof buffer);
    if (length < 0 || write(1, buffer, (size_t)length) != length) return 8;
    return 0;
}
''')
        result = subprocess.run(["cc", "-std=c99", "-Wall", "-Wextra", "-Werror", str(harness), "-o", str(probe)],
                                text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        reader, writer = os.pipe()
        leaked = fcntl.fcntl(writer, fcntl.F_DUPFD, 64)
        try:
            process = self.start_status_runner(writer, [str(probe)], extra_fds=(leaked,))
            os.close(writer)
            writer = -1
            os.close(leaked)
            leaked = -1
            stdout, stderr = process.communicate(input=b"standard input reaches the worker\n", timeout=10)
            self.assertEqual(process.returncode, 0, stderr.decode())
            self.assertEqual(self.read_status_pipe(reader), b"\0")
            self.assertEqual(stdout, b"standard input reaches the worker\n")
        finally:
            os.close(reader)
            if writer >= 0:
                os.close(writer)
            if leaked >= 0:
                os.close(leaked)

    def test_status_runner_rejects_regular_file_or_readonly_pipe_without_starting_worker(self):
        marker = self.root / "worker-started"
        program = [sys.executable, "-c", "from pathlib import Path; import sys; Path(sys.argv[1]).touch()", str(marker)]
        path = self.root / "not-a-status-pipe"
        path.write_bytes(b"must not be overwritten")
        with path.open("r+b") as stream:
            process = self.start_status_runner(stream.fileno(), program)
            process.communicate(timeout=10)
            self.assertEqual(process.returncode, 2)
        self.assertEqual(path.read_bytes(), b"must not be overwritten")
        self.assertFalse(marker.exists())
        reader, writer = os.pipe()
        try:
            process = self.start_status_runner(reader, program)
            os.close(writer)
            writer = -1
            process.communicate(timeout=10)
            self.assertEqual(process.returncode, 2)
            self.assertEqual(self.read_status_pipe(reader), b"")
            self.assertFalse(marker.exists())
        finally:
            os.close(reader)
            if writer >= 0:
                os.close(writer)

    def test_status_runner_checks_broken_status_pipe_instead_of_dying_from_sigpipe(self):
        reader, writer = os.pipe()
        os.close(reader)
        try:
            process = self.start_status_runner(writer, ["/bin/true"])
            os.close(writer)
            writer = -1
            stdout, stderr = process.communicate(timeout=10)
            self.assertEqual(process.returncode, 1, stderr.decode())
            self.assertEqual(stdout, b"")
            self.assertTrue(stderr)
            self.assertEqual(self.operations(), [])
        finally:
            if writer >= 0:
                os.close(writer)

    def test_production_build_has_no_test_device_override(self):
        binary = Path(self.build_temp.name) / "meiou-upgrade-production-host"
        result = subprocess.run(["make", "-C", str(SOURCE), "CC=cc", "OUTPUT=" + str(binary)],
                                text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        # Inspect only. Never run this host build against real /proc/mtd or /dev.
        self.assertNotIn(b"MEIOU_UPGRADE_TEST_", binary.read_bytes())

    def test_production_build_ignores_ambient_cc_and_uses_cross_compile(self):
        binary = Path(self.build_temp.name) / "meiou-upgrade-cross-prefix-host"
        environment = dict(os.environ, CC="definitely-not-a-compiler")
        # An empty explicit CROSS_COMPILE prefix chooses native gcc; inspect only.
        result = subprocess.run(["make", "-B", "-C", str(SOURCE), "CROSS_COMPILE=", "OUTPUT=" + str(binary)],
                                env=environment, text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertTrue(binary.read_bytes().startswith(b"\x7fELF"))

    def test_production_apply_guard_rejects_unprepared_runtime(self):
        # Exercise the actual guard with fake readlink/lstat calls. This harness
        # cannot access MTD, does not run the production engine, and needs no root.
        harness = Path(self.build_temp.name) / "guard-harness.c"
        binary = Path(self.build_temp.name) / "guard-harness"
        harness.write_text('''#include <stdio.h>
#include <string.h>
#include <unistd.h>
#include "upgrade.h"
static int scenario;
int upgrade_error(const char *format, ...) { (void)format; return -1; }
uid_t test_geteuid(void) { return scenario == 1 ? 1000 : 0; }
ssize_t test_readlink(const char *path, char *buffer, size_t size) {
    const char *value = scenario == 2 ? "/usr/sbin/meiou-upgrade" : "/tmp/meiou-upgrade.runtime/engine";
    (void)path; if (size < strlen(value)) return -1;
    memcpy(buffer, value, strlen(value)); return (ssize_t)strlen(value);
}
int test_lstat(const char *path, struct stat *info) {
    int engine = strstr(path, "/engine") != NULL;
    int lock = strstr(path, ".lock") != NULL;
    memset(info, 0, sizeof *info); info->st_uid = 0;
    info->st_mode = (engine ? S_IFREG : S_IFDIR) | 0700;
    if (scenario == 3 && engine) info->st_mode = S_IFLNK | 0700;
    if (scenario == 4 && engine) info->st_uid = 1000;
    if (scenario == 5 && lock) info->st_mode = S_IFLNK | 0700;
    if (scenario == 6 && lock) info->st_uid = 1000;
    if (scenario == 7 && lock) return -1;
    if (scenario == 8 && !engine && !lock) info->st_mode = S_IFLNK | 0700;
    return 0;
}
int main(void) {
    for (scenario = 0; scenario <= 8; ++scenario) {
        int result = upgrade_runtime_ready();
        if ((scenario == 0 && result != 0) || (scenario != 0 && result == 0)) {
            fprintf(stderr, "unexpected guard result in scenario %d\\n", scenario); return 1;
        }
    }
    return 0;
}
''')
        result = subprocess.run(["cc", "-std=c99", "-D_GNU_SOURCE", "-D_FILE_OFFSET_BITS=64",
                                 "-Dreadlink=test_readlink", "-Dlstat=test_lstat", "-Dgeteuid=test_geteuid",
                                 "-Wall", "-Wextra", "-Werror", "-I", str(SOURCE), str(harness),
                                 str(SOURCE / "runtime_guard.c"), "-o", str(binary)],
                                text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        result = subprocess.run([str(binary)], text=True, capture_output=True, timeout=5)
        self.assertEqual(result.returncode, 0, result.stderr)

    def test_reused_sha256_matches_standard_vectors_and_hashlib(self):
        harness = Path(self.build_temp.name) / "sha256-harness.c"
        binary = Path(self.build_temp.name) / "sha256-harness"
        harness.write_text('''#include <stdio.h>
#include "sha256.h"
int main(void) {
    unsigned char input[73], hash[32]; size_t n; unsigned int i;
    sha256_context ctx; sha256_starts(&ctx);
    while ((n = fread(input, 1, sizeof input, stdin)) != 0)
        sha256_update(&ctx, input, (uint32_t)n);
    if (ferror(stdin)) return 1;
    sha256_finish(&ctx, hash);
    for (i = 0; i < sizeof hash; ++i) printf("%02x", hash[i]);
    putchar('\\n'); return 0;
}
''')
        result = subprocess.run(["cc", "-std=c99", "-Wall", "-Wextra", "-Werror", "-I", str(SOURCE),
                                 str(harness), str(SOURCE / "sha256.c"), "-o", str(binary)],
                                text=True, capture_output=True, timeout=30)
        self.assertEqual(result.returncode, 0, result.stderr)
        vectors = [(b"", "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855"),
                   (b"abc", "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad"),
                   (b"abcdbcdecdefdefgefghfghighijhijkijkljklmklmnlmnomnopnopq",
                    "248d6a61d20638b8e5c026930c3e6039a33ce45964ff2167f6ecedd419db06c1"),
                   (b"a" * 1000000, "cdc76e5c9914fb9281a1c7e284d73e67f1809a48a497200e046d39ccc7112cd0")]
        vectors += [(bytes(range(256)) * n, hashlib.sha256(bytes(range(256)) * n).hexdigest())
                    for n in (1, 256, 513)]
        for data, expected in vectors:
            with self.subTest(length=len(data)):
                result = subprocess.run([str(binary)], input=data, capture_output=True, timeout=10)
                self.assertEqual(result.returncode, 0, result.stderr)
                self.assertEqual(result.stdout.decode(), expected + "\n")


if __name__ == "__main__":
    unittest.main(verbosity=2)
