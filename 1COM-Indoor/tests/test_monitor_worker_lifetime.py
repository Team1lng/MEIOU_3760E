#!/usr/bin/env python3
"""Run real network/RTSP startup and stop paths before worker scheduling."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(text, prefix):
    found = re.search(r"^" + prefix + r"[^\n]*\n\{.*?^\}", text, re.M | re.S)
    assert found, prefix
    return found.group()


def network_fixture():
    video = (ROOT / "src/api/network/network_video_package.c").read_text()
    audio = (ROOT / "src/api/network/network_audio_package.c").read_text()
    fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
typedef unsigned long ak_pthread_t;
enum {ANYKA_THREAD_NORMAL_STACK_SIZE=65536};
static atomic_bool networK_video_send_task_run,network_video_send_thread_run;
static atomic_bool networK_audio_send_task_run,network_audio_send_thread_run;
static atomic_bool networK_audio_receive_task_run,network_audio_receive_thread_run;
static atomic_bool networK_video_receive_task_run,network_video_receive_thread_run,receive_frame_push;
static int network_video_send_eth_id,network_audio_send_eth_id,network_audio_receive_eth_id,network_video_receive_eth_id;
static int creates,fail_create,resets;
static void *network_video_send_package_task(void *p){return p;}
static void *network_audio_send_package_task(void *p){return p;}
static void *network_audio_receive_package_task(void *p){return p;}
static void network_video_send_package_queue_init(void){}
static void network_audio_send_package_queue_init(void){}
static bool network_video_send_wait_thread_quit(void){return !network_video_send_thread_run;}
static bool network_audio_send_wait_thread_quit(void){return !network_audio_send_thread_run;}
static bool network_audio_receive_wait_thread_quit(void){return !network_audio_receive_thread_run;}
static int ak_thread_create(ak_pthread_t *id,void*(*fn)(void*),void *arg,int st,int pri)
{(void)fn;(void)arg;(void)st;(void)pri;++creates;*id=1;return fail_create?-1:0;}
static int ak_thread_detach(ak_pthread_t id){(void)id;return 0;}
static bool video_decode_queue_reset(void){++resets;return true;}
'''
    for source, prefix in ((video, "bool network_video_send_package_open\\("),
                           (audio, "bool network_audio_send_package_open\\("),
                           (audio, "bool network_audio_receive_package_open\\("),
                           (audio, "int network_audio_send_task_eth_id\\("),
                           (audio, "int network_audio_receive_task_eth_id\\("),
                           (video, "bool network_video_receive_package_stop\\("),
                           (video, "bool network_video_receive_package_close\\("),
                           (video, "bool network_video_workers_running\\("),
                           (audio, "bool network_audio_workers_running\\(")):
        fixture += "\n" + function(source, prefix)
    return fixture + r'''
int main(void){
    assert(network_video_send_package_open(12) && network_video_workers_running());
    assert(!network_video_send_package_open(12) && creates==1);
    networK_video_send_task_run=network_video_send_thread_run=false;
    fail_create=1;assert(!network_video_send_package_open(12));assert(!network_video_workers_running());
    fail_create=0;assert(network_audio_send_package_open(14) && network_audio_workers_running());
    assert(!network_audio_send_package_open(14));
    networK_audio_send_task_run=network_audio_send_thread_run=false;
    fail_create=1;assert(!network_audio_send_package_open(14) && !network_audio_workers_running());
    assert(network_audio_send_task_eth_id()==-1);
    fail_create=0;assert(network_audio_receive_package_open(16) && network_audio_workers_running());
    assert(!network_audio_receive_package_open(16));
    networK_audio_receive_task_run=network_audio_receive_thread_run=false;
    fail_create=1;assert(!network_audio_receive_package_open(16) && !network_audio_workers_running());
    assert(network_audio_receive_task_eth_id()==-1);
    networK_video_receive_task_run=receive_frame_push=true;network_video_receive_eth_id=22;
    assert(network_video_receive_package_stop() && !networK_video_receive_task_run &&
        !receive_frame_push && !network_video_receive_eth_id && !resets);
    assert(!network_video_receive_package_stop());
    networK_video_receive_task_run=true;assert(network_video_receive_package_close() && resets==1);
    puts("PASS queued network worker publication, create failure and request-only receiver stop");
}
'''


def rtsp_fixture():
    source = (ROOT / "src/api/network/testRTSPClient.cpp").read_text()
    fixture = r'''
#include <cassert>
#include <cstdio>
#include <cstring>
#include <unistd.h>
enum {MONITOR_ENTER_TUYA=2,ANYKA_THREAD_NORMAL_STACK_SIZE=65536};
static char rtsp_stream_run_flag=1,rtsp_url_addres[128];
static bool rtsp_stream_thread_flag;
static unsigned long rtsp_stream_thread_id;
static int fail_create,creates,joins,fail_join;
static int monitor_enter_way_get(){return 0;}
static void *live555MediaClient_main(void *p){return p;}
static int ak_thread_create(unsigned long *id,void*(*fn)(void*),void *arg,int st,int pri)
{(void)fn;(void)arg;(void)st;(void)pri;++creates;*id=1;return fail_create?-1:0;}
static int ak_thread_detach(unsigned long id){(void)id;return 0;}
static int ak_thread_join(unsigned long id){assert(id==1);if(fail_join)return -1;++joins;rtsp_stream_thread_flag=false;return 0;}
'''
    for name in ("open", "close", "worker_running"):
        fixture += "\n" + function(source, 'extern "C" bool rtsp_stream_' + name + r"\(")
    return fixture + r'''
int main(){
    char url[]="rtsp://camera/live";
    assert(rtsp_stream_open(url) && rtsp_stream_worker_running());
    assert(!rtsp_stream_open(url) && creates==1);
    assert(rtsp_stream_close() && rtsp_stream_run_flag==1);
#ifdef _20240417
    assert(!rtsp_stream_worker_running() && joins==1 && !rtsp_stream_thread_id);
#else
    assert(rtsp_stream_worker_running());
    assert(!rtsp_stream_open(url));
#endif
    __atomic_store_n(&rtsp_stream_thread_flag,false,__ATOMIC_RELEASE);
    fail_create=1;assert(!rtsp_stream_open(url) && !rtsp_stream_worker_running() && rtsp_stream_run_flag==1);
    fail_create=0;assert(rtsp_stream_open(url) && rtsp_stream_worker_running());
#ifdef _20240417
    rtsp_stream_thread_flag=false; /* Completed before close acquired its state. */
    assert(rtsp_stream_close() && joins==2 && !rtsp_stream_thread_id);
    assert(rtsp_stream_open(url));rtsp_stream_thread_flag=false;rtsp_stream_run_flag=1;
    assert(rtsp_stream_open(url) && joins==3);
    fail_join=1;assert(!rtsp_stream_close() && rtsp_stream_worker_running() && rtsp_stream_thread_id==1);
    rtsp_stream_thread_flag=false;assert(!rtsp_stream_open(url) && rtsp_stream_thread_id==1);
    fail_join=0;assert(rtsp_stream_close() && !rtsp_stream_worker_running());
#endif
    puts("PASS queued RTSP lifetime, stop before worker entry and creation retry");
}
'''


def capture_fixture():
    source = (ROOT / "src/api/audio/audio_input.c").read_text()
    code = "\n".join(function(source, name) for name in (
        r"static void audio_input_device_close\(", r"static void \*audio_input_task\(",
        r"bool audio_input_close\("))
    return r'''
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
enum {AUDIO_FUNC_DISABLE=0,MODULE_ID_APP=1,TUYA_G711_A_LAW=1};
static atomic_bool audio_input_task_run,audio_input_thread_fun,audio_input_capture;
static int scenario, held, step;
struct frame {unsigned char *data; int len;};
static char calls[16];
static void event(char c) {assert(audio_input_thread_fun && step<15);calls[step++]=c;calls[step]=0;}
static unsigned long long os_get_ms(void){return 0;}
static int audio_input_device_open(bool *aec){
    event('O');*aec=scenario!=4;
    if(scenario==2)audio_input_task_run=false;
    return scenario==1?-1:0;
}
static int ak_ai_start_capture(int h){assert(!h);event('S');return scenario==3?-1:0;}
bool audio_input_close(void);
static int ak_ai_get_frame(int h,struct frame *f,int block){
    static unsigned short pcm[640];
    assert(!h && !block);event('G');held=1;
    if (scenario==8 && step==3) { f->data=(unsigned char *)pcm;f->len=sizeof(pcm); }
    else assert(audio_input_close());
    return 0;
}
static void ak_ai_release_frame(int h,struct frame *f){assert(!h && held);held=0;event('R');}
static int ak_ai_enable_aec(int h,int on){assert(!h && !held && !on);event('A');return scenario==5?-1:0;}
static int ak_ai_stop_capture(int h){assert(!h && !held);event('T');return scenario==6?-1:0;}
static int ak_ai_close(int h){assert(!h && !held);event('C');return 0;}
static void network_audio_send_package_push(int type,const char *data,int len,bool ring){
    assert(scenario==8 && !type && len==512 && !ring);event('P');
}
static void tuya_g711_encode(int type,unsigned short *p,unsigned int n,unsigned char *dst,unsigned int *size){
    assert(scenario==8 && n<=1024 && n>0);*size=n/2;memset(dst,0,*size);event('E');
}
#define ak_sleep_ms(ms) assert(scenario==8 && (ms)==1)
#define ak_thread_exit() assert(!audio_input_thread_fun)
''' + code + r'''
int main(void){
    const char *expected[]={"","O","OAC","OSAC","OSGRTC","OSGRATC","OSGRATC","OSGRATC","OSGEPERGRATC"};
    for(scenario=0;scenario<9;++scenario){
        step=0;calls[0]=0;
        audio_input_thread_fun=audio_input_capture=true;
        audio_input_task_run=scenario!=0;
        audio_input_task(NULL);
        assert(!strcmp(calls,expected[scenario]));
        assert(!audio_input_thread_fun && !audio_input_task_run && !audio_input_capture);
        assert(!audio_input_close());
    }
    puts("PASS capture cancel, failed startup, release before AEC and stop, SDK errors");
}
'''



def audio_fixture():
    input_source = (ROOT / "src/api/audio/audio_input.c").read_text()
    decode_source = (ROOT / "src/api/audio/audio_decode.c").read_text()
    fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdatomic.h>
#include <stdio.h>
typedef unsigned long ak_pthread_t;
enum {ANYKA_THREAD_NORMAL_STACK_SIZE=65536};
static atomic_bool audio_input_task_run,audio_input_thread_fun,audio_decode_task_run,audio_decode_thread_run;
static atomic_bool audio_input_capture;
static bool audio_decode_ready;
static int fail_create,creates;
static void *audio_input_task(void *p){return p;}
static void *audio_decode_task(void *p){return p;}
static bool audio_input_wait_thread_quit(void){return !audio_input_thread_fun;}
static bool audio_decode_wait_thread_quit(void){return !audio_decode_thread_run;}
static void audio_decode_queue_init(void){}
static void audio_decode_device_open(int vol,bool force){(void)vol;(void)force;}
static int ak_thread_create(ak_pthread_t *id,void*(*fn)(void*),void *arg,int st,int pri)
{(void)fn;(void)arg;(void)st;(void)pri;++creates;*id=1;return fail_create?-1:0;}
static int ak_thread_detach(ak_pthread_t id){(void)id;return 0;}
'''
    for source, name in ((input_source, "audio_input_open"), (input_source, "audio_input_close"),
                         (input_source, "audio_input_is_running"), (decode_source, "audio_decode_open"),
                         (decode_source, "audio_decode_close"), (decode_source, "audio_decode_is_running")):
        fixture += "\n" + function(source, "bool " + name + r"\(")
    return fixture + r'''
int main(void){
    fail_create=1;assert(!audio_input_open() && !audio_input_is_running() && !audio_input_task_run);
    fail_create=0;assert(audio_input_open() && audio_input_is_running());
    assert(audio_input_close() && audio_input_is_running());
    assert(!audio_input_open()); /* A queued old worker still owns the input. */
    audio_input_thread_fun=false;assert(audio_input_open());audio_input_close();audio_input_thread_fun=false;
    fail_create=1;assert(!audio_decode_open(40) && !audio_decode_is_running() && !audio_decode_task_run);
    fail_create=0;assert(audio_decode_open(40) && audio_decode_is_running());
    assert(audio_decode_close() && audio_decode_is_running());
    assert(!audio_decode_open(40));
    audio_decode_thread_run=false;assert(audio_decode_open(40));
    puts("PASS queued AI/AO lifetime, close without early reuse, creation failure and retry");
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    with tempfile.TemporaryDirectory(prefix="meiou-worker-lifetime-") as tmp:
        for name, compiler, ext, text in (("network", "cc", "c", network_fixture()),
                                          ("audio", "cc", "c", audio_fixture()),
                                          ("capture", "cc", "c", capture_fixture()),
                                          ("rtsp", "c++", "cpp", rtsp_fixture()),
                                          ("rtsp_joinable", "c++", "cpp", rtsp_fixture())):
            source, binary = Path(tmp) / (name + "." + ext), Path(tmp) / name
            source.write_text(text)
            command = [compiler, "-std=gnu11" if ext == "c" else "-std=c++11", "-O1", "-g"]
            if name == "rtsp_joinable":
                command += ["-D_20240417"]
            if args.sanitize:
                command += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"]
            subprocess.run(command + [str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=5)
        binary = Path(tmp) / "recorder"
        includes = ("include/anyka", "include/api", "include/tuya", "api/network", "api/video", "api/queue", "lvgl")
        cc = [os.environ.get("HOST_CC", "cc"), "-std=gnu11", "-O1", "-g", "-D_GNU_SOURCE",
              "-DLV_LVGL_H_INCLUDE_SIMPLE", "-pthread", "-ffunction-sections", "-fdata-sections",
              *("-I" + str(ROOT / "src" / inc) for inc in includes)]
        if args.sanitize:
            cc += ["-fsanitize=address,undefined", "-fno-sanitize-recover=all", "-no-pie"]
        subprocess.run(cc + [str(ROOT / "tests/test_monitor_record_stop.c"),
                            str(ROOT / "src/api/queue/queue.c"),
                            "-Wl,--gc-sections,--wrap=fstatfs,--wrap=sync", "-o", str(binary)], check=True)
        subprocess.run([str(binary)], cwd=tmp, check=True, timeout=5)


if __name__ == "__main__":
    main()
