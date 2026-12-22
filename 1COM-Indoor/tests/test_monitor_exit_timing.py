#!/usr/bin/env python3
"""Exercise the manual exit diagnostics through the production ADC, send and UI paths."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

from test_monitor_exit_ui import function, navigation_fixture

ROOT = Path(__file__).resolve().parents[1]
SRC = ROOT / "src"

CLOCK = r'''
#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
#include <sys/socket.h>
#include <time.h>
#include <unistd.h>
static _Thread_local int64_t wall_us = 1000000, cpu_us = 20000;
static void advance(int wall, int cpu) { wall_us += wall; cpu_us += cpu; }
static int fake_clock(clockid_t id, struct timespec *out) {
    int64_t us = id == CLOCK_MONOTONIC ? wall_us : cpu_us;
    *out = (struct timespec){us / 1000000, us % 1000000 * 1000};
    errno = ERANGE;
    return 0;
}
#define clock_gettime fake_clock
#include "perf_trace.h"
enum { MONITOR_ENTER_MANUAL = 1, MONITOR_ENTER_TUYA = 3 };
'''

GPIO = r'''
#include <stdlib.h>
#define SARADC_DETECT 1
#define MECHANICAL_KEY_PIN 55
typedef int GPIO_LEVEL;
enum {GPIO_LEVEL_LOW, GPIO_LEVEL_HIGH};
static int adc_reads, adc_closes, adc_keys, fail_adc, adc_cost;
static FILE *status_file(const char *path, const char *mode) {
    assert(!strcmp(path, "/proc/device-tree/soc/saradc@08000000/status"));
    return fmemopen("okay", 4, mode);
}
static int has_adc(const char *path, int mode) {
    assert(strstr(path, "/in_voltage0_raw") && mode == F_OK); return 0;
}
static int adc_open(const char *path, int flags) {
    assert(!strcmp(path, "/sys/bus/iio/devices/iio:device0/in_voltage0_raw"));
    assert(flags==(O_RDONLY | O_CLOEXEC));
    advance(adc_cost, 10);
    return fail_adc ? -1 : 42;
}
static ssize_t adc_read(int fd, void *s, size_t n) {
    assert(fd==42 && n>=4);
    memcpy(s, "123\n", 4);
    ++adc_reads; advance(11000, 11);
    return 4;
}
static int adc_close(int fd) { assert(fd==42); ++adc_closes; advance(9000, 9); return 0; }
void adc_key_event_push(unsigned long a, unsigned long b) { assert(a == 2 && !b); ++adc_keys; }
bool mechanical_key_detect_push(void) { assert(!"unexpected GPIO press"); return false; }
static unsigned diff_clock_time_ms(struct timespec *t, unsigned n) { return n + 1; }
static void gpio_read(int pin, GPIO_LEVEL *v) { assert(pin == 55); *v = GPIO_LEVEL_HIGH; }
#define fopen status_file
#define access has_adc
#define open adc_open
#define read adc_read
#define close adc_close
'''
NETWORK = r'''
enum { NET_COMMON_CMD_OUTDOOR_HANG=13, NET_COMMON_CMD_OUTDOOR_TALK=12,
       NET_COMMON_CMD_START=0xaa, NET_COMMON_CMD_END=0x55, NET_COMMON_CMD_NONE=0,
       DEVICE_ALL=0xff, ETH_P_CMD=0xffff };
typedef struct { int device; char cmd, arg1, arg2; } network_cmd_data;
static int network_local_device=1, cmd_send_fd=22, network_device_mutex;
static struct sockaddr nework_local_sockaddr_ll;
static struct {struct {int family_id;} other;} settings = {{5}};
static void *get_settings(void) { advance(70, 7); return &settings; }
#define user_data_get() ((__typeof__(settings) *)get_settings())
static int concurrent, send_error;
static _Thread_local bool background;
static _Thread_local char order[10];
static _Thread_local size_t steps;
static void step(char op) { assert(steps+1 < sizeof(order)); order[steps++]=op; order[steps]=0; }
static void *send_unrelated_hang(void *arg);
static const char *nework_get_package_head(int type) {
    static const char header[60] = {1, 2};
    assert(type==ETH_P_CMD); step('H'); advance(background ? 7000 : 700, 7);
    if (concurrent && !background) {
        pthread_t t;
        assert(!pthread_create(&t, NULL, send_unrelated_hang, NULL));
        assert(!pthread_join(t, NULL));
    }
    return header;
}
static void net_lock(int *m) { assert(m==&network_device_mutex); step('L'); advance(22000, 22); }
static void net_unlock(int *m) { assert(m==&network_device_mutex); step('U'); advance(300, 3); }
static ssize_t net_send(int fd, const void *buf, size_t n, int flags, const struct sockaddr *addr, socklen_t len) {
    const unsigned char *p=buf;
    assert(fd==22 && n==68 && !flags && addr==&nework_local_sockaddr_ll && len==sizeof(*addr));
    assert(p[0]==1 && p[1]==2 && p[59]==0 && p[60]==0xaa && p[61]==1 && p[62]==0xff);
    assert(p[63]==13 && p[64]==1 && p[65]==5 && p[66]==19 && p[67]==0x55);
    step('S'); advance(33000, 33); errno=ENETDOWN;
    return send_error && !background ? -1 : 68;
}
static void net_error(const char *msg) {
    assert(!strcmp(msg, "sendto fail ") && errno==ENETDOWN); step('E'); advance(500, 5);
}
static void ak_sleep_ms(int ms) { assert(ms==1); step('Z'); advance(44000, 44); }
#define sendto net_send
#define perror net_error
#undef ak_thread_mutex_lock
#undef ak_thread_mutex_unlock
#define ak_thread_mutex_lock net_lock
#define ak_thread_mutex_unlock net_unlock
'''
UI = r'''
static void *send_unrelated_hang(void *arg) {
    background=true;
    send_monitor_hang_cmd();
    assert(!strcmp(order, "HLSUZ"));
    return NULL;
}
static void monitor_prepare_local_hangup(void) {}
static void outdoor_order_set(int cmd) {
    assert(cmd==NET_COMMON_CMD_NONE && !strcmp(order, send_error ? "HLSEUZ" : "HLSUZ"));
}
static bool flipped;
#if PERF_TRACE_VERBOSE
int ak_thread_create(ak_pthread_t *id, thread_func fn, void *arg, int size, int priority) {
    return pthread_create(id, NULL, fn, arg);
}
int ak_thread_detach(ak_pthread_t id) { return pthread_detach(id); }
static void wait_report(void) {
    while (atomic_load(&slot_busy)) usleep(1000);
}
void monitor_shutdown_snapshot(void) {}
void monitor_shutdown_report(long long callback_us) {}
void monitor_widgets_frame_arm(void) { assert(false); }
bool monitor_widgets_frame_get(long long *flush, long long *submit, bool cancel) { return false; }
static bool frozen_touch;
void monitor_touch_trace_reset(void) { frozen_touch = false; }
void monitor_touch_trace_freeze(const void *obj) {
    assert(obj && monitor_exit_trace_recording()); frozen_touch = true;
}
long long monitor_touch_snapshot(void) { assert(frozen_touch); return wall_us; }
long long monitor_frame_snapshot(void) { return flipped ? wall_us : -1; }
void monitor_touch_trace_report(perf_trace_stamp callback) {
    printf("R9_TOUCH_REPORT %lld\n", perf_trace_us(0, callback.wall_ns));
}
void monitor_frame_trace_report(perf_trace_stamp callback) {
    assert((report.first_us < 0) == !strcmp(report.status, "interrupted"));
    printf("R9_FRAME_REPORT %lld\n", perf_trace_us(0, callback.wall_ns));
}
#else
static void wait_report(void) {}
#endif
static enum { STANDBY_STATUS_INACTIVE, STANDBY_STATUS_WAITING_FOR_FLIP, STANDBY_STATUS_READY } standby_status;
static unsigned long standby_info_arg1,standby_info_arg2;
static bool disp_layout_first_flip_done(void) { return flipped; }
static void standby_info_status_callback(unsigned long a, unsigned long b) {}
'''

MAIN = r'''
int main(void) {
    int button=0;
#if PERF_TRACE_VERBOSE
    monitor_exit_report_init();
    assert(atomic_load(&worker_ready));
#endif
    way=MONITOR_ENTER_MANUAL; channel=1;
    assert(goto_layout(pLAYOUT(monitor)));
    for (int i=0; i<10; ++i) {
        adc_cost=1000+i; fail_adc=(i==8);
        mechanical_key_detect();
    }
    assert(adc_keys==1 && adc_reads==9 && adc_closes==9);
    concurrent=send_error=1;
    monitor_hand_btn_up(&button);
    assert(cur_layout==pLAYOUT(standby));
    standby_status_refresh_after_flip();
    puts("FIRST_SUBMISSION");
    flipped=true;
    standby_status_refresh_after_flip();
    standby_status_refresh_after_flip();
    wait_report();
    puts("END_FIRST");
    for (int i=0; i<5; ++i) {
        busy=false; flipped=false; way=i==3 ? MONITOR_ENTER_TUYA : MONITOR_ENTER_MANUAL;
        channel=1; steps=0; send_error=0;
        goto_layout(pLAYOUT(monitor));
        monitor_hand_btn_up(i==2 ? NULL : &button);
        if (i==0) { goto_layout(pLAYOUT(home)); goto_layout(pLAYOUT(standby)); }
        if (i==1) goto_layout(pLAYOUT(standby)); /* Same target, new submission. */
        if (i==3) { assert(cur_layout==pLAYOUT(monitor)); goto_layout(pLAYOUT(standby)); }
        flipped=true;
        if (i==4) puts("SECOND_SUBMISSION");
        standby_status=STANDBY_STATUS_WAITING_FOR_FLIP;
        standby_status_refresh_after_flip();
        standby_status_refresh_after_flip();
        wait_report();
    }
    puts("PASS packet, error, sleep, GPIO and UI paths");
}
'''

def fixture():
    nav = navigation_fixture().split("static void reset(void)")[0]
    nav = nav.replace("static void standby_status_refresh_after_flip(void){}",
                      "void standby_status_refresh_after_flip(void);")
    common = (SRC / "api/network/network_common.c").read_text()
    net = common[common.index("static void network_cmd_code_get("):common.index("extern int upgrade_pack_len_get(void);")]
    layout = (SRC / "layout/layout_define.c").read_text()
    commands = layout[layout.index("void send_monitor_talk_cmd("):layout.index("void lv_obj_del_reload(")]
    adc = function((SRC / "api/gpio/leo_gpio.c").read_text(), r"void mechanical_key_detect\(")
    monitor = function((SRC / "layout/layout_monitor.c").read_text(), r"static void monitor_hand_btn_up\(")
    standby = function((SRC / "layout/layout_standby.c").read_text(), r"void standby_status_refresh_after_flip\(")
    trace = SRC / "api/common/monitor_exit_trace.c"
    # Use the same report worker and snapshot boundary as the device.
    observe = f'#include "{trace}"\n' if trace.is_file() else ""
    locks = "#define ak_thread_mutex_lock ui_lock\n#define ak_thread_mutex_unlock ui_unlock"
    return "\n".join((CLOCK, observe, locks, nav, GPIO, adc,
                      "#undef fopen\n#undef access\n#undef open\n#undef read\n#undef close",
                      NETWORK, net, commands, UI, monitor, standby, MAIN))


def check(output, enabled):
    assert "PASS packet, error, sleep, GPIO and UI paths" in output
    before, rest = output.split("FIRST_SUBMISSION\n")
    batch, rest = rest.split("END_FIRST\n")
    superseded, second = rest.split("SECOND_SUBMISSION\n")
    assert "[PERF_R8]" not in before, output
    if not enabled:
        assert "[PERF_R8]" not in output
        return
    # Leaving standby before its first flip queues an interrupted report.
    assert superseded.count("status=interrupted") == superseded.count("[PERF_R8] hang ") == 2
    lines = [line for line in batch.splitlines() if line.startswith("[PERF_R8]")]
    assert len(lines) == 9, f"expected one hang and eight recent ADC reads after submission, got {lines}"
    assert lines[0].startswith("[PERF_R8] hang ") and "adc_count=8" in lines[0]
    assert "command=70/7 packet=700/7 lock_wait=22000/22 sendto=33000/33 error_unlock=800/8 sleep=44000/44 return=0/0" in lines[0], lines[0]
    callback = re.search(r"callback_us=(\d+)", lines[0])[1]
    touch_callbacks = re.findall(r"monitor exit callback source=touch mono_us=(\d+)", before)
    assert touch_callbacks == [callback]
    for marker in ("R9_TOUCH_REPORT", "R9_FRAME_REPORT"):
        assert marker not in before and superseded.count(marker) == 2
        assert re.findall(marker + r" (\d+)", batch) == [callback]
        assert second.count(marker) == 1
    last_end = 0
    for i, line in enumerate(lines[1:], 2):
        assert line.startswith(f"[PERF_R8] adc callback_us={callback} "), line
        start, end = map(int, re.search(r"start_us=(\d+) end_us=(\d+)", line).groups())
        assert last_end <= start < end <= int(callback)
        last_end = end
        assert f"popen={1000+i}/10" in line
        expected = "read_parse=-1/-1 pclose=-1/-1" if i==8 else "read_parse=11000/11 pclose=9000/9"
        assert expected in line and end-start == 1000+i+(0 if i==8 else 20000), line
    assert second.count("[PERF_R8]") == 1 and "adc_count=0" in second and "error_unlock=300/3" in second


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="meiou-exit-timing-") as name:
        work = Path(name)
        source = work / "run.c"
        source.write_text(fixture())
        for flag in (0, 1):
            exe = work / f"timing-{flag}"
            subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=gnu11", "-D_GNU_SOURCE", "-O1", "-g",
                            "-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-no-pie",
                            "-pthread", f"-DPERF_TRACE_VERBOSE={flag}", "-I"+str(SRC/"include/api"),
                            "-I"+str(SRC/"include/anyka"), str(source), "-o", str(exe)], check=True)
            output = subprocess.check_output([str(exe)], text=True, timeout=10,
                                             env={**os.environ, "ASAN_OPTIONS":"detect_leaks=0"})
            check(output, flag)
            print(f"PASS manual exit timing trace={flag}, ADC/packet/standby replay")
