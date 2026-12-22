#!/usr/bin/env python3
"""Exercise cache provenance and the binary publication guard at the normal build entry."""
from pathlib import Path
import os
import shutil
import subprocess
import tempfile
import unittest

SDK = Path(__file__).resolve().parents[1]


class BootBuild(unittest.TestCase):
    def setUp(self):
        temp = tempfile.TemporaryDirectory()
        self.addCleanup(temp.cleanup)
        self.sdk = Path(temp.name)
        self.uboot = self.sdk / "os/uboot"
        for sub in ("os/uboot/board/anyka/anycloud_ak37e", "os/uboot/common", "os/uboot/include/configs",
                    "commands", "tools/burntool", "upgrade/platform", "image"):
            (self.sdk / sub).mkdir(parents=True, exist_ok=True)
        for sub in ("config.mk", "rules.mk", "os/config.mk", "os/build_uboot.sh",
                    "os/uboot/include/configs/ak_board.h"):
            shutil.copy2(SDK / sub, self.sdk / sub)
        (self.sdk / "commands/make").write_text(
            '#!/bin/sh\nprintf "%s\\n" "$1" >> "$TRACE"\n'
            'case $1 in all) cp "$BUILT_IMAGE" u-boot.bin;; esac\n'
        )
        (self.sdk / "commands/make").chmod(0o755)
        self.usb = self.sdk / "tools/burntool/u-boot.bin"
        self.usb.write_bytes(b"previous image")

    def build(self, path, ram, extra=b""):
        for dep in ("board/anyka/anycloud_ak37e/.depend.anycloud_ak37e", "common/.depend.env_common"):
            (self.uboot / dep).write_text(f"board.o: {path}/include/configs/ak_board.h\n")
        binary = self.sdk / "compiled.bin"
        binary.write_bytes(b"HEADER\0" + ("mem=mem=%s\0memsize=memsize=%s\0" % (ram,ram)).encode() + extra)
        self.trace = self.sdk / "trace"
        return subprocess.run(["bash","./build_uboot.sh"], cwd=self.sdk/"os", capture_output=True, text=True,
            env=dict(os.environ, PATH=str(self.sdk/"commands")+":"+os.environ["PATH"],
                     TRACE=str(self.trace), BUILT_IMAGE=str(binary)))

    def test_source_tree_move_invalidates_prior_objects(self):
        proc = self.build("/previous-sdk", "64M")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertEqual(self.trace.read_text().splitlines()[0], "distclean")

    def test_local_build_preserves_incremental_path(self):
        proc = self.build(self.uboot, "64M")
        self.assertEqual(proc.returncode, 0, proc.stderr)
        self.assertNotIn("distclean", self.trace.read_text().splitlines())

    def test_mismatched_compiled_environment_never_reaches_burntool(self):
        proc = self.build(self.uboot, "128M")
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(self.usb.read_bytes(), b"previous image")

    def test_binary_with_both_defaults_is_rejected(self):
        proc = self.build(self.uboot, "64M", b"mem=mem=128M\0")
        self.assertNotEqual(proc.returncode, 0)
        self.assertEqual(self.usb.read_bytes(), b"previous image")


if __name__ == "__main__":
    unittest.main(verbosity=2)
