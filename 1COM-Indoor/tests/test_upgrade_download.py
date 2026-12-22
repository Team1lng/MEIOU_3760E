#!/usr/bin/env python3
from pathlib import Path
import subprocess
import tempfile
import unittest

APP = Path(__file__).resolve().parents[1]


class UpgradeDownload(unittest.TestCase):
    def test_helper_status_with_default_and_ignored_sigchld(self):
        source = APP/'src/api/upgrade/upgrade_process.c'
        self.assertTrue(source.exists(), 'SIGCHLD-independent helper runner missing')
        with tempfile.TemporaryDirectory(prefix='meiou-process-test-') as directory:
            root = Path(directory)
            status_helper = root/'status-helper'
            subprocess.run(['make', '-s', '-C', str(APP.parent/'AK37E_SDK_V1.05/upgrade/meiou'),
                            'host-test', 'OUTPUT='+str(status_helper)], check=True)
            (root/'test.c').write_text(r'''
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <signal.h>
#include "upgrade_process.h"
int main(void) {
    char *args[] = {"helper", "app", "unused", 0};
    for (int ignored=0; ignored<2; ignored++) {
        signal(SIGCHLD, ignored ? SIG_IGN : SIG_DFL);
        assert(meiou_upgrade_run("/bin/true", args) == 0);
        assert(meiou_upgrade_run("/bin/false", args) != 0);
        assert(meiou_upgrade_run("/no-such-upgrade-helper", args) != 0);
    }
    return 0;
}
''')
            subprocess.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror',
                            '-I'+str(source.parent), '-DMEIOU_UPGRADE_STATUS_HELPER=\"'+str(status_helper)+'\"', str(source), str(root/'test.c'),
                            '-o', str(root/'test')], check=True)
            result = subprocess.run([str(root/'test')], capture_output=True, text=True, timeout=10)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)

    def test_real_download_lifecycle_and_failures(self):
        source = APP / 'src/api/upgrade/upgrade_download.c'
        self.assertTrue(source.is_file(), 'bounded OTA download implementation missing')
        with tempfile.TemporaryDirectory(prefix='meiou-download-test-') as directory:
            binary = Path(directory) / 'test'
            subprocess.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror',
                            '-I' + str(source.parent), str(source),
                            str(APP / 'tests/test_upgrade_download.c'), '-Wl,--wrap=statvfs',
                            '-Wl,--wrap=fopen', '-o', str(binary)], check=True)
            result = subprocess.run([str(binary), directory], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout + result.stderr)

    def test_real_tuya_callbacks_never_launch_failed_downloads(self):
        source = (APP / 'src/api/wlan/tuya_sdk.c').read_text()
        callbacks = source[source.index('/* OTA:'):source.index('\nstatic bool tuya_sdk_start(void)')]
        with tempfile.TemporaryDirectory(prefix='meiou-callback-test-') as directory:
            root = Path(directory)
            callbacks = callbacks.replace('"/tmp/meiou-upgrade.lock"', '"'+str(root/'lock')+'"')
            harness = r'''
#define _POSIX_C_SOURCE 200809L
#include <assert.h>
#include <stdbool.h>
#include <errno.h>
#include <stdint.h>
#include <stdio.h>
#include <pthread.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <sys/statvfs.h>
#include <sys/stat.h>
#include <unistd.h>
#include "upgrade_download.h"
#undef MEIOU_OTA_PATH
#define MEIOU_OTA_PATH "PACKAGE_PATH"
int __real_statvfs(const char *, struct statvfs *);
int __wrap_statvfs(const char *path, struct statvfs *space) {
    int result = __real_statvfs(path, space);
    if (!result) {
        space->f_frsize = 1;
        space->f_bavail = MEIOU_OTA_RESERVE_BYTES + (access(MEIOU_OTA_PATH, F_OK) == 0 ? 0 : 8);
    }
    return result;
}
#define IN
#define OUT
#define CONST const
#define VOID void
#define OPRT_OK 0
#define OPRT_INVALID_PARM -2
#define OPRT_WRITE_FILE_FAILED -3
typedef int OPERATE_RET;
typedef int INT_T;
typedef unsigned int UINT_T;
typedef unsigned char BYTE_T;
typedef void *PVOID_T;
typedef struct { unsigned int file_size; } FW_UG_S;
static int sdk_calls, sdk_result, forks, status_result, watchdog_closes;
static void *context;
static void (*notify)(const FW_UG_S *, const int, void *);
static int (*write_chunk)(const FW_UG_S *, unsigned, unsigned, const BYTE_T *, unsigned, unsigned *, void *);
static int tuya_ipc_upgrade_sdk(const FW_UG_S *fw,
    int (*write_cb)(const FW_UG_S *, unsigned, unsigned, const BYTE_T *, unsigned, unsigned *, void *),
    void (*notify_cb)(const FW_UG_S *, const int, void *), void *ctx)
{
    (void)fw; sdk_calls++; context=ctx; notify=notify_cb; write_chunk=write_cb; return sdk_result;
}
static void tuya_ipc_upgrade_progress_report(unsigned value) { assert(value <= 90); }
int ak_drv_wdt_close(void) { watchdog_closes++; return 0; }
int ak_drv_wdt_open(unsigned timeout) { assert(timeout == 10); return 0; }
int meiou_upgrade_run(const char *program, char *const arguments[])
{ (void)program; (void)arguments; forks++; return status_result ? -1 : 0; }
CALLBACKS
int main(void)
{
    FW_UG_S fw={8}; unsigned remain=99; BYTE_T data[8]={0};
    tuya_upgrade_info_func(&fw);
    assert(sdk_calls == 1);
    tuya_upgrade_info_func(&fw);
    assert(sdk_calls == 1);
    assert(write_chunk(&fw, 8, 1, data, 8, &remain, context) != 0);
    notify(&fw, 0, context);
    assert(forks == 0 && watchdog_closes == 0);
    tuya_upgrade_info_func(&fw);
    assert(write_chunk(&fw, 8, 0, data, 8, &remain, context) == 0 && remain == 0);
    notify(&fw, -1, context);
    assert(forks == 0 && watchdog_closes == 0);
    tuya_upgrade_info_func(&fw);
    assert(write_chunk(&fw, 8, 0, data, 8, &remain, context) == 0);
    status_result=1; notify(&fw, 0, context);
    assert(forks == 1 && watchdog_closes == 0);
    assert(access(MEIOU_OTA_PATH, F_OK) != 0); /* rejected final must not starve retry */
    tuya_upgrade_info_func(&fw);
    assert(write_chunk(&fw, 8, 0, data, 8, &remain, context) == 0);
    status_result=0; notify(&fw, 0, context);
    assert(forks == 3 && watchdog_closes == 1);
    tuya_upgrade_info_func(&fw);
    assert(write_chunk(&fw, 8, 0, data, 8, &remain, context) == 0);
    assert(mkdir("LOCK_PATH", 0700) == 0);
    status_result=1; notify(&fw, 0, context);
    assert(ota_busy && ota_cleanup_pending && ota_download == NULL);
    assert(rmdir("LOCK_PATH") == 0);
    status_result=0; tuya_upgrade_info_func(&fw);
    assert(ota_download != NULL && !ota_cleanup_pending);
    notify(&fw, -1, context);
    assert(!ota_busy);
    sdk_result=-1; tuya_upgrade_info_func(&fw);
    assert(!ota_busy && ota_download == NULL);
    sdk_result=0; tuya_upgrade_info_func(&fw);
    assert(ota_busy); notify(&fw, -1, context);
    assert(!ota_busy && ota_download == NULL);
    return 0;
}
'''.replace('PACKAGE_PATH', str(root/'ota.pkg')).replace('LOCK_PATH', str(root/'lock')).replace('CALLBACKS', callbacks)
            (root/'callbacks.c').write_text(harness)
            subprocess.run(['cc', '-std=c99', '-Wall', '-Wextra', '-Werror', '-pthread',
                            '-I'+str(APP/'src/api/upgrade'), str(APP/'src/api/upgrade/upgrade_download.c'),
                            str(root/'callbacks.c'), '-Wl,--wrap=statvfs', '-o', str(root/'test')], check=True)
            result = subprocess.run([str(root/'test')], capture_output=True, text=True)
            self.assertEqual(result.returncode, 0, result.stdout+result.stderr)


if __name__ == '__main__':
    unittest.main(verbosity=2)
