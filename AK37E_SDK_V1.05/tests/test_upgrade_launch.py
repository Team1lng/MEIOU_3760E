#!/usr/bin/env python3
"""Run only pre-destructive launcher paths using isolated command substitutes."""
from pathlib import Path
import os
import signal
import subprocess
import tempfile
import time
import unittest

SDK = Path(__file__).resolve().parents[1]
SCRIPTS = SDK / 'rootfs/utils/sbin'


class UpgradeLaunch(unittest.TestCase):
    def setUp(self):
        self.temp = tempfile.TemporaryDirectory(prefix='meiou-launch-test-')
        self.addCleanup(self.temp.cleanup)
        self.root = Path(self.temp.name)
        for name in ('tmp', 'proc/sys/kernel', 'sd/firmware', 'data', 'bin'):
            (self.root/name).mkdir(parents=True, exist_ok=True)
        (self.root/'proc/meminfo').write_text('MemAvailable: 65536 kB\n')
        (self.root/'proc/sys/kernel/hotplug').write_text('/sbin/mdev\n')
        (self.root/'proc/sys/kernel/modprobe').write_text('/sbin/modprobe\n')
        self.log = self.root/'commands'
        self.bb = self.root/'bin/busybox'
        # Destructive operations are never delegated to host commands.
        self.bb.write_text('#!/bin/sh\ncase "$1" in kill|killall|reboot|umount|mount) '
                           'echo "FORBIDDEN $*" >>"$LOG"; exit 99;; esac\nexec "$@"\n')
        self.bb.chmod(0o755)
        self.engine = self.root/'bin/engine'
        self.engine.write_text('#!/bin/sh\necho "$*" >>"$LOG"\nexit 7\n')
        self.engine.chmod(0o755)

    def copy_script(self, name):
        source = SCRIPTS/name
        self.assertTrue(source.exists(), 'trusted upgrade launcher missing')
        text = source.read_text()
        replacements = {'TMP=/tmp': 'TMP='+str(self.root/'tmp'),
                        'PROC=/proc': 'PROC='+str(self.root/'proc'),
                        'DATA=/app/data': 'DATA='+str(self.root/'data'),
                        'SD=/mnt/tf': 'SD='+str(self.root/'sd'),
                        'BB=/bin/busybox': 'BB='+str(self.bb),
                        'ENGINE=/usr/sbin/meiou-upgrade': 'ENGINE='+str(self.engine),
                        'LAUNCH=/sbin/meiou-upgrade-launch': 'LAUNCH='+str(self.root/'bin/launch')}
        for a, b in replacements.items():
            text = text.replace(a, b)
        path = self.root/'bin'/name
        path.write_text(text); path.chmod(0o755)
        return path

    def run_script(self, script, *args):
        return subprocess.run(['sh', str(script), *map(str, args)],
                              env={**os.environ, 'LOG': str(self.log)}, capture_output=True, text=True, timeout=5)

    def test_failed_preflight_does_not_copy_stop_or_launch(self):
        script = self.copy_script('meiou-upgrade-launch')
        package = self.root/'tmp/meiou-ota.pkg'; package.write_bytes(b'bad package')
        result = self.run_script(script, 'app', package)
        self.assertNotEqual(result.returncode, 0)
        self.assertEqual(self.log.read_text().splitlines(), ['--check app '+str(package)])
        self.assertFalse((self.root/'tmp/meiou-upgrade.lock').exists())
        self.assertFalse((self.root/'tmp/meiou-upgrade.runtime').exists())

    def test_lock_rejects_concurrent_upgrade(self):
        script = self.copy_script('meiou-upgrade-launch')
        package = self.root/'tmp/meiou-ota.pkg'; package.write_bytes(b'package')
        (self.root/'tmp/meiou-upgrade.lock').mkdir()
        self.assertNotEqual(self.run_script(script, 'app', package).returncode, 0)
        self.assertFalse(self.log.exists())
        self.assertTrue((self.root/'tmp/meiou-upgrade.lock').exists())

    def test_sd_requires_real_mount_and_no_tmp_fallback(self):
        script = self.copy_script('meiou-upgrade-launch')
        package = self.root/'sd/SAT_ANYKAOS_test'; package.write_bytes(b'package')
        (self.root/'proc/mounts').write_text('none '+str(self.root/'sd')+' tmpfs rw 0 0\n')
        self.assertNotEqual(self.run_script(script, 'sd', package).returncode, 0)
        self.assertFalse(self.log.exists())

    def test_retained_sd_system_package_is_not_reapplied_after_app_ota(self):
        script = self.copy_script('meiou-upgrade-launch')
        system_id, ota_id = '1'*64, '2'*64
        self.engine.write_text('#!/bin/sh\necho '+system_id+'\n')
        # The legacy single marker would have been overwritten by the newer OTA.
        (self.root/'data/last-upgrade.sha256').write_text(ota_id+'\n')
        (self.root/'data/last-sd-upgrade.sha256').write_text(system_id+'\n')
        (self.root/'data/last-app-upgrade.sha256').write_text(ota_id+'\n')
        (self.root/'proc/mounts').write_text('/dev/mmcblk0p1 '+str(self.root/'sd')+' vfat rw 0 0\n')
        self.bb.write_text('#!/bin/sh\nif [ "$1" = df ]; then printf "Filesystem 1024-blocks Used Available Capacity Mounted\\nnone 4096 3072 1024 75%% /tmp\\n"; exit 0; fi\nexec "$@"\n')
        package = self.root/'sd/SAT_ANYKAOS_system'; package.write_bytes(b'system')
        result = self.run_script(script, 'sd', package)
        self.assertEqual(result.returncode, 0, result.stderr)
        self.assertIn('already installed', result.stdout)
        self.assertFalse((self.root/'tmp/meiou-upgrade.runtime').exists())

    def test_repeated_package_returns_without_stopping_services(self):
        script = self.copy_script('meiou-upgrade-launch')
        digest = '1'*64
        self.engine.write_text('#!/bin/sh\nprintf "%s\\n" '+digest+'\n')
        (self.root/'data/last-app-upgrade.sha256').write_text(digest+'\n')
        package = self.root/'tmp/meiou-ota.pkg'; package.write_bytes(b'package')
        self.assertEqual(self.run_script(script, 'app', package).returncode, 0)
        self.assertFalse(self.log.exists())
        self.assertFalse((self.root/'tmp/meiou-upgrade.runtime').exists())

    def test_runtime_space_shortage_prevents_quiescing(self):
        script = self.copy_script('meiou-upgrade-launch')
        self.engine.write_text('#!/bin/sh\necho '+'1'*64+'\n')
        self.bb.write_text('#!/bin/sh\nif [ "$1" = df ]; then printf "Filesystem 1024-blocks Used Available Capacity Mounted\\nnone 4096 3072 1024 75%% /tmp\\n"; exit 0; fi\n'
                           'case "$1" in kill|reboot|umount) echo FORBIDDEN >>"$LOG"; exit 99;; esac\nexec "$@"\n')
        package = self.root/'tmp/meiou-ota.pkg'; package.write_bytes(b'package')
        result = self.run_script(script, 'app', package)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('insufficient space', result.stderr)
        self.assertFalse(self.log.exists())
        self.assertFalse((self.root/'tmp/meiou-upgrade.runtime').exists())

    def test_active_watchdog_rejects_before_any_process_is_stopped(self):
        runtime, package = self.prepare_handoff()
        (runtime/'engine').write_text('#!/bin/sh\necho '+'1'*64+'\n')
        (self.root/'proc/22/fd').mkdir(parents=True)
        (self.root/'proc/22/fd/5').symlink_to('/dev/watchdog')
        result = self.run_script(runtime/'launch', '--execute', 'app', package, '1'*64)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('watchdog', result.stderr)
        self.assertFalse(self.log.exists(), 'must refuse before signalling PID 1 or users')
        self.assertFalse((self.root/'tmp/meiou-upgrade.lock').exists())

    def test_low_physical_memory_rejects_even_when_tmpfs_has_space(self):
        script = self.copy_script('meiou-upgrade-launch')
        self.engine.write_text('#!/bin/sh\necho '+'1'*64+'\n')
        (self.root/'proc/meminfo').write_text('MemAvailable: 1 kB\n')
        package = self.root/'tmp/meiou-ota.pkg'; package.write_bytes(b'package')
        result = self.run_script(script, 'app', package)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('available memory', result.stderr)
        self.assertFalse(self.log.exists())

    def test_sd_scan_rejects_multiple_packages_and_legacy_loose_images(self):
        script = self.copy_script('meiou-sd-upgrade')
        (self.root/'proc/mounts').write_text('/dev/mmcblk0p1 '+str(self.root/'sd')+' vfat rw 0 0\n')
        for name in ('SAT_ANYKAOS_one', 'SAT_ANYKAOS_two'):
            (self.root/'sd'/name).write_bytes(b'package')
        self.assertNotEqual(self.run_script(script).returncode, 0)
        (self.root/'sd/firmware/u-boot.bin').write_bytes(b'legacy')
        self.assertNotEqual(self.run_script(script, self.root/'sd/firmware').returncode, 0)
        self.assertFalse(self.log.exists())

    def test_sd_scan_recognizes_minute_app_and_preserves_single_package_rule(self):
        script = self.copy_script('meiou-sd-upgrade')
        sd = self.root/'sd'
        (self.root/'proc/mounts').write_text('/dev/mmcblk0p1 '+str(sd)+' vfat rw 0 0\n')
        launch = self.root/'bin/launch'
        launch.write_text('#!/bin/sh\nprintf "%s\\n" "$@" > "$LOG"\n')
        launch.chmod(0o755)
        for directory in (sd, sd/'firmware'):
            with self.subTest(directory=directory):
                old = directory/'SAT_ANYKAOS_20261209092502'
                new = directory/'SAT_3760E_202612090925'
                for other in ('SAT_3760E_202612090925.bak', 'SAT_3760E_20261209092502', 'SAT_3760E_2026XX090925'):
                    (directory/other).write_bytes(b'other')
                new.write_bytes(b'app')
                self.assertEqual(self.run_script(script, directory).returncode, 0)
                self.assertTrue(self.log.exists(), 'new APP package was ignored')
                self.assertEqual(self.log.read_text().splitlines(), ['sd', str(new)])
                self.log.unlink()
                old.write_bytes(b'previous')
                self.assertNotEqual(self.run_script(script, directory).returncode, 0)
                self.assertFalse(self.log.exists())
                new.unlink()
                self.assertEqual(self.run_script(script, directory).returncode, 0)
                self.assertEqual(self.log.read_text().splitlines(), ['sd', str(old)])
                self.log.unlink()
                old.unlink()

    def prepare_handoff(self):
        script = self.copy_script('meiou-upgrade-launch')
        runtime = self.root/'tmp/meiou-upgrade.runtime'
        runtime.mkdir()
        (self.root/'tmp/meiou-upgrade.lock').mkdir()
        (runtime/'launch').write_text(script.read_text())
        (runtime/'busybox').write_text(self.bb.read_text())
        (runtime/'busybox').chmod(0o755)
        (runtime/'engine').write_text(self.engine.read_text())
        (runtime/'engine').chmod(0o755)
        package = self.root/'tmp/meiou-ota.pkg'; package.write_bytes(b'package')
        (self.root/'proc/mounts').write_text('')
        return runtime, package

    def add_task(self, pid, tid=None, state='S', flags=0):
        tid = pid if tid is None else tid
        task = self.root/f'proc/{pid}/task/{tid}'
        task.mkdir(parents=True, exist_ok=True)
        # A comm field may contain spaces and closing parentheses.
        (task/'stat').write_text(f'{tid} (worker ) name) {state} 1 1 1 0 0 {flags} 0 0 0\n')
        return task

    def quiesce_with_simulated_devices(self):
        runtime, package = self.prepare_handoff()
        (runtime/'engine').write_text('#!/bin/sh\ncase "$1" in --check) echo '+
            '1'*64+';; --watchdog-off) echo WATCHDOG_OFF >>"$LOG";; '
            '--apply) echo APPLY_FAILED >>"$LOG"; '
            'printf "HELPERS:hotplug=%s;modprobe=%s\\n" '
            '"$(cat '+str(self.root/'proc/sys/kernel/hotplug')+' 2>/dev/null)" '
            '"$(cat '+str(self.root/'proc/sys/kernel/modprobe')+' 2>/dev/null)" '
            '>>"$LOG"; exit 7;; *) exit 99;; esac\n')
        (runtime/'busybox').write_text('#!/bin/sh\ncase "$1" in\n'
            'kill|umount|reboot) echo "SIMULATED $*" >>"$LOG"; exit 0;;\n'
            'sleep) exec sleep 0.02;;\nesac\nexec "$@"\n')
        error_log = self.root/'handoff-error'
        with error_log.open('w') as error:
            process = subprocess.Popen(['sh', str(runtime/'launch'), '--execute', 'app', str(package), '1'*64],
                                       env={**os.environ, 'LOG':str(self.log)}, start_new_session=True,
                                       stdout=subprocess.DEVNULL, stderr=error)
        try:
            deadline = time.monotonic()+3
            while time.monotonic() < deadline and process.poll() is None:
                if 'UPGRADE FAILED' in error_log.read_text():
                    break
                time.sleep(0.02)
            self.assertIsNone(process.poll(), 'failure must retain the maintenance runtime')
            errors = error_log.read_text()
            self.assertIn('UPGRADE FAILED', errors)
            return self.log.read_text() if self.log.exists() else '', errors
        finally:
            if process.poll() is None:
                os.killpg(process.pid, signal.SIGKILL)
            process.wait(timeout=3)

    def test_live_worker_after_main_thread_exit_must_stop_before_apply(self):
        self.add_task(22, state='Z')
        self.add_task(22, 23, state='S')
        events, errors = self.quiesce_with_simulated_devices()
        self.assertIn('kill -TERM 22', events)
        self.assertIn('kill -KILL 22', events)
        self.assertNotIn('APPLY_FAILED', events)
        self.assertIn('did not stop', errors)

    def test_zombie_without_live_threads_does_not_block_apply(self):
        self.add_task(22, state='Z')
        events, unused = self.quiesce_with_simulated_devices()
        self.assertNotIn('TERM 22', events)
        self.assertNotIn('KILL 22', events)
        self.assertIn('APPLY_FAILED', events)

    def test_existing_task_with_unknown_state_blocks_apply(self):
        task = self.add_task(22)
        (task/'stat').write_text('unreadable task identity\n')
        events, errors = self.quiesce_with_simulated_devices()
        self.assertNotIn('APPLY_FAILED', events)
        self.assertIn('cannot inspect', errors)

    def test_kernel_helpers_are_disabled_before_any_flash_operation(self):
        events, unused = self.quiesce_with_simulated_devices()
        self.assertIn('APPLY_FAILED', events)
        self.assertIn('HELPERS:hotplug=;modprobe=\n', events)

    def test_unavailable_kernel_helper_control_prevents_flash(self):
        control = self.root/'proc/sys/kernel/modprobe'
        control.unlink()
        control.mkdir()
        events, errors = self.quiesce_with_simulated_devices()
        self.assertNotIn('APPLY_FAILED', events)
        self.assertNotIn('WATCHDOG_OFF', events)
        self.assertIn('kernel modprobe', errors)

    def test_changed_package_at_handoff_releases_owned_lock(self):
        runtime, package = self.prepare_handoff()
        result = self.run_script(runtime/'launch', '--execute', 'app', package, '1'*64)
        self.assertNotEqual(result.returncode, 0)
        self.assertNotIn('FORBIDDEN', self.log.read_text())
        self.assertFalse(runtime.exists())
        self.assertFalse((self.root/'tmp/meiou-upgrade.lock').exists())

    def test_failed_apply_keeps_runtime_without_success_or_reboot(self):
        runtime, package = self.prepare_handoff()
        # procfs exposes an exe symlink inode even for a kernel thread, but
        # readlink fails because that task has no userspace executable.
        (self.root/'proc/2').mkdir()
        (self.root/'proc/2/exe').symlink_to('/kernel-thread-with-no-executable')
        self.add_task(2, flags=0x00200000)
        (runtime/'engine').write_text('#!/bin/sh\ncase "$1" in --check) echo '+
            '1'*64+';; --watchdog-off) echo WATCHDOG_OFF >>"$LOG";; '
            '--apply) echo APPLY_FAILED >>"$LOG"; exit 7;; *) exit 99;; esac\n')
        (runtime/'busybox').write_text('#!/bin/sh\ncase "$1" in\n'
            'readlink) case "$2" in */proc/2/exe) exit 1;; esac;;\n'
            'kill|umount|reboot) echo "SIMULATED $*" >>"$LOG"; exit 0;;\n'
            'sleep) exec sleep 0.02;;\nesac\nexec "$@"\n')
        process = subprocess.Popen(['sh', str(runtime/'launch'), '--execute', 'app', str(package), '1'*64],
                                   env={**os.environ, 'LOG':str(self.log)}, start_new_session=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            deadline = time.monotonic()+3
            while time.monotonic() < deadline:
                if self.log.exists() and 'APPLY_FAILED' in self.log.read_text():
                    break
                time.sleep(0.02)
            time.sleep(0.05)
            self.assertIsNone(process.poll(), 'failure must retain maintenance runtime')
            events = self.log.read_text()
            self.assertIn('APPLY_FAILED', events)
            self.assertLess(events.index('WATCHDOG_OFF'), events.index('APPLY_FAILED'))
            self.assertNotIn('TERM 2', events)
            self.assertNotIn('KILL 2', events)
            self.assertNotIn('reboot', events)
            self.assertFalse((self.root/'data/last-app-upgrade.sha256').exists())
            self.assertTrue(runtime.exists())
            self.assertTrue((self.root/'tmp/meiou-upgrade.lock').exists())
        finally:
            os.killpg(process.pid, signal.SIGKILL)
            process.communicate(timeout=3)

    def test_successful_sd_update_invalidates_prior_app_only_identity(self):
        runtime, unused = self.prepare_handoff()
        package = self.root/'sd/SAT_ANYKAOS_system'; package.write_bytes(b'system')
        (self.root/'proc/mounts').write_text('/dev/mmcblk0p1 '+str(self.root/'sd')+' vfat rw 0 0\n')
        (self.root/'data/last-app-upgrade.sha256').write_text('2'*64+'\n')
        (runtime/'engine').write_text('#!/bin/sh\nif [ "$1" = --check ]; then echo '+'1'*64+'; fi\nexit 0\n')
        (runtime/'busybox').write_text('#!/bin/sh\ncase "$1" in\n'
            'kill|umount|reboot) echo "SIMULATED $*" >>"$LOG"; exit 0;;\n'
            'sleep) exec sleep 0.02;;\nesac\nexec "$@"\n')
        process = subprocess.Popen(['sh', str(runtime/'launch'), '--execute', 'sd', str(package), '1'*64],
                                   env={**os.environ, 'LOG':str(self.log)}, start_new_session=True,
                                   stdout=subprocess.PIPE, stderr=subprocess.PIPE, text=True)
        try:
            deadline = time.monotonic()+3
            while time.monotonic() < deadline:
                if (self.root/'data/last-sd-upgrade.sha256').exists(): break
                time.sleep(0.02)
            self.assertEqual((self.root/'data/last-sd-upgrade.sha256').read_text(), '1'*64+'\n')
            self.assertFalse((self.root/'data/last-app-upgrade.sha256').exists())
        finally:
            os.killpg(process.pid, signal.SIGKILL)
            process.communicate(timeout=3)


if __name__ == '__main__':
    unittest.main(verbosity=2)
