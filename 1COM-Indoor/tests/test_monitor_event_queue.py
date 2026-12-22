#!/usr/bin/env python3
"""Exercise real event admission during shutdown with a saturated fixed pool."""
import argparse
from pathlib import Path
import re
import subprocess
import tempfile


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    root = Path(__file__).resolve().parents[1]
    source = (root / "src/layout/layout_define.c").read_text()
    fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#include "queue.h"
enum {OS_EVENT_TYPE_NONE,OS_EVENT_TYPE_TUYA,OS_EVENT_TYPE_MOTION_DETECT,
OS_EVENT_TYPE_OUTDOOR_STATUS,OS_EVENT_TYPE_WEATHER_STATUS,OS_EVENT_TYPE_SD,OS_EVENT_TYPE_RECORD};
enum {TUYA_EVENT_MONITOR_QUIT=100};
typedef struct {int type;unsigned long arg1,arg2,arg3;} event_msg;
typedef struct {void *prev,*next;event_msg msg;} lv_event_info;
static queue_s lv_os_event_queue_head,lv_os_event_queue_free;
static int lv_os_event_queue_head_mutex,lv_os_event_queue_free_mutex;
static int held_head,held_free;
static bool busy=true;
static bool monitor_shutdown_busy(void){return busy;}
static int ak_thread_mutex_lock(int *p){
    if(p==&lv_os_event_queue_head_mutex){assert(!held_free);assert(!held_head);held_head=1;}
    else {assert(!held_free);held_free=1;} return 0;
}
static int ak_thread_mutex_unlock(int *p){if(p==&lv_os_event_queue_head_mutex)held_head=0;else held_free=0;return 0;}
'''
    for name in (r"static lv_event_info \*lv_os_event_queue_node_new\(",
                 r"static void lv_os_event_queue_node_del\(",
                 r"bool motion_detect_event_push\(", r"bool tuya_monitor_quit_event\("):
        match = re.search(r"^" + name + r"[^\n]*\n\{.*?^\}", source, re.M | re.S)
        assert match, name
        fixture += "\n" + match.group()
    fixture += r'''
static lv_event_info nodes[32];
static void reset(void){queue_initialize(&lv_os_event_queue_head);queue_initialize(&lv_os_event_queue_free);
    memset(nodes,0,sizeof(nodes));for(int i=0;i<32;i++)queue_insert((queue_s*)&nodes[i],&lv_os_event_queue_free);}
static void insert(int type,int value){lv_event_info *n=lv_os_event_queue_node_new();assert(n);
    n->msg.type=type;n->msg.arg1=value;queue_insert((queue_s*)n,&lv_os_event_queue_head);}
static void check_control_order(int count){int next=0,total=0;bool quit=false;
    while(!queue_empty(&lv_os_event_queue_head)){
        lv_event_info *n=(lv_event_info*)queue_delete_next(&lv_os_event_queue_head);
        if(n->msg.type==OS_EVENT_TYPE_TUYA){if(n->msg.arg1==100){assert(next==count&&!quit);quit=true;}
            else assert(n->msg.arg1==(unsigned)next++);}
        lv_os_event_queue_node_del(n);++total;
    }
    assert(next==count&&quit&&total==32);total=0;
    for(queue_s *n=lv_os_event_queue_free.next;n!=&lv_os_event_queue_free;n=n->next){assert(++total<=32);}
    assert(total==32&&!held_head&&!held_free);
}
int main(void){
    reset();for(int i=0;i<30;i++)insert(OS_EVENT_TYPE_TUYA,i);
    for(int i=0;i<100;i++)assert(motion_detect_event_push(7,1));
    assert(motion_detect_event_push(8,1));assert(tuya_monitor_quit_event());check_control_order(30);
    for(int replacement=OS_EVENT_TYPE_OUTDOOR_STATUS;replacement<=OS_EVENT_TYPE_WEATHER_STATUS;replacement++){
        reset();for(int i=0;i<31;i++)insert(OS_EVENT_TYPE_TUYA,i);
        insert(replacement,1);assert(tuya_monitor_quit_event());check_control_order(31);
    }
    reset();for(int i=0;i<32;i++)insert(i%2?OS_EVENT_TYPE_SD:OS_EVENT_TYPE_RECORD,i);
    assert(!tuya_monitor_quit_event()); /* Callback-bearing events are never evicted. */
    reset();busy=false;for(int i=0;i<32;i++)insert(OS_EVENT_TYPE_OUTDOOR_STATUS,i);
    assert(!tuya_monitor_quit_event()); /* Normal queue policy is unchanged. */
    puts("PASS shutdown event flood coalescing, selective reclaim, control FIFO and 32-node ownership");
}
'''
    with tempfile.TemporaryDirectory(prefix="meiou-events-") as temp:
        path = Path(temp) / "events.c"
        binary = Path(temp) / "events"
        path.write_text(fixture)
        cc = ["cc", "-std=gnu11", "-O1", "-g", "-I" + str(root / "src/api/queue")]
        if args.sanitize:
            cc += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"]
        subprocess.run(cc + [str(path), str(root / "src/api/queue/queue.c"), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == "__main__":
    main()
