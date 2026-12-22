#!/usr/bin/env python3
"""Run the real monitor and IP-camera preview decisions with stub SDK boundaries."""
from pathlib import Path
import re
import subprocess
import tempfile

APP = Path(__file__).resolve().parents[1]
SRC = APP / "src"


def main():
    with tempfile.TemporaryDirectory(prefix="meiou-preview-") as directory:
        d = Path(directory)
        includes = ["include/anyka", "include/api", "include/tuya", "api/audio", "api/common",
                    "api/video", "api/network", "api/wlan", "api/queue", "lvgl"]
        cc = ["cc", "-std=gnu11", "-DDHCP_IPCAMERA", "-D_GNU_SOURCE", "-DLV_LVGL_H_INCLUDE_SIMPLE",
              "-ffunction-sections", "-fdata-sections", "-Wl,--gc-sections", "-pthread"]
        subprocess.run(cc + ["-I" + str(SRC / inc) for inc in includes] +
                       [str(APP / "tests/test_monitor_preview.c"), "-o", str(d / "monitor")], check=True)
        for case in ("open-ok", "switch-ok", "open-failure", "switch-failure", "tuya"):
            subprocess.run([str(d / "monitor"), case], check=True, timeout=5, cwd=d)
        source = (SRC / "layout/layout_setting_ipc.c").read_text()
        fn = re.search(r"^static (?:bool|void) onvif_video_mode_open\([^\n]+\n\{.*?^\}", source, re.M | re.S)
        assert fn
        fixture = """
#include <assert.h>
#include <stdbool.h>
#include <stddef.h>
#define Debug(...) ((void)0)
#define DECODE_WIDTH 1920
#define DECODE_HIGHT 1080
static bool decoder, decoder_failure, transport_failure, visible;
static int rtsp_calls;
void fb_video_mode_enable(bool v) { visible = v; }
bool video_decode_queue_reset(void) { return decoder; }
bool get_video_decode_state(void) { return decoder; }
bool video_decode_open(char t,int w,int h) { return decoder = !decoder_failure; }
bool video_decode_close(void) { decoder = false; return true; }
bool rtsp_stream_open(char *url) { ++rtsp_calls; return !transport_failure; }
"""
        (d / "ipc.c").write_text(fixture + fn.group() + """
int main(void) {
    decoder_failure = true;
    onvif_video_mode_open("rtsp://camera", true);
    assert(!visible && !rtsp_calls);
    decoder_failure = false; transport_failure = true;
    onvif_video_mode_open("rtsp://camera", true);
    assert(!visible && !decoder && rtsp_calls == 1);
    transport_failure = false;
    onvif_video_mode_open("rtsp://camera", true);
    assert(visible && decoder && rtsp_calls == 2);
    return 0;
}
""")
        subprocess.run(cc + [str(d / "ipc.c"), "-o", str(d / "ipc")], check=True)
        subprocess.run([str(d / "ipc")], cwd=d, check=True, timeout=5)
        rtsp = (SRC / "api/network/testRTSPClient.cpp").read_text()
        fn = re.search(r'^extern "C" bool rtsp_stream_open\(char \*url\).*?^\}', rtsp, re.M | re.S)
        assert fn
        (d / "rtsp.cpp").write_text("""
#include <cassert>
#include <cstdio>
#include <cstring>
#include <unistd.h>
enum { MONITOR_ENTER_TUYA = 2, ANYKA_THREAD_NORMAL_STACK_SIZE = 65536 };
static char rtsp_stream_run_flag = 1, rtsp_url_addres[128];
static bool rtsp_stream_thread_flag;
static unsigned long rtsp_stream_thread_id;
static int fail_create = 1, detaches;
int monitor_enter_way_get() { return 0; }
void *live555MediaClient_main(void*) { return NULL; }
int ak_thread_create(unsigned long *id, void*(*)(void*), void*, int, int) {
    if (fail_create) return -1;
    *id = 7; return 0;
}
int ak_thread_detach(unsigned long id) { assert(id == 7); ++detaches; return 0; }
""" + fn.group() + """
int main() {
    char url[] = "rtsp://camera/live";
    assert(!rtsp_stream_open(url) && rtsp_stream_run_flag && !detaches);
    fail_create = 0;
    assert(rtsp_stream_open(url) && !rtsp_stream_run_flag && detaches == 1);
}
""")
        subprocess.run(["c++", "-std=c++11", str(d / "rtsp.cpp"), "-o", str(d / "rtsp")], check=True)
        subprocess.run([str(d / "rtsp")], cwd=d, check=True, timeout=5)
    print("PASS monitor, IPC preview and RTSP startup/retry")


if __name__ == "__main__":
    main()
