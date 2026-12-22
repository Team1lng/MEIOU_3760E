#!/usr/bin/env python3
"""Exercise the SD dialogs and LVGL hit testing with an in-memory widget tree."""
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def fixture():
    ui = (ROOT / "src/layout/layout_define.c").read_text(encoding="utf-8")
    indev = (ROOT / "src/lvgl/src/lv_core/lv_indev.c").read_text(encoding="utf-8")
    standby = (ROOT / "src/layout/layout_standby.c").read_text(encoding="utf-8")
    callback = re.search(r"^void standby_sdcard_callback\(.*?^\}", standby, re.M | re.S).group()
    dialogs = ui[ui.index("lv_obj_t *sdcard_insert_msg_box ="):ui.index("void sdcard_event_register(")]
    hit = re.search(r"^lv_obj_t \* lv_indev_search_obj\(.*?^\}", indev, re.M | re.S).group()
    cleanup = re.search(r"^void lv_obj_del_reload\(.*?^\}", ui, re.M | re.S).group()
    styles = sorted(set(re.findall(r"\b(lv_obj_set_style_local_\w+)\(", dialogs)))
    return r'''
#include <assert.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdio.h>
#include <string.h>
typedef int lv_event_t, lv_point_t, rom_bin_info;
typedef struct widget {
    struct widget *parent, *child_ll, *next;
    bool click, deleted;
    void *user_data;
    const char *text;
    void (*event)(struct widget *,lv_event_t);
} lv_obj_t;
typedef struct { void (*OPS_DOWN)(lv_obj_t *); void (*OPS_UP)(lv_obj_t *); } btn_data;
static lv_obj_t screen, pool[100], *confirm;
static int created, formats, reloads, layout_file_list;
static bool lit=true, scanning, present, ready, formatting, list;
static uint32_t mounted_at;
static int *standby_task_t, refreshes, refreshed_before_popup;
#define lv_task_reset(t) ((void)0)
static uint32_t sdcard_insert_start_ms(void){return mounted_at;}
unsigned long long os_get_ms(void){return mounted_at+45;}
bool backlight_status_get(void){return lit;}
static bool is_sdcard_insert(void){return present;}
static bool sdcard_is_scanning(void){return scanning;}
static bool media_record_local_ready(void){return ready;}
static bool format_sd_card_status(void){return formatting;}
static void start_format_sd_card(int mode){assert(mode==3);++formats;}
#define current_layout_get() (list ? &layout_file_list : NULL)
#define pLAYOUT(name) (&layout_##name)
#define goto_layout(p) (++reloads)
#define STR_INSET_SD_SUCCEE "inserted"
#define STR_NO_SD_CARD "removed"
#define STR_PLEASE_FORMAT_SD "invalid"
#define STR_FORMATING "formatting"
#define STR_FORMAT_SUCCE "formatted"
#define text_str(s) (s)
#define Debug(...) ((void)0)
#define LV_EVENT_DELETE 1
#define LV_STATE_DISABLED 1
#define lv_scr_act() (&screen)
#define _LV_LL_READ(head,i) for((i)=(head);(i);(i)=(i)->next)
#define lv_obj_hittest(obj,p) true
#define lv_obj_get_click(obj) ((obj)->click)
#define lv_obj_get_parent(obj) ((obj)->parent)
#define lv_obj_get_hidden(obj) false
#define lv_obj_is_protected(...) false
#define lv_obj_get_state(...) 0
#define lv_obj_set_click(obj,v) ((obj)->click=(v))
#define lv_obj_set_event_cb(obj,cb) ((obj)->event=(cb))
#define lv_label_get_text(obj) ((obj)->text)
#define lv_label_set_text(obj,s) ((obj)->text=(s))
#define lv_obj_align(...) ((void)0)
#define lv_label_set_long_mode(...) ((void)0)
#define lv_obj_set_pos(...) ((void)0)
#define lv_obj_set_size(...) ((void)0)
#define lv_img_set_src(...) ((void)0)
#define rom_bin_info_get(...) 0
#define btn_touch_event_listen(btn) (confirm=(btn))
static lv_obj_t *make(lv_obj_t *parent, void *unused) {
    assert(created < 100);
    lv_obj_t *o=&pool[created++];
    o->parent=parent; o->next=parent->child_ll; parent->child_ll=o; o->click=true;
    return o;
}
#define lv_cont_create make
#define lv_img_create make
#define lv_btn_create make
#define lv_label_create make
#define msg_window_create(...) make(&screen,NULL)
static void lv_obj_del(lv_obj_t *o) {
    assert(o && !o->deleted);
    while(o->child_ll) lv_obj_del(o->child_ll);
    lv_obj_t **p=&o->parent->child_ll;
    while(*p!=o) p=&(*p)->next;
    *p=o->next; o->deleted=true;
    if(o->event) o->event(o,LV_EVENT_DELETE);
}
''' + "".join(f"#define {name}(...) ((void)0)\n" for name in styles) + hit + "\n" + cleanup + "\n" + dialogs + r'''
static void standby_shorcut_refresh(void) {
    ++refreshes;
    if (ready && !sdcard_insert_msg_box) ++refreshed_before_popup;
}
''' + callback + r'''
static void check_dialog(const char *text) {
    assert(sdcard_insert_msg_box && !confirm->deleted);
    assert(!strcmp(lv_label_get_text((lv_obj_t *)sdcard_insert_msg_box->user_data),text));
    assert(lv_indev_search_obj(&screen,NULL)==confirm);
}
static void press_confirm(void) {
    ((btn_data *)confirm->user_data)->OPS_DOWN(confirm);
    ((btn_data *)confirm->user_data)->OPS_UP(confirm);
    assert(!sdcard_insert_msg_box && confirm->deleted);
}
int main(void) {
    lv_obj_t *underlying=make(&screen,NULL);
    present=scanning=true; list=true;
    int before=created;
    setting_sdcard_callback(1,0);
    setting_sdcard_callback(0,0); setting_sdcard_callback(1,1); setting_sdcard_callback(2,3);
    assert(created==before && !reloads && lv_indev_search_obj(&screen,NULL)==underlying);
    /* Keep all input available until the counts and recording APIs are ready. */
    setting_sdcard_callback(1,1);
    assert(created==before && !reloads && screen.child_ll==underlying);
    mounted_at=1000; scanning=false; ready=true;
    standby_sdcard_callback(1,1); check_dialog("inserted");
    assert(refreshes==1 && refreshed_before_popup==1 && reloads==1);
    before=created;
    setting_sdcard_callback(1,1);
    assert(created==before && reloads==1);
    /* Only the original confirmation may be added above the page. */
    assert(screen.child_ll==sdcard_insert_msg_box && sdcard_insert_msg_box->next==underlying);
    press_confirm(); assert(!formats);
    assert(screen.child_ll==underlying && lv_indev_search_obj(&screen,NULL)==underlying);
    setting_sdcard_callback(1,1); assert(!sdcard_insert_msg_box && reloads==1);
    list=ready=false; scanning=true; mounted_at=0;
    setting_sdcard_callback(1,0); assert(screen.child_ll==underlying);
    mounted_at=4000; lit=false; ready=true; scanning=false;
    setting_sdcard_callback(1,1); assert(!sdcard_insert_msg_box);
    lit=true; setting_sdcard_callback(1,1); check_dialog("inserted");
    ready=false;
    scanning=present=false; mounted_at=0;
    setting_sdcard_callback(1,1); setting_sdcard_callback(0,0);
    check_dialog("removed"); press_confirm();
    present=ready=true; mounted_at=5000;
    setting_sdcard_callback(1,1); check_dialog("inserted");
    lv_obj_t *old=confirm;
    btn_data *old_data=(btn_data *)old->user_data;
    old_data->OPS_DOWN(old);
    ready=false; mounted_at=0;
    setting_sdcard_callback(2,3);
    check_dialog("invalid"); assert(old->deleted && confirm!=old && !formats);
    old_data->OPS_UP(old);
    check_dialog("invalid"); assert(!formats);
    setting_sdcard_callback(2,3); check_dialog("invalid"); press_confirm(); assert(formats==1);
    formatting=scanning=true; setting_sdcard_callback(2,1);
    assert(sdcard_format_t && !sdcard_insert_msg_box);
    formatting=scanning=false; ready=true; setting_sdcard_callback(2,2);
    check_dialog("formatted"); press_confirm(); assert(formats==1);
    lit=false; setting_sdcard_callback(1,1); assert(!sdcard_insert_msg_box);
    puts("PASS SD counts before single ready dialog, input, removal, format and sleep");
}
'''


if __name__ == "__main__":
    with tempfile.TemporaryDirectory(prefix="meiou-sd-ui-") as tmp:
        source = Path(tmp) / "dialogs.c"
        source.write_text(fixture(), encoding="utf-8")
        binary = Path(tmp) / "dialogs"
        subprocess.run([os.environ.get("HOST_CC", "cc"), "-std=gnu11", "-O1",
                        str(source), "-o", str(binary)], check=True)
        subprocess.run([str(binary)], check=True, timeout=5)
