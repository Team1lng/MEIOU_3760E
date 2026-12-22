#!/usr/bin/env python3
"""Run the NOR filesystem build in a disposable SDK with real image tools."""
import os
from pathlib import Path
import runpy
import shutil
import subprocess
import tempfile
import unittest
from unittest.mock import patch


SDK = Path(__file__).resolve().parents[1]
FILES = ("app.sqsh4", "usr.sqsh4", "root.sqsh4", "config.jffs2", "data.jffs2")
DESTINATIONS = ("image", "upgrade/platform", "tools/burntool")


class FilesystemPublish(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory(prefix="meiou-fs-publish-")
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name) / "SDK with spaces"
        self.fs = self.root / "rootfs"
        for sub in (*DESTINATIONS, "platform/lib", "platform/sample", "os/driver/external/sample",
                    "upgrade/meiou", "tools/boot-logo", "rootfs/ko/internal/lib", "rootfs/rootfs/usr/modules",
                    "rootfs/rootfs/usr/lib", "rootfs/rootfs/usr/sbin", "rootfs/rootfs/lib",
                    "rootfs/rootfs/etc/config", "rootfs/rootfs/etc/init.d", "rootfs/rootfs/sbin",
                    "rootfs/rootfs/app/app", "rootfs/rootfs/app/data"):
            (self.root / sub).mkdir(parents=True, exist_ok=True)
        for sub in ("make_image.sh", "partition_image.sh", "config.mk",
                    "rootfs/create_jffs2fs.sh", "rootfs/create_squashfs.sh"):
            shutil.copy2(SDK / sub, self.root / sub)
        helper = SDK / "tools/publish_filesystems.py"
        if helper.is_file():
            shutil.copy2(helper, self.root / "tools" / helper.name)
        for sub in ("ko/external", "scripts", "utils", "wifi"):
            (self.fs / sub).symlink_to(SDK / "rootfs" / sub, target_is_directory=True)
        (self.root / "platform/lib/sample.so").write_bytes(b"test shared library")
        (self.root / "upgrade/meiou/Makefile").write_text("all:\n\tprintf updater > \"$(OUTPUT)\"\n")
        (self.root / "tools/boot-logo/Makefile").write_text('all:\n\tprintf logo > "$(OUTPUT)"\n')
        (self.fs / "rootfs/app/app/version").write_text("new app")
        (self.fs / "rootfs/etc/config/version").write_text("new config")
        (self.fs / "mksquashfs").write_text(
            '#!/bin/sh\n[ "$2" != "$FAIL_IMAGE" ] || exit 37\n'
            'exec "$VENDOR_IMAGE_TOOLS/mksquashfs" "$@" -processors 1\n'
        )
        (self.fs / "mksquashfs").chmod(0o755)
        (self.fs / "mkfs.jffs2").write_text(
            '#!/bin/sh\nfor last do :; done\n[ "$last" != "$FAIL_IMAGE" ] || exit 37\n'
            'exec "$TEST_MKFS_JFFS2" "$@"\n'
        )
        (self.fs / "mkfs.jffs2").chmod(0o755)
        for directory in ("rootfs", *DESTINATIONS):
            for name in FILES:
                (self.root / directory / name).write_bytes(b"old " + name.encode())
        (self.root / "tools/burntool/u-boot.bin").write_bytes(b"reviewed USB bootloader")
        (self.root / "image/anyka_logo.rgb").write_bytes(b"existing SDK logo")

    def run_pack(self, fail_image="", variant=""):
        mkfs = os.environ.get("TEST_MKFS_JFFS2") or shutil.which("mkfs.jffs2") or str(SDK / "rootfs/mkfs.jffs2")
        return subprocess.run(["sh", "./make_image.sh", "", variant], cwd=self.root,
                              env=dict(os.environ, FAIL_IMAGE=fail_image, VENDOR_IMAGE_TOOLS=str(SDK / "rootfs"),
                                       TEST_MKFS_JFFS2=mkfs),
                              capture_output=True, text=True, timeout=90)

    def test_all_destinations_get_the_same_new_filesystems(self):
        result = self.run_pack()
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        for name in FILES:
            source = (self.fs / name).read_bytes()
            self.assertNotEqual(source, b"old " + name.encode())
            for dest in DESTINATIONS:
                actual = (self.root / dest / name).read_bytes()
                self.assertTrue(actual == source, f"{dest}/{name} differs from the generated filesystem")
        self.assertEqual((self.root / "tools/burntool/u-boot.bin").read_bytes(), b"reviewed USB bootloader")
        self.assertEqual((self.root / "upgrade/platform/anyka_logo.rgb").read_bytes(), b"existing SDK logo")
        self.assertEqual((self.fs / "rootfs/usr/sbin/meiou-boot-logo").read_bytes(), b"logo")
        factory = subprocess.run(["bash", "partition_image.sh", "app"], cwd=self.root, capture_output=True,
                                 text=True, timeout=60)
        self.assertEqual(factory.returncode, 0, factory.stdout + factory.stderr)
        payload = (self.root / "SAT_ANYKA_3760E.IMG").read_bytes().split(b"# <- this is end of image parttion\n", 1)[1]
        self.assertTrue(payload == (self.root / "tools/burntool/app.sqsh4").read_bytes())

    def test_rebuilding_sat_omits_meiou_logo(self):
        stale = self.fs / "rootfs/usr/sbin/meiou-boot-logo"
        stale.write_bytes(b"previous MEIOU build")
        result = self.run_pack(variant="Sat")
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)
        self.assertFalse(stale.exists())

    def test_logo_build_failure_stops_publication(self):
        (self.root / "tools/boot-logo/Makefile").write_text("all:\n\tfalse\n")
        result = self.run_pack()
        self.assertNotEqual(result.returncode, 0)
        for dest in DESTINATIONS:
            self.assertEqual((self.root / dest / "usr.sqsh4").read_bytes(), b"old usr.sqsh4")

    def test_generator_error_preserves_the_previous_release(self):
        for fail_image in ("config.jffs2", "usr.sqsh4"):
            with self.subTest(fail_image=fail_image):
                result = self.run_pack(fail_image)
                self.assertNotEqual(result.returncode, 0, f"ignored generator failure for {fail_image}")
                for dest in DESTINATIONS:
                    for name in FILES:
                        self.assertTrue((self.root / dest / name).read_bytes() == b"old " + name.encode(),
                                        f"{dest}/{name} changed after a generator failure")

    def test_bad_last_destination_preserves_all_previous_files(self):
        blocked = self.root / "tools/burntool/usr.sqsh4"
        blocked.unlink()
        blocked.mkdir()
        result = self.run_pack()
        self.assertNotEqual(result.returncode, 0)
        for dest in DESTINATIONS:
            for name in FILES:
                path = self.root / dest / name
                if path != blocked:
                    self.assertTrue(path.read_bytes() == b"old " + name.encode(), str(path))

    def test_rename_error_restores_replaced_and_originally_absent_files(self):
        publish = runpy.run_path(str(SDK / "tools/publish_filesystems.py"))["publish"]
        for name in FILES:
            (self.fs / name).write_bytes(b"new " + name.encode())
        absent = self.root / "image/app.sqsh4"
        absent.unlink()
        blocked = self.root / "tools/burntool/config.jffs2"
        replace = os.replace

        def fail_one_rename(source, target):
            if target == blocked and source.name == blocked.name:
                raise OSError("injected rename failure")
            replace(source, target)

        with patch("os.replace", side_effect=fail_one_rename):
            with self.assertRaisesRegex(OSError, "injected rename failure"):
                publish(self.root)
        self.assertFalse(absent.exists())
        for dest in DESTINATIONS:
            for name in FILES:
                path = self.root / dest / name
                if path != absent:
                    self.assertEqual(path.read_bytes(), b"old " + name.encode())


if __name__ == "__main__":
    unittest.main(verbosity=2)
