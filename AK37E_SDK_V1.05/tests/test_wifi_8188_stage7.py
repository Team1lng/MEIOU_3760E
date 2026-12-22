#!/usr/bin/env python3
"""Exercise Wi-Fi runtime and packaging without loading any host drivers."""

import json
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile
import time
import unittest


SDK = Path(__file__).resolve().parents[1]
APP = SDK.parent / "1COM-Indoor"
MAIN = SDK / "rootfs/utils/usr/sbin/main.sh"
DRIVER = "rtl8188ftv.ko"
RUNTIME = SDK / "rootfs/scripts/wifi/rtl8188.sh"
COMPAT = RUNTIME.with_name("hi3881_reload.sh")
LEGACY = APP / "upgrade/app/hi3881_reload.sh"
CMD = """#!/usr/bin/python3
import json
import os
from pathlib import Path
import sys

root = Path(os.environ["TEST_ROOT"])
trace = root / "trace.jsonl"
sysfs = root / "sys"
name = Path(sys.argv[0]).name
args = sys.argv[1:]
args = [Path(arg).name if arg.endswith(".ko") else arg for arg in args]
with trace.open("a") as stream:
    stream.write(json.dumps([name, args]) + "\\n")

def usb_device(vendor, product):
    device = sysfs / "bus/usb/devices/realtek"
    device.mkdir(exist_ok=True)
    (device / "idVendor").write_text(vendor + "\\n")
    (device / "idProduct").write_text(product + "\\n")

if name == "sleep":
    if os.environ.get("WAIT_FOR_OWNER"):
        import time
        (root / "waiting").touch()
        time.sleep(0.025)
    count = root / "ticks"
    tick = (int(count.read_text()) if count.exists() else 0) + 1
    count.write_text(str(tick))
    if tick == int(os.environ["USB_DELAY"]):
        assert (sysfs / "class/gpio/gpio83/direction").read_text().strip() == "low"
        assert (sysfs / "module/ak_hcd").is_dir()
        usb_device("0bda", "f179")
    driver_tick = root / "driver-tick"
    if driver_tick.exists() and tick - int(driver_tick.read_text()) == int(os.environ["NET_DELAY"]):
        (sysfs / "class/net/wlan0").mkdir(exist_ok=True)
elif name == "insmod":
    if args[0] == "ak_hcd.ko":
        (sysfs / "module/ak_hcd").mkdir(exist_ok=True)
    elif args[0] == "rtl8188ftv.ko":
        if os.environ["FAIL_DRIVER"] == "1":
            sys.exit(1)
        (sysfs / "module/rtl8188ftv").mkdir(exist_ok=True)
        ticks = root / "ticks"
        (root / "driver-tick").write_text(ticks.read_text() if ticks.exists() else "0")
        if os.environ["NET_DELAY"] == "0":
            powered = (sysfs / "class/gpio/gpio83/direction").read_text().strip() == "low"
            if powered and (sysfs / "bus/usb/devices/realtek").is_dir():
                (sysfs / "class/net/wlan0").mkdir(exist_ok=True)
elif name == "rmmod":
    if args[0] == "rtl8188ftv":
        shutil_path = sysfs / "module/rtl8188ftv"
        if shutil_path.is_dir():
            shutil_path.rmdir()
elif name == "wpa_supplicant":
    sys.exit(int(os.environ["FAIL_SUPPLICANT"]))
elif name == "wpa_cli":
    gate = os.environ.get("WIFI_GATE")
    if gate:
        import time
        (root / ("entered-" + gate)).touch()
        timeout = time.monotonic() + 8
        while not (root / ("release-" + gate)).exists() and time.monotonic() < timeout:
            time.sleep(0.01)
    command = args[-1]
    if command == "ping":
        print("PONG" if os.environ["SUPPLICANT_READY"] == "1" else "FAIL")
    if command in {"reassociate", "reconnect"}:
        print("OK" if os.environ["SUPPLICANT_READY"] == "1" else "FAIL")
elif name == "pgrep":
    if not (root / "usr/modules/rtl8188ftv.ko").exists():
        sys.exit(1)
    pattern = args[-1].replace("[[:space:]]", r"\\s")
    import re
    daemon = "wpa_supplicant" if "wpa_supplicant" in pattern else "udhcpc"
    assert re.search(pattern, daemon + " -i wlan0"), args
    assert not re.search(pattern, daemon + " -i eth0"), args
    assert not re.search(pattern, daemon + " -i wlan01"), args
    if daemon == "wpa_supplicant":
        if os.environ["SUPPLICANT_STALLED"] == "1" and not (root / "wpa-stopped").exists():
            print("4322")
        else:
            sys.exit(1)
    elif os.environ["DHCP_RUNNING"] == "1":
        print("4321")
    else:
        sys.exit(1)
elif name == "kill" and args == ["4322"] and os.environ["SUPPLICANT_IGNORES_TERM"] != "1":
    (root / "wpa-stopped").touch()
"""


class SourceTest(unittest.TestCase):
    def setUp(self):
        work = tempfile.TemporaryDirectory(prefix="meiou-wifi-test-")
        self.addCleanup(work.cleanup)
        self.root = Path(work.name)

    def run_shell(self, args, env=None, cwd=None):
        return subprocess.run(args, env=env, cwd=cwd, capture_output=True, text=True, timeout=20)

    def success(self, result):
        self.assertEqual(result.returncode, 0, result.stdout + result.stderr)


class WifiRuntime(SourceTest):
    def setUp(self):
        super().setUp()
        for directory in ["sys/class/gpio/gpio26", "sys/class/gpio/gpio83",
                          "sys/class/net/eth0", "sys/module/ak_mci", "sys/bus/usb/devices",
                          "proc/sys/kernel", "proc/sys/vm", "proc/device-tree/soc/saradc@08000000",
                          "tmp", "dev", "run", "etc/config", "usr/modules",
                          "usr/sbin", "var/lib/misc", "app/app", "commands"]:
            (self.root / directory).mkdir(parents=True)
        self.write("trace.jsonl", "")
        self.write("sys/class/gpio/export", "")
        self.write("sys/class/gpio/gpio26/value", "1\n")
        self.write("sys/class/gpio/gpio83/direction", "in\n")
        self.write("sys/class/net/eth0/address", "02:00:00:00:00:01\n")
        self.write("proc/device-tree/soc/saradc@08000000/status", "disabled\n")
        self.write("etc/config/DisableApp", "")
        self.write("usr/modules/" + DRIVER, "")
        self.write("usr/modules/ak_hcd.ko", "")
        self.write("dev/urandom", "")
        commands = self.root / "commands"
        self.write("hardware.py", CMD, executable=True)
        for command in ["modprobe", "insmod", "rmmod", "killall", "pgrep", "kill",
                        "wpa_supplicant", "wpa_cli", "udhcpc", "udhcpd", "hostapd",
                        "sleep", "tcpsvd", "syslogd", "klogd", "ifconfig", "hwclock",
                        "dmesg", "app_started"]:
            (commands / command).symlink_to(self.root / "hardware.py")
        if shutil.which("busybox"):
            (commands / "mv").symlink_to(shutil.which("busybox"))
        self.write("etc/config/app.sh", f"#!/bin/sh\n{commands}/app_started\n", executable=True)
        (self.root / "usr/bin").mkdir()
        (self.root / "usr/bin/tcpsvd").symlink_to(commands / "tcpsvd")
        (self.root / "sbin").mkdir()
        (self.root / "sbin/ifconfig").symlink_to(commands / "ifconfig")
        self.install(RUNTIME, "usr/sbin/wifi_driver.sh")
        self.install(LEGACY, "app/app/hi3881_reload.sh")
        self.env = dict(os.environ, PATH=f"{commands}:/usr/bin:/bin", TEST_ROOT=str(self.root),
                        USB_DELAY="-1", NET_DELAY="0", FAIL_DRIVER="0", FAIL_SUPPLICANT="0",
                        SUPPLICANT_READY="0", SUPPLICANT_STALLED="0",
                        SUPPLICANT_IGNORES_TERM="0", DHCP_RUNNING="0")

    def write(self, path, contents, executable=False):
        file = self.root / path
        file.write_text(contents)
        if executable:
            file.chmod(0o755)

    def install(self, source, destination):
        prefixes = ["/sys", "/proc/sys", "/proc/mtd", "/proc/device-tree", "/tmp", "/var", "/etc/config", "/usr/modules",
                    "/usr/sbin/wifi_driver.sh", "/usr/bin/tcpsvd", "/sbin/ifconfig",
                    "/dev/random", "/dev/urandom", "/app/app"]
        match = re.compile(r"(?<![\w/])(?:" + "|".join(map(re.escape, prefixes)) + r")(?=$|[/\s\"'])")
        content = match.sub(lambda path: str(self.root) + path[0], source.read_text())
        self.write(destination, content, executable=True)

    def usb(self, vendor="0bda", product="f179", port="realtek"):
        (self.root / f"sys/bus/usb/devices/{port}").mkdir()
        self.write(f"sys/bus/usb/devices/{port}/idVendor", vendor + "\n")
        self.write(f"sys/bus/usb/devices/{port}/idProduct", product + "\n")

    def loaded(self, interface=True):
        (self.root / "sys/module/rtl8188ftv").mkdir()
        (self.root / "sys/module/ak_hcd").mkdir()
        if interface:
            (self.root / "sys/class/net/wlan0").mkdir()

    def run_runtime(self, mode, **settings):
        return self.run_shell(["/bin/sh", str(self.root / "usr/sbin/wifi_driver.sh"), mode],
                              env=self.env | settings)

    def boot(self, source=MAIN, **settings):
        self.install(source, "main.sh")
        return self.run_shell(["/bin/sh", str(self.root / "main.sh")], env=self.env | settings)

    def events(self):
        trace = self.root / "trace.jsonl"
        return [(name, args) for name, args in map(json.loads, trace.read_text().splitlines())]

    def assert_no_clients(self):
        self.assertTrue({"wpa_supplicant", "udhcpc", "hostapd", "udhcpd"}.isdisjoint(
            name for name, _ in self.events()), self.events())

    def assert_kept_drivers(self):
        self.assertFalse(any(name == "rmmod" for name, _ in self.events()), self.events())
        self.assertTrue((self.root / "sys/module/ak_mci").is_dir())

    def test_cold_boot_uses_correct_usb_and_waits_for_interface(self):
        self.usb(product="f178", port="wrong-product")
        self.usb(vendor="1234", port="wrong-vendor")
        self.success(self.boot(USB_DELAY="4", NET_DELAY="3"))
        events = self.events()
        load = events.index(("insmod", [DRIVER]))
        self.assertLess(events.index(("modprobe", ["usbcore"])), load)
        self.assertLess(events.index(("insmod", ["ak_hcd.ko"])), load)
        self.assertEqual(sum(name == "sleep" for name, _ in events[:load]), 4)
        for name in ["wpa_supplicant", "udhcpc"]:
            calls = [idx for idx, (command, _) in enumerate(events) if command == name]
            self.assertEqual(len(calls), 1, events)
            self.assertGreater(calls[0], load)
            self.assertGreaterEqual(sum(command == "sleep" for command, _ in events[load:calls[0]]), 3)
        self.assertNotIn(("app_started", []), events)
        self.assert_kept_drivers()

    def test_bridge_continues_starting_app_when_wifi_is_missing(self):
        (self.root / "etc/config/DisableApp").unlink()
        self.usb(product="f178", port="wrong-usb")
        self.success(self.boot(SDK / "bridge/main_bridge.sh"))
        self.assertNotIn(("insmod", [DRIVER]), self.events())
        self.assertIn(("app_started", []), self.events())
        self.assert_no_clients()

    def test_recovery_waits_for_correct_usb_and_wlan0(self):
        self.usb(product="f178", port="wrong-usb")
        self.success(self.run_runtime("recover", USB_DELAY="10", NET_DELAY="8"))
        events = self.events()
        load = events.index(("insmod", [DRIVER]))
        self.assertEqual(sum(name == "sleep" for name, _ in events[:load]), 10)
        self.assertIn(("wpa_cli", ["-i", "wlan0", "reassociate"]), events)
        self.assertIn("wpa_supplicant", [name for name, _ in events])
        self.assertIn("udhcpc", [name for name, _ in events])
        self.assert_kept_drivers()

    def test_loaded_driver_and_clients_are_reused(self):
        self.loaded()
        self.success(self.run_runtime("recover", SUPPLICANT_READY="1", DHCP_RUNNING="1"))
        events = self.events()
        self.assertIn(("wpa_cli", ["-i", "wlan0", "reassociate"]), events)
        self.assertIn(("kill", ["-USR1", "4321"]), events)
        self.assertTrue({"insmod", "modprobe", "wpa_supplicant", "udhcpc",
                         "killall"}.isdisjoint(name for name, _ in events), events)
        self.assertEqual((self.root / "sys/class/gpio/gpio83/direction").read_text(), "in\n")
        self.assert_kept_drivers()

    def test_stalled_supplicant_is_restarted_without_other_interfaces(self):
        self.loaded()
        self.success(self.run_runtime("recover", SUPPLICANT_STALLED="1"))
        events = self.events()
        stopped = events.index(("kill", ["4322"]))
        started = next(idx for idx, (name, _) in enumerate(events) if name == "wpa_supplicant")
        self.assertLess(stopped, started)
        self.assertNotIn("killall", [name for name, _ in events])
        self.assert_kept_drivers()

    def test_supplicant_that_will_not_stop_has_a_bounded_wait(self):
        self.loaded()
        result = self.run_runtime("recover", SUPPLICANT_STALLED="1", SUPPLICANT_IGNORES_TERM="1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("supplicant did not stop", result.stderr)
        self.assertEqual(sum(name == "sleep" for name, _ in self.events()), 3)
        self.assert_no_clients()
        self.assert_kept_drivers()

    def runtime_process(self, mode, **settings):
        p = subprocess.Popen(["/bin/sh", str(self.root / "usr/sbin/wifi_driver.sh"), mode],
                             env=self.env | settings, stdout=subprocess.DEVNULL,
                             stderr=subprocess.DEVNULL)
        def finish():
            if p.poll() is None:
                p.kill()
            p.wait()
        self.addCleanup(finish)
        return p

    def until(self, condition):
        deadline = time.monotonic() + 6
        while not condition():
            self.assertLess(time.monotonic(), deadline, "timed out waiting for process state")
            time.sleep(0.01)

    def test_concurrent_recovery_runs_one_owner_and_explicit_stop_waits(self):
        self.loaded()
        lock = self.root / "tmp/rtl8188-wifi.lock"
        lock.mkdir()  # empty directory left by the previous script version
        workers = [self.runtime_process("recover", WIFI_GATE="live") for _ in range(6)]
        self.until(lambda: (self.root / "entered-live").exists())
        self.until(lambda: sum(p.poll() is None for p in workers) == 1)
        owner = next(p for p in workers if p.returncode is None)
        stamp = Path(f"/proc/{owner.pid}/stat").read_text().rsplit(") ", 1)[1].split()[19]
        self.assertEqual([entry.name for entry in lock.iterdir()], [f"owner.{owner.pid}.{stamp}"])
        self.assertEqual(sum(name == "wpa_cli" for name, _ in self.events()), 1)
        stop = self.runtime_process("stop", WAIT_FOR_OWNER="1")
        self.until(lambda: (self.root / "waiting").exists())
        self.assertIsNone(stop.poll())
        self.assertFalse((self.root / "tmp/rtl8188-wifi.mode").exists())
        (self.root / "release-live").touch()
        for worker in workers:
            self.assertEqual(worker.wait(timeout=5), 0)
        self.assertEqual(stop.wait(timeout=5), 0)
        self.assertEqual((self.root / "tmp/rtl8188-wifi.mode").read_text().strip(), "stop")
        self.assertFalse(lock.exists())

    def test_explicit_request_times_out_without_stealing_the_live_lock(self):
        self.loaded()
        owner = self.runtime_process("boot", WIFI_GATE="timeout")
        self.until(lambda: (self.root / "entered-timeout").exists())
        try:
            result = self.run_runtime("sta")
            self.assertNotEqual(result.returncode, 0)
            self.assertIn("another Wi-Fi operation is still running", result.stderr)
            self.assertEqual(sum(name == "sleep" for name, _ in self.events()), 30)
            self.assertEqual(sum(name == "wpa_cli" for name, _ in self.events()), 1)
            self.assertIsNone(owner.poll())
        finally:
            (self.root / "release-timeout").touch()
        self.assertEqual(owner.wait(timeout=5), 0)

    def test_killed_lock_owner_can_be_recovered_while_still_a_zombie(self):
        self.loaded()
        owner = self.runtime_process("boot", WIFI_GATE="killed")
        self.until(lambda: (self.root / "entered-killed").exists())
        owner.kill()
        stat = Path(f"/proc/{owner.pid}/stat")
        self.until(lambda: stat.read_text().rsplit(") ", 1)[1].split()[0] == "Z")
        self.success(self.run_runtime("recover"))
        (self.root / "release-killed").touch()
        self.assertEqual(owner.wait(), -9)
        self.assertEqual(sum(name == "wpa_cli" for name, _ in self.events()), 2)
        self.assertFalse((self.root / "tmp/rtl8188-wifi.lock").exists())

    def test_live_pid_with_old_start_time_is_stale(self):
        self.loaded()
        lock = self.root / "tmp/rtl8188-wifi.lock"
        lock.mkdir()
        token = f"{os.getpid()}.0"
        (lock / f"owner.{token}").touch()
        stage = lock.with_name(lock.name + ".stage." + token)
        (stage / lock.name).mkdir(parents=True)
        (stage / lock.name / f"owner.{token}").touch()
        self.success(self.run_runtime("recover"))
        self.assertFalse(stage.exists())
        self.assertIn("wpa_cli", [name for name, _ in self.events()])
        self.assertFalse(lock.exists())

    def test_loaded_driver_waits_for_wlan0_without_reloading(self):
        self.loaded(interface=False)
        result = self.run_runtime("recover")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("wlan0", result.stdout + result.stderr)
        self.assertEqual(sum(name == "sleep" for name, _ in self.events()), 8)
        self.assertTrue({"insmod", "modprobe"}.isdisjoint(name for name, _ in self.events()))
        self.assert_no_clients()
        self.assert_kept_drivers()

    def test_missing_correct_device_never_inserts_wifi_driver(self):
        self.usb(product="f178", port="wrong-usb")
        result = self.run_runtime("recover")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("f179", (result.stdout + result.stderr).lower())
        self.assertNotIn(("insmod", [DRIVER]), self.events())
        self.assertEqual(sum(name == "sleep" for name, _ in self.events()), 10)
        self.assert_no_clients()
        self.assert_kept_drivers()

    def test_failed_insmod_never_starts_wifi_clients(self):
        self.usb()
        result = self.run_runtime("recover", FAIL_DRIVER="1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn(("insmod", [DRIVER]), self.events())
        self.assert_no_clients()
        self.assert_kept_drivers()

    def test_failed_wpa_never_starts_dhcp(self):
        self.loaded()
        result = self.run_runtime("recover", FAIL_SUPPLICANT="1")
        self.assertNotEqual(result.returncode, 0)
        self.assertIn("wpa_supplicant", [name for name, _ in self.events()])
        self.assertNotIn("udhcpc", [name for name, _ in self.events()])
        self.assert_kept_drivers()

    def test_se_boards_skip_automatic_start_and_recovery(self):
        self.write("sys/class/gpio/gpio26/value", "0\n")
        self.usb()
        self.success(self.boot())
        self.success(self.run_runtime("recover"))
        self.assertNotIn(("insmod", [DRIVER]), self.events())
        self.assertNotIn(("insmod", ["ak_hcd.ko"]), self.events())
        self.assert_no_clients()
        self.assertEqual((self.root / "sys/class/gpio/gpio83/direction").read_text(), "in\n")

    def test_other_config_keeps_generic_usb(self):
        (self.root / "usr/modules" / DRIVER).unlink()
        self.success(self.boot())
        self.assertIn(("insmod", ["ak_hcd.ko"]), self.events())
        self.assertNotIn(("insmod", [DRIVER]), self.events())
        self.assert_no_clients()

    def test_explicit_ap_stop_and_sta_control_background_recovery(self):
        self.loaded()
        self.success(self.run_runtime("ap"))
        self.assertIn(("hostapd", [str(self.root / "etc/config/hostapd.conf"), "-B"]), self.events())
        self.assertNotIn("wpa_supplicant", [name for name, _ in self.events()])
        in_ap = self.events()
        self.success(self.run_runtime("recover"))
        self.assertEqual(self.events(), in_ap)
        self.success(self.run_runtime("stop"))
        self.assertIn(("ifconfig", ["wlan0", "down"]), self.events())
        after_stop = self.events()
        self.success(self.run_runtime("recover"))
        self.assertEqual(self.events(), after_stop)
        self.success(self.run_runtime("sta"))
        self.assertIn("wpa_supplicant", [name for name, _ in self.events()])
        self.assert_kept_drivers()

    def test_app_wrapper_recovers_against_old_usr(self):
        # Old USR would blindly reload RTL8188FTV if asked to start STA.
        self.write("usr/sbin/wifi_driver.sh",
                   "#!/bin/sh\nrmmod rtl8188ftv\nrmmod ak_mci\n", executable=True)
        self.install(RUNTIME, "app/app/rtl8188.sh")
        self.write("usr/modules/hi3881.ko", "")
        self.write("usr/modules/wifi_soc.ko", "")
        self.loaded()
        command = self.root / "app/app/hi3881_reload.sh"
        self.success(self.run_shell(["/bin/sh", str(command)], env=self.env))
        self.assertIn(("wpa_cli", ["-i", "wlan0", "reassociate"]), self.events())
        self.assertIn("wpa_supplicant", [name for name, _ in self.events()])
        self.assert_kept_drivers()

    def test_app_wrapper_falls_back_to_new_usr_when_needed(self):
        self.loaded()
        command = self.root / "app/app/hi3881_reload.sh"
        self.success(self.run_shell(["/bin/sh", str(command)], env=self.env))
        self.assertIn(("wpa_cli", ["-i", "wlan0", "reassociate"]), self.events())
        self.assert_kept_drivers()

    def test_other_app_wifi_keeps_existing_legacy_path(self):
        (self.root / "usr/modules" / DRIVER).unlink()
        self.write("usr/modules/hi3881.ko", "")
        command = self.root / "app/app/hi3881_reload.sh"
        self.success(self.run_shell(["/bin/sh", str(command)], env=self.env))
        self.assertIn(("insmod", ["hi3881.ko"]), self.events())
        self.assertIn("wpa_supplicant", [name for name, _ in self.events()])


class WifiBuild(SourceTest):
    def test_complete_scripts_have_portable_shell_syntax(self):
        self.assertEqual(COMPAT.read_bytes(), LEGACY.read_bytes())
        for path in [MAIN, SDK / "bridge/main_bridge.sh",
                     SDK / "rootfs/rootfs/usr/sbin/main.sh", RUNTIME, LEGACY]:
            with self.subTest(path=path):
                self.success(self.run_shell(["/bin/sh", "-n", str(path)]))

    def test_packager_selects_product_module_and_scripts(self):
        shutil.copy2(SDK / "config.mk", self.root / "config.mk")
        modules = self.root / "rootfs/rootfs/usr/modules"
        modules.mkdir(parents=True)
        source = self.root / "rootfs/ko/external"
        (source / "hi3881").mkdir(parents=True)
        shutil.copy2(SDK / "rootfs/ko/external" / DRIVER, source / DRIVER)
        for name in ["hi3881.ko", "ak_mci.ko"]:
            shutil.copy2(SDK / "rootfs/ko/external/hi3881" / name, source / "hi3881" / name)
        (self.root / "rootfs/rootfs/usr/sbin").mkdir()
        (self.root / "rootfs/scripts/wifi").mkdir(parents=True)
        shutil.copy2(RUNTIME, self.root / "rootfs/scripts/wifi/rtl8188.sh")
        shutil.copy2(COMPAT, self.root / "rootfs/scripts/wifi/hi3881_reload.sh")
        (self.root / "rootfs/wifi").mkdir()
        (self.root / "rootfs/wifi/placeholder").touch()
        sdk = self.root / "SDK"
        sdk.mkdir()
        for child in ["rootfs", "config.mk"]:
            (self.root / child).rename(sdk / child)
        script = (SDK / "make_image.sh").read_text()
        definitions = []
        for name in ["get_config_info", "process_wifi_driver", "process_wifi_scripts"]:
            match = re.search(r"(?ms)^" + name + r"\(\)\s*\n\{.*?^\}\s*$", script)
            self.assertIsNotNone(match, name)
            definitions.append(match.group())
        self.success(self.run_shell(
            ["/bin/bash", "-ec", "\n".join(definitions)
             + "\nget_config_info\ncd rootfs\nprocess_wifi_driver\nprocess_wifi_scripts\n"],
            cwd=sdk))
        rootfs = sdk / "rootfs/rootfs"
        with self.subTest(artifact="USR module"):
            self.assertEqual((rootfs / "usr/modules" / DRIVER).read_bytes(),
                             (SDK / "rootfs/ko/external" / DRIVER).read_bytes())
            self.assertFalse((rootfs / "usr/modules/hi3881.ko").exists())
        with self.subTest(artifact="USR runtime"):
            self.assertEqual((rootfs / "usr/sbin/wifi_driver.sh").read_bytes(), RUNTIME.read_bytes())
        with self.subTest(artifact="full system APP runtime"):
            self.assertTrue((rootfs / "app/app/rtl8188.sh").is_file())
            self.assertEqual((rootfs / "app/app/rtl8188.sh").read_bytes(), RUNTIME.read_bytes())
            self.assertEqual((rootfs / "app/app/hi3881_reload.sh").read_bytes(), LEGACY.read_bytes())

    def test_app_only_ota_contains_same_product_script(self):
        upgrade = self.root / "upgrade"
        payload = upgrade / "app"
        payload.mkdir(parents=True)
        (payload / LEGACY.name).write_bytes(b"custom payload recovery")
        (payload / "ANYKA37E.BIN").write_bytes(b"fixture")
        tools = upgrade / "tools"
        tools.mkdir()
        squash = tools / "mksquashfs"
        squash.write_text('#!/bin/sh\ncp -a "$1/." "$TEST_CAPTURE/"\n')
        squash.chmod(0o755)
        packager = self.root / "sdk/upgrade/meiou/build_package.py"
        packager.parent.mkdir(parents=True)
        packager.write_text('# Fixture mksquashfs records the actual payload directory.\n')
        (self.root / "sdk/rootfs/scripts/wifi").mkdir(parents=True)
        shutil.copy2(RUNTIME, self.root / "sdk/rootfs/scripts/wifi/rtl8188.sh")
        shutil.copy2(COMPAT, self.root / "sdk/rootfs/scripts/wifi/hi3881_reload.sh")
        config = self.root / "sdk/config.mk"
        shutil.copy2(SDK / "config.mk", config)
        shutil.copy2(APP / "upgrade/make_image.sh", upgrade / "make_image.sh")
        capture = self.root / "captured"
        capture.mkdir()
        env = dict(os.environ, MEIOU_SDK_ROOT=str(self.root / "sdk"), TEST_CAPTURE=str(capture))
        self.success(self.run_shell(["/bin/sh", str(upgrade / "make_image.sh")], env=env))
        staged = capture / "rtl8188.sh"
        self.assertTrue(staged.is_file())
        self.assertEqual(staged.read_bytes(), RUNTIME.read_bytes())
        self.assertEqual(staged.stat().st_mode & 0o777, 0o755)
        self.assertEqual((capture / LEGACY.name).stat().st_mode & 0o777, 0o755)
        self.assertEqual((capture / LEGACY.name).read_bytes(), LEGACY.read_bytes())
        self.assertFalse((payload / "rtl8188.sh").exists())
        self.assertEqual((payload / LEGACY.name).read_bytes(), b"custom payload recovery")
        # An older/generic SDK and a different radio must pack their own APP payload.
        shutil.rmtree(self.root / "sdk/rootfs/scripts/wifi")
        for wifi_type in ("hi3881", None):
            with self.subTest(wifi_type=wifi_type):
                if wifi_type:
                    config.write_text(f"WIFI_TYPE={wifi_type}\n")
                else:
                    config.unlink()
                shutil.rmtree(capture)
                capture.mkdir()
                self.success(self.run_shell(["/bin/sh", str(upgrade / "make_image.sh")], env=env))
                self.assertFalse((capture / "rtl8188.sh").exists())
                self.assertEqual((capture / LEGACY.name).read_bytes(), b"custom payload recovery")

    def test_sync_app_does_not_restore_obsolete_generated_script(self):
        sdk = self.root / "sdk"
        dest = sdk / "rootfs/rootfs/app/app"
        dest.mkdir(parents=True)
        (dest / "hi3881_reload.sh").write_text("obsolete rtl8188ftv reload script")
        payload = self.root / "source"
        payload.mkdir()
        (payload / LEGACY.name).write_text("obsolete uploaded reload script")
        (payload / "ANYKA37E.BIN").write_bytes(b"fixture")
        (sdk / "rootfs/scripts/wifi").mkdir(parents=True)
        shutil.copy2(RUNTIME, sdk / "rootfs/scripts/wifi/rtl8188.sh")
        shutil.copy2(COMPAT, sdk / "rootfs/scripts/wifi/hi3881_reload.sh")
        shutil.copy2(SDK / "config.mk", sdk / "config.mk")
        shutil.copy2(SDK / "sync_app.sh", sdk / "sync_app.sh")
        self.success(self.run_shell(["/bin/bash", str(sdk / "sync_app.sh"), str(payload)]))
        self.assertEqual((dest / "hi3881_reload.sh").read_bytes(), LEGACY.read_bytes())
        self.assertEqual((dest / "rtl8188.sh").read_bytes(), RUNTIME.read_bytes())

    def test_compiled_board_uses_usb_and_preserves_sd_card(self):
        output = self.root / "board.dts"
        dtb = self.root / "board.dtb"
        result = self.run_shell(
            ["gcc", "-E", "-P", "-nostdinc", "-undef", "-D__DTS__",
             "-x", "assembler-with-cpp", "-I", str(SDK / "os/kernel/arch/arm/boot/dts"),
             "-I", str(SDK / "os/kernel/include"),
             str(SDK / "bridge/EVB_CBDM_AK3760E_V1.0.1.dts")])
        self.success(result)
        output.write_text(result.stdout)
        self.success(self.run_shell(["dtc", "-@", "-I", "dts", "-O", "dtb",
                                     "-o", str(dtb), str(output)]))
        for alias, expected in [("mmc0", "disable"), ("mmc1", "okay"), ("usb", "okay")]:
            node = subprocess.check_output(
                ["fdtget", "-t", "s", str(dtb), "/aliases", alias], text=True).strip()
            status = subprocess.check_output(
                ["fdtget", "-t", "s", str(dtb), node, "status"], text=True).strip()
            self.assertEqual(status, expected, alias)


HEALTH_TEST = r"""
#include <assert.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

int Wlan0HealthCheck(int interval, int count, void (*handler)(void *));
static int state, attempts, pings, opened, seconds, realtek;

int __wrap_access(const char *name, int flags)
{
    assert(strcmp(name, "/usr/modules/rtl8188ftv.ko") == 0 ||
           strcmp(name, "/sys/module/rtl8188ftv") == 0);
    return realtek ? 0 : -1;
}
int __wrap_clock_gettime(clockid_t id, struct timespec *time)
{
    time->tv_sec = seconds += 3;
    time->tv_nsec = 0;
    return 0;
}
int __wrap_socket(int domain, int kind, int protocol) { return 10; }
int __wrap_ioctl(int fd, unsigned long request, ...) { return state == 0 ? -1 : 0; }
int __wrap_close(int fd) { return 0; }

FILE *__wrap_popen(const char *command, const char *mode)
{
    FILE *stream = tmpfile();
    assert(stream);
    opened++;
    if (strstr(command, "wpa_cli")) {
        if (state != 1 && state != 6)
            fputs(state == 2 ? "DISCONNECTED\n" : "COMPLETED\n", stream);
    } else if (strstr(command, "ip route")) {
        if (state > 3)
            fputs("192.168.0.1\n", stream);
    } else {
        abort();
    }
    rewind(stream);
    return stream;
}

int __wrap_pclose(FILE *stream)
{
    opened--;
    return fclose(stream);
}

int __wrap_system(const char *command)
{
    pings++;
    assert(strstr(command, "192.168.0.1"));
    return state == 5 || state == 6 ? 0 : 1;
}

static void recover(void *argument) { attempts++; }

int main(int argc, char **argv)
{
    assert(argc == 3);
    int first_state = atoi(argv[1]);
    realtek = atoi(argv[2]);
    int expected_status = first_state == 2 ? 2 : (first_state == 6 ? 1 : -1);
    state = first_state;
    for (int i = 1; i <= 4; i++) {
        assert(Wlan0HealthCheck(1000, 2, recover) == expected_status);
        assert(opened == 0);
        int legacy_failure = first_state == 1 || first_state == 4;
        int expected_attempts = realtek ? i / 2 : (legacy_failure && i >= 2);
        assert(attempts == expected_attempts);
    }
    assert(pings == ((first_state == 4 || first_state == 6) ? 4 : 0));
    state = 5;
    assert(Wlan0HealthCheck(1000, 2, recover) == 1);
    int previous = attempts;
    state = 4;
    assert(Wlan0HealthCheck(1000, 2, recover) == -1);
    assert(attempts == previous);
    assert(Wlan0HealthCheck(1000, 2, recover) == -1);
    assert(attempts == previous + 1);
    return 0;
}
"""


def c_function(source, name):
    found = re.search(r"(?ms)^\w[^\n]+\b" + name + r"\([^\n]*\)\s*\{.*?^\}", source)
    if not found:
        raise AssertionError(name)
    return found.group()


class WifiApp(SourceTest):
    def compile_c(self, program, *others):
        harness = self.root / "harness.c"
        harness.write_text(program)
        binary = self.root / "harness"
        self.success(self.run_shell(["gcc", "-std=gnu11", str(harness), *map(str, others),
                                     "-o", str(binary)]))
        return binary

    def test_health_detects_interface_association_and_gateway_failures_and_retries(self):
        binary = self.compile_c(
            HEALTH_TEST, APP / "src/api/network/ping_host.c",
            "-Wl,--wrap=access,--wrap=clock_gettime,--wrap=socket,--wrap=ioctl,"
            "--wrap=close,--wrap=popen,--wrap=pclose,--wrap=system")
        for state in range(5):
            with self.subTest(state=state):
                self.success(self.run_shell([str(binary), str(state), "1"], cwd=self.root))
        for state in (0, 1, 2, 4, 6):
            with self.subTest(other_board_state=state):
                self.success(self.run_shell([str(binary), str(state), "0"], cwd=self.root))

    def test_user_shutdown_blocks_and_an_explicit_reconnect_allows_recovery(self):
        source = (APP / "src/api/wlan/wlan.c").read_text()
        binary = self.compile_c(r"""
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <assert.h>
static atomic_bool wifi_manually_disconnected;
int system(const char *value) { return 0; }
""" + c_function(source, "wifi_reconnect_allowed") + "\n" +
            c_function(source, "turn_off_wlan_break") + "\n" +
            c_function(source, "turn_on_walan_reconnect") + r"""
int main(void) {
    assert(wifi_reconnect_allowed());
    turn_off_wlan_break();
    assert(!wifi_reconnect_allowed());
    turn_on_walan_reconnect();
    assert(wifi_reconnect_allowed());
}
""")
        self.success(self.run_shell([str(binary)], cwd=self.root))

    def test_actual_mqtt_offline_transition_queues_recovery_once(self):
        tuya = (APP / "src/api/wlan/tuya_sdk.c").read_text()
        binary = self.compile_c(r"""
#include <stdbool.h>
#include <stdio.h>
#include <assert.h>
typedef unsigned char BYTE_T;
enum { STAT_UNPROVISION, STAT_CLOUD_CONN, STAT_MQTT_ONLINE,
       WF_START_AP_ONLY, STAT_MQTT_OFFLINE };
static bool p2p_online, product = true;
static int queued;
static void ipc_app_sync_utc_time(void) {}
static void tuya_app_enable_p2p_func(void) {}
int Wlan0UsesRtl8188(void) { return product; }
bool tuya_mqtt_offline_event(void) { queued++; return true; }
""" + c_function(tuya, "tuya_status_change_func") + r"""
int main(void) {
    tuya_status_change_func(STAT_MQTT_OFFLINE);
    assert(queued == 0);
    tuya_status_change_func(STAT_MQTT_ONLINE);
    tuya_status_change_func(STAT_MQTT_OFFLINE);
    assert(queued == 1 && !p2p_online);
    tuya_status_change_func(STAT_MQTT_OFFLINE);
    tuya_status_change_func(STAT_MQTT_ONLINE);
    tuya_status_change_func(WF_START_AP_ONLY);
    assert(queued == 1);
    product = false;
    tuya_status_change_func(STAT_MQTT_ONLINE);
    tuya_status_change_func(STAT_MQTT_OFFLINE);
    assert(queued == 1);
}
""")
        self.success(self.run_shell([str(binary)], cwd=self.root))

    def test_application_entries_use_the_common_driver_and_respect_disabled_wifi(self):
        source = (APP / "src/layout/user_data.c").read_text()
        binary = self.compile_c(r"""
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include <assert.h>
enum { WLAN_NET, WIRED_NET };
static struct { int pairing_mode; struct { bool wifi_connect_flag; } wifi; } config;
static int layout_add_wifi, layout_setting_wifi, layout_connect_wifi, other;
static int *layout = &other;
static bool realtek = true, board_wifi = true, wifi_allowed = true;
static const char *command;
#define user_data_get() (&config)
int Wlan0UsesRtl8188(void) { return realtek; }
bool wifi_usb_module_enable(void) { return board_wifi; }
bool wifi_reconnect_allowed(void) { return wifi_allowed; }
static int *current_layout_get(void) { return layout; }
int system(const char *value) { command = value; return 0; }
""" + c_function(source, "wifi_recover") + "\n" +
            c_function(source, "wlan0_health_handler") + r"""
static void expect(const char *value) {
    if (value)
        assert(command && strcmp(command, value) == 0);
    else
        assert(!command);
    command = 0;
}
int main(void) {
    wlan0_health_handler(0);
    expect("/app/app/hi3881_reload.sh");
    wifi_recover(true);
    expect("/app/app/hi3881_reload.sh");
    config.pairing_mode = WIRED_NET;
    wifi_recover(true);
    expect(0);
    config.pairing_mode = WLAN_NET;
    board_wifi = false;
    wlan0_health_handler(0);
    expect(0);
    board_wifi = true;
    wifi_allowed = false;
    wifi_recover(true);
    expect(0);
    wifi_allowed = true;
    layout = &layout_setting_wifi;
    wifi_recover(true);
    expect(0);
    realtek = false;
    wlan0_health_handler(0);
    expect("/usr/sbin/wifi_driver.sh sta &");
    wifi_recover(true);
    expect(0);
    config.wifi.wifi_connect_flag = true;
    wifi_recover(true);
    expect("/app/app/hi3881_reload.sh");
}
""")
        self.success(self.run_shell([str(binary)], cwd=self.root))
        for name, count in [("layout_monitor.c", 2), ("layout_standby.c", 1)]:
            source = (APP / "src/layout" / name).read_text()
            cases = re.findall(r"case TUYA_EVENT_MQTT_OFFLINE:\s*\{?(.*?)\bbreak;", source, re.S)
            self.assertEqual(len(cases), count)
            for case in cases:
                self.assertIn("wifi_recover(true);", case)


if __name__ == "__main__":
    unittest.main(verbosity=2)
