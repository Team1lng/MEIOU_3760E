#!/usr/bin/env python3
"""Run the production JPEG decoder and boot-logo entry point against two fb pages."""
from io import BytesIO
import os
from pathlib import Path
import subprocess
import tempfile
import unittest

from PIL import Image, ImageChops, ImageStat

SDK = Path(__file__).resolve().parents[1]
DECODER = SDK / "os/uboot/common"
PAGE = 1024 * 600 * 3
MARK = b"\xa5" * PAGE
CAPACITY = 200 * 1024
PREPARED = "meiou-boot-logo: prepared"
DISPLAYED = "meiou-boot-logo: displayed"


class BootLogo(unittest.TestCase):
    def setUp(self):
        tmp = tempfile.TemporaryDirectory()
        self.addCleanup(tmp.cleanup)
        self.root = Path(tmp.name)
        self.logo = (SDK / "image/anyka_logo.rgb").read_bytes()
        self.table = 'mtd3: 00032000 00001000 "LOGOBK"\nmtd7: 00032000 00001000 "LOGO"\n'

    def build(self):
        source = SDK / "tools/boot-logo/meiou_boot_logo.c"
        self.assertTrue(source.exists(), "No Linux LOGO renderer")
        subprocess.run(["cc", "-std=gnu99", "-O2", "-include", "string.h", "-I", str(DECODER),
                        str(source), str(DECODER / "tjpgd.c"), str(SDK / "tests/boot_logo_fb.c"),
                        "-Wl,--wrap=fopen,--wrap=open,--wrap=ioctl,--wrap=execl,--wrap=malloc",
                        "-o", str(self.root / "show")],
                       check=True)

    def prepare(self, data, table):
        (self.root / "mtd").write_text(self.table if table is None else table)
        (self.root / "logo").write_bytes(data)
        (self.root / "fb").write_bytes(MARK * 2)
        (self.root / "trace").write_text("")
        loaded = self.root / "fb-loaded"
        if loaded.exists():
            loaded.rmdir()

    def run_boot(self, arguments, front, red, fault, **env):
        result = subprocess.run(arguments, cwd=self.root, capture_output=True, text=True,
                                env=dict(os.environ, FRONT=str(front), RED_OFFSET=str(red),
                                         FAULT=fault, **env), timeout=5)
        self.assertGreaterEqual(result.returncode, 0, result.stderr)
        return result

    def back_page(self, front):
        pages = (self.root / "fb").read_bytes()
        if front in (0, 1):
            self.assertEqual(pages[front * PAGE:(front + 1) * PAGE], MARK, "front page overwritten")
        return pages[PAGE:] if front == 0 else pages[:PAGE]

    def show(self, data, front=0, red=0, fault="", table=None, expect=True):
        self.prepare(data, table)
        result = self.run_boot([str(self.root / "show")], front, red, fault)
        self.assertEqual(result.returncode == 0, expect, result.stderr)
        self.assertEqual(result.stdout.splitlines().count("PUT"), int(expect or fault == "ioctl"))
        return self.back_page(front)

    def shell(self, path, data, fault="", helper="available", already_loaded=False, **env):
        self.prepare(data, None if fault != "missing-logo" else "")
        if already_loaded:
            (self.root / "fb-loaded").mkdir()
        executable = self.root / "meiou-boot-logo"
        executable.unlink(missing_ok=True)
        if helper == "available":
            executable.symlink_to(self.root / "show")
        elif helper != "absent":
            executable.write_text(helper)
            executable.chmod(0o755)
        config = self.root / "config"
        config.mkdir(exist_ok=True)
        (config / "mac.txt").unlink(missing_ok=True)
        for stub, command in ((config / "app.sh", "echo app >> trace"),
                              (self.root / "wifi", "echo wifi >> trace")):
            stub.write_text(f"#!/bin/sh\n{command}\n")
            stub.chmod(0o755)
        for name in ("wifi-module", "mac"):
            (self.root / name).touch()
        fragment = (SDK / path).read_text().split("#安装fb驱动，检查lcd屏参，加载触摸驱动", 1)[1]
        for absolute, replacement in (
            ("/usr/sbin/meiou-boot-logo", executable),
            ("/sys/module/ak_fb", self.root / "fb-loaded"),
            ("/sys/class/net/eth0/address", self.root / "mac"),
            ("/usr/modules/rtl8188ftv.ko", self.root / "wifi-module"),
            ("/usr/sbin/wifi_driver.sh", self.root / "wifi"),
            ("cp /etc/config/app.sh /tmp", f"cp /etc/config/app.sh {self.root}"),
            ("/tmp/app.sh", self.root / "app.sh"),
            ("/etc/config", config),
        ):
            fragment = fragment.replace(absolute, str(replacement))
        stubs = '''
insmod() {
    echo "${1##*/}" >> trace
    if [ "$1" = /usr/modules/ak_fb.ko ]; then
        [ "$FAULT" != load ] && mkdir fb-loaded
    fi
}
cat() {
    case "$1" in
        */panel_compatible) echo adt,adt07029bm30-10_IPS ;;
        /proc/device-tree/*) echo disabled ;;
        *) command cat "$@" ;;
    esac
}
ifconfig() { echo network >> trace; }
'''
        result = self.run_boot(["sh", "-ec", stubs + fragment + "\nwait\n"], 0, 0, fault,
                               REQUIRE_LOAD="1", **env)
        self.assertEqual(result.returncode, 0, (result.stdout, result.stderr))
        order = (self.root / "trace").read_text().splitlines()
        self.assertEqual(order[-6:], ["ak_gui.ko", "ts_gsl.ko", "ak_eth.ko", "network", "wifi", "app"])
        return order[:-6], result.stdout.splitlines()

    def test_normal_boot_invocation(self):
        self.build()
        for path in ("bridge/main_bridge.sh", "rootfs/utils/usr/sbin/main.sh",
                     "rootfs/rootfs/usr/sbin/main.sh"):
            with self.subTest(path=path):
                order, output = self.shell(path, self.logo, REMOVE_LOGO="1")
                self.assertEqual(order, ["logo before fb", "helper insmod ak_fb.ko"])
                self.assertLess(output.index(PREPARED), output.index("INSMOD"))
                self.assertLess(output.index("INSMOD"), output.index("PUT"))
                self.assertLess(output.index("PUT"), output.index(DISPLAYED))

    def test_shell_falls_back_and_continues(self):
        self.build()
        solid = BytesIO()
        Image.new("RGB", (1024, 600), (220, 30, 10)).save(solid, "JPEG")
        cases = (
            ("dense", solid.getvalue(), "", "available", ["logo before fb"], True),
            ("oom", self.logo, "oom", "available", ["logo before fb", "cache allocation failed"], True),
            ("corrupt", self.logo[:-2] + b"\xff\xff", "", "available", ["logo before fb"], False),
            ("missing-logo", self.logo, "missing-logo", "available", [], False),
            ("exec-insmod", self.logo, "exec", "available", ["logo before fb", "helper insmod ak_fb.ko"], True),
            ("load-failure", self.logo[:-2], "load", "available", ["logo before fb"], False),
            ("helper-absent", self.logo, "", "absent", [], False),
            ("helper-exec", self.logo, "", "#!/no-test-interpreter\n", [], False),
            ("helper-killed", self.logo, "", "#!/bin/sh\nkill -9 $$\n", [], False),
        )
        for case, data, fault, helper, steps, displayed in cases:
            with self.subTest(case=case):
                order, output = self.shell("bridge/main_bridge.sh", data, fault, helper)
                expected = steps + ["ak_fb.ko"]
                if helper == "available" and fault != "missing-logo":
                    expected.append("logo " + ("before fb" if fault == "load" else "after fb"))
                if fault == "load":
                    expected.append("fb opened before load")
                self.assertEqual(order, expected)
                self.assertEqual(DISPLAYED in output, displayed)
                self.assertEqual(output.count("PUT"), int(displayed))
                self.assertEqual(PREPARED in output, fault == "exec")

    def test_shell_does_not_load_fb_twice(self):
        self.build()
        order, output = self.shell("bridge/main_bridge.sh", self.logo, fault="format")
        self.assertEqual(order, ["logo before fb", "helper insmod ak_fb.ko", "logo after fb"])
        self.assertNotIn("PUT", output)
        self.assertNotIn(DISPLAYED, output)

    def test_shell_displays_directly_if_fb_already_loaded(self):
        self.build()
        for path in ("bridge/main_bridge.sh", "rootfs/utils/usr/sbin/main.sh",
                     "rootfs/rootfs/usr/sbin/main.sh"):
            with self.subTest(path=path):
                order, output = self.shell(path, self.logo, already_loaded=True)
                self.assertEqual(order, ["logo after fb"])
                self.assertNotIn(PREPARED, output)
                self.assertEqual(output.count("PUT"), 1)
                self.assertIn(DISPLAYED, output)

    def test_cached_logo_matches_direct_decode_at_flip(self):
        self.build()
        sparse = Image.new("RGB", (1024, 600))
        sparse.paste((220, 30, 10), (7, 4, 113, 51))
        sparse.paste((10, 60, 220), (971, 565, 1024, 600))
        buf = BytesIO()
        sparse.save(buf, "JPEG", subsampling=2)
        for name, data in (("NOR logo", self.logo), ("sparse RGB", buf.getvalue())):
            data = data.ljust(CAPACITY, b"\xff")
            for front, red in ((0, 0), (0, 16), (1, 0), (1, 16)):
                with self.subTest(logo=name, front=front, red_offset=red):
                    expected_path = self.root / "expected-back"
                    expected_path.unlink(missing_ok=True)
                    expected = self.show(data, front, red)
                    expected_path.write_bytes(expected)
                    self.prepare(data, None)
                    result = self.run_boot([str(self.root / "show"), "--load-fb"], front, red, "",
                                           REQUIRE_LOAD="1", REMOVE_LOGO="1")
                    self.assertEqual(result.returncode, 0, result.stderr)
                    self.assertEqual(result.stdout.splitlines(), [PREPARED, "INSMOD", "PUT", DISPLAYED])
                    self.assertEqual(self.back_page(front), expected)

    def test_real_logo_and_color_order(self):
        self.build()
        color = Image.new("RGB", (1024, 600), (220, 30, 10))
        color.paste((10, 60, 220), (512, 0, 1024, 600))
        buf = BytesIO()
        color.save(buf, "JPEG", subsampling=0)
        for data in (self.logo, buf.getvalue()):
            reference = Image.open(BytesIO(data)).convert("RGB")
            for front, red in ((0, 0), (1, 16)):
                with self.subTest(front=front, red=red, bytes=len(data)):
                    page = self.show(data.ljust(CAPACITY, b"\xff"), front, red)
                    image = Image.frombytes("RGB", reference.size, page, "raw", "BGR" if red else "RGB")
                    diff = ImageChops.difference(image, reference)
                    self.assertLessEqual(max(ImageStat.Stat(diff).mean), 2)
                    self.assertLess(max(v[1] for v in diff.getextrema()), 12)

    def test_failure_preserves_visible_page(self):
        self.build()
        for fault in ("map-size", "stride", "single", "format", "ioctl"):
            with self.subTest(fault=fault):
                self.show(self.logo, front=1, fault=fault, expect=False)
        self.show(self.logo, front=2, expect=False)
        self.show(self.logo, table=self.table.splitlines()[0], expect=False)
        self.show(self.logo, table=self.table.replace("00032000", "00000080"), expect=False)
        wrong_size = BytesIO()
        Image.new("RGB", (40, 40)).save(wrong_size, "JPEG")
        for bad in (b"", b"other" + self.logo, self.logo[:len(self.logo)//2], self.logo[:-2],
                    self.logo[:-2].ljust(CAPACITY, b"\xff"), wrong_size.getvalue()):
            with self.subTest(length=len(bad)):
                self.show(bad, expect=False)


if __name__ == "__main__":
    unittest.main(verbosity=2)
