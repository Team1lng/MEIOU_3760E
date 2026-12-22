#!/usr/bin/env python3
"""Exercise monitor exit, standby widgets, and UI event dispatch on host."""
import argparse
import os
from pathlib import Path
import re
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[1]


def function(source, prefix):
    match = re.search(r"^" + prefix + r"[^\n]*\n\{.*?^\}", source, re.M | re.S)
    assert match, prefix
    return match.group()


def quit_fixture():
    source = (ROOT / "src/layout/layout_monitor.c").read_text()
    quit_fn = function(source, r"static void LAYOUT_QUIT_FUNC\(monitor\)")
    fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#define Debug(...) ((void)0)
#define LAYOUT_QUIT_FUNC(x) quit(void)
typedef enum {MON_CH_NONE,MON_CH_DOOR_1,MON_CH_DOOR_2} MONITOR_CH;
typedef struct {int x,y,r,b;} lv_area_t;
static bool hidden, stopped, talked_off, local_talk_hangup, cleared;
static int is_tuya_talking,is_talking,is_talked,record_message_ing,monitor_ring_timeout_val;
static int is_tuya_enter,is_monitor_call,wifi_control,layout_is_monitor;
bool need_load_bg_flag;
static void *sdcard_insert_msg_box,*monitor_time_ptask,*monitor_timer_ptask,*montior_talk_task_t,*auto_record_task_t;
static void *record_message_task_t,*monitor_ring_time_ptask,*monitor_chime_ptask,*montior_busy_msg_box;
static MONITOR_CH channel;
static MONITOR_CH monitor_channel_get(void){return channel;}
unsigned long long os_get_ms(void){return 1;}
static void fb_video_mode_enable(bool value){assert(!value);hidden=true;}
static void send_monitor_talk_cmd(bool value){assert(!value);talked_off=true;}
static void monitor_clear_exit_talk_busy(MONITOR_CH ch){assert(stopped && ch!=MON_CH_NONE);cleared=true;}
static bool monitor_close_async(MONITOR_CH saved){assert(hidden && saved==channel);stopped=true;channel=MON_CH_NONE;return true;}
'''
    ignored = "device_monitor_busy_register gui_draw_area_set audio_play_stop_set lv_obj_del lv_task_del chime_gpio_disable outdoor_order_set monitor_call_label_display standby_timer_open outdoor_call_event_register mechanical_key_event_register record_jpeg_event_register record_video_event_register indoor_cmd_event_register network_event_register device_adc_key_register tuya_event_register lv_obj_set_click user_data_save backlight_open talk_led_gpio_control unlock_led_gpio_control monitor_enter_way_set"
    for name in ignored.split():
        fixture += f"\n#define {name}(...) ((void)0)"
    return fixture + "\n" + quit_fn + r'''
int main(void){
    for(int ch=1;ch<=2;ch++) for(int talk=0;talk<=1;talk++){
        channel=ch; is_talking=talk; is_tuya_talking=0;
        hidden=stopped=talked_off=cleared=false;
        local_talk_hangup=talk;
        quit();assert(hidden && stopped && talked_off==(bool)talk && !is_talking);
        assert(!local_talk_hangup && cleared==!talk);
    }
    puts("PASS UI quit door1/door2 idle/talking uses request only");
}
'''


def hangup_fixture():
    src = ROOT / "src"
    monitor = (src / "layout/layout_monitor.c").read_text()
    standby = (src / "layout/layout_standby.c").read_text()
    network = (src / "api/network/network_common.c").read_text()
    main = (src / "main.c").read_text()
    state = network[network.index("#define LOCAL_HANGUP_HOME_MS"):network.index("int get_outdoor_version(")]
    code = "\n".join((
        state,
        function(network, r"static void net_common_outdoor_talk_func\("),
        function(network, r"static void net_common_outdoor_call_func\("),
        function(monitor, r"static void monitor_prepare_local_hangup\("),
        function(monitor, r"static void monitor_hand_btn_up\("),
        function(standby, r"static bool standby_home_blocked\("),
        function(standby, r"static void standby_click_up\("),
        function(standby, r"static void standby_time_touch_up\("),
        function(main, r"void main_device_monitor_busy_func\("),
    ))
    return r'''
#include <assert.h>
#include <pthread.h>
#include <stdbool.h>
#include <stdio.h>
#define MEIOU_VERSION
#define Debug(...) ((void)0)
typedef enum {MON_CH_NONE, MON_CH_DOOR_1, MON_CH_DOOR_2, MON_CH_CCTV_1} MONITOR_CH;
typedef enum {MONITOR_ENTER_MANUAL, MONITOR_ENTER_CALL, MONITOR_ENTER_TUYA} MONITOR_ENTER_WAY;
typedef enum {DEVICE_UNKONW, DEVICE_OUTDOOR_1=7, DEVICE_OUTDOOR_2} network_device;
typedef int lv_obj_t;
typedef struct {int send_device, arg1, arg2;} net_common_pack_info;
typedef struct {int cmd, arg1, arg2, device;} network_cmd_data;
enum {NET_COMMON_CMD_NONE, NET_COMMON_CMD_DEVICE_BUSY, AI_AO_O};
static struct {struct {bool talk_busy;} info[2];} OutDoor_Info;
static struct {struct {bool screen_saver;} other;} settings;
static int layout_home, layout_standby, layout_dev_busy, layout_monitor;
static int *page;
#define pLAYOUT(name) (&layout_##name)
#define current_layout_get() page
#define goto_layout(target) (page=(target))
#define user_data_get() (&settings)
static bool tuya, is_talking, is_tuya_talking, local_talk_hangup, idle_on_send;
static MONITOR_CH current_channel;
static MONITOR_ENTER_WAY current_way;
#define monitor_channel_get() current_channel
#define monitor_enter_way_get() current_way
#define tuya_monitor_state_get() tuya
#define outdoor_order_set(cmd) ((void)0)
static bool backlight_status_get(void){return true;}
struct ak_timeval {long ms;};
static long now;
static void ak_get_ostime(struct ak_timeval *v){v->ms=now;}
static long ak_diff_ms_time(struct ak_timeval *a,struct ak_timeval *b){return a->ms-b->ms;}
static int network_local_device=1, device_family_id=1;
bool upgradeing_flag;
#define is_audio_talk_open() 0
#define tuya_online_clinet_num_get() 0
#define network_send_cmd_data(...) ((void)0)
bool indoor_cmd_event_push(unsigned long a,unsigned long b){return true;}
bool outdoor_call_event_push(char a,char b){return true;}
void outdoor_set_talk_busy(network_device device, bool busy);
static void send_monitor_hang_cmd(void){
    if(idle_on_send)outdoor_set_talk_busy(DEVICE_OUTDOOR_1,false);
}
''' + code + r'''
int main(void){
    lv_obj_t btn;
    for(int i=0;i<2;++i){
        network_device door=i?DEVICE_OUTDOOR_2:DEVICE_OUTDOOR_1;
        network_device other=i?DEVICE_OUTDOOR_1:DEVICE_OUTDOOR_2;
        current_channel=i?MON_CH_DOOR_2:MON_CH_DOOR_1;
        current_way=i?MONITOR_ENTER_CALL:MONITOR_ENTER_MANUAL;
        is_talking=true;
        page=&layout_monitor;
        outdoor_set_talk_busy(door,true);
        assert(standby_home_blocked());
        monitor_hand_btn_up(i?NULL:&btn);
        assert(page==&layout_standby && local_talk_hangup);
        now+=2600;
        outdoor_set_talk_busy(door,true);
        assert(get_outdoor_talk_state(current_channel));  /* Monitor access still sees busy. */
        standby_click_up(NULL);
        assert(page==&layout_home);
        main_device_monitor_busy_func(door,0);
        assert(page==&layout_home);
        page=&layout_standby;
        tuya=true;standby_click_up(NULL);assert(page==&layout_standby);tuya=false;
        outdoor_set_talk_busy(other,true);
        standby_time_touch_up(NULL);assert(page==&layout_standby);
        outdoor_set_talk_busy(other,false);
        now+=1500;
        standby_time_touch_up(NULL);assert(page==&layout_home);
        outdoor_set_talk_busy(door,false);
        main_device_monitor_busy_func(door,0);assert(page==&layout_home);
        outdoor_set_talk_busy(door,true);
        main_device_monitor_busy_func(door,0);assert(page==&layout_dev_busy);
        outdoor_set_talk_busy(door,false);
    }
    current_channel=MON_CH_DOOR_1;current_way=MONITOR_ENTER_MANUAL;
    outdoor_set_talk_busy(DEVICE_OUTDOOR_1,true);
    monitor_hand_btn_up(&btn);
    now+=LOCAL_HANGUP_HOME_MS-1;
    outdoor_set_talk_busy(DEVICE_OUTDOOR_1,true);
    assert(!standby_home_blocked());
    ++now;assert(standby_home_blocked()); /* Repeated busy cannot renew the grace period. */
    monitor_hand_btn_up(&btn);
    net_common_outdoor_talk_func((net_common_pack_info){2,current_channel,1});
    assert(standby_home_blocked());
    monitor_hand_btn_up(&btn);
    net_common_outdoor_call_func((net_common_pack_info){DEVICE_OUTDOOR_1,0,1});
    assert(standby_home_blocked());
    idle_on_send=true;monitor_hand_btn_up(&btn);idle_on_send=false;
    outdoor_set_talk_busy(DEVICE_OUTDOOR_1,true);assert(standby_home_blocked());
    is_talking=false;monitor_hand_btn_up(&btn);assert(standby_home_blocked());
    is_talking=true;is_tuya_talking=true;monitor_hand_btn_up(&btn);assert(standby_home_blocked());
    is_tuya_talking=false;current_way=MONITOR_ENTER_TUYA;monitor_hand_btn_up(&btn);assert(standby_home_blocked());
    current_way=MONITOR_ENTER_MANUAL;current_channel=MON_CH_CCTV_1;monitor_hand_btn_up(&btn);assert(standby_home_blocked());
    puts("PASS first Home tap after local hangup, delayed busy, two doors, peer, Tuya, expiry");
}
'''


def navigation_fixture():
    source = (ROOT / "src/layout/layout_define.c").read_text()
    start = source.index("static const layout *media_wait_layout;")
    end = source.index("\nbool layout_clear(", start)
    code = source[start:end]
    event = function(source, r"static void lv_os_event_task\(")
    fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
enum {MON_CH_NONE=0,MONITOR_ENTER_NONE=0};
typedef int MONITOR_CH;
typedef int MONITOR_ENTER_WAY;
typedef struct layout {void (*enter)(void);void (*quit)(void*);} layout;
typedef struct _lv_task_t {void(*fn)(struct _lv_task_t*);} lv_task_t;
typedef struct {int x1,y1,x2,y2;} lv_area_t;
#define pLAYOUT(n) (&layout_##n)
#define LV_TASK_PRIO_HIGH 1
#define LV_HOR_RES_MAX 1024
#define LV_VER_RES_MAX 600
static bool busy, fail_timer;
static int channel,way,entered,quit_calls,cleaned,resumes,cancels,polls;
static int restored_channel, restored_way;
static lv_task_t slot;
static void enter(void){++entered;restored_channel=channel;restored_way=way;}
static void quit(void *p){(void)p;++quit_calls;}
static void monitor_quit(void *p){(void)p;++quit_calls;busy=true;channel=0;way=0;}
static const layout layout_monitor={enter,monitor_quit},layout_cctv={enter,quit},layout_call={enter,quit},layout_interphone={enter,quit};
static const layout layout_file_list={enter,quit},layout_video={enter,quit},layout_photo={enter,quit},layout_setting_ipc={enter,quit};
static const layout layout_standby={enter,quit},layout_home={enter,quit};
static const layout layout_media_photo={enter,quit},layout_media_music={enter,quit};
static const layout *cur_layout,*prev_layout;
typedef void lv_obj_t;
static lv_obj_t *sdcard_insert_msg_box,*device_id_repeat_msg_obj;
static bool scanning;
static bool sdcard_is_scanning(void){return scanning;}
static bool format_sd_card_status(void){return false;}
static void lv_obj_del_reload(lv_obj_t **obj){*obj=NULL;}
void standby_enter_from_home(void){enter();}
static bool monitor_shutdown_busy(void){return busy;}
static void monitor_shutdown_poll(void){++polls;}
static void monitor_shutdown_cancel_audio(void){++cancels;}
static void monitor_shutdown_resume_audio(void){assert(!busy);++resumes;}
static int monitor_channel_get(void){return channel;}
static int monitor_enter_way_get(void){return way;}
static void monitor_channel_set(int ch){channel=ch;}
static void monitor_enter_way_set(int w){way=w;}
static lv_task_t *lv_task_create(void(*f)(lv_task_t*),int ms,int pri,void *data)
{(void)ms;(void)pri;(void)data;slot.fn=f;return fail_timer?NULL:&slot;}
static void lv_task_del(lv_task_t *t){(void)t;}
unsigned long long os_get_ms(void){return 1;}
void disp_mark_layout_switched(unsigned long long t){(void)t;}
void gui_raw_clear(void){}
static void lv_obj_clean(void *o){(void)o;++cleaned;}
static void *lv_scr_act(void){return NULL;}
static void lv_anim_del_all(void){}
static void gui_draw_area_set(lv_area_t *a,int n){(void)a;(void)n;}
bool goto_layout(const layout *target);
typedef struct queue_s{struct queue_s *prev,*next;} queue_s;
typedef struct {int type;} event_msg;
typedef struct {void *prev,*next;event_msg msg;} lv_event_info;
enum {OS_EVENT_TYPE_OUTDOOR_CALL,OS_EVENT_TYPE_TUYA,OS_EVENT_TYPE_MOTION_DETECT,
OS_EVENT_TYPE_INTERPHONE,OS_EVENT_TYPE_INDOOR_CMD,OS_EVENT_TYPE_ALARM,
OS_EVENT_TYPE_MECHANICAL_KEY,OS_EVENT_TYPE_MONITOR_BUSY,OS_EVENT_TYPE_RECORD};
static queue_s lv_os_event_queue_head;
static int lv_os_event_queue_head_mutex,handled,standby_ticks;
static int ak_thread_mutex_lock(int *m){(void)m;return 0;}
static int ak_thread_mutex_unlock(int *m){(void)m;return 0;}
static int queue_empty(queue_s *q){return q->next==q;}
static queue_s *queue_delete_next(queue_s *q){queue_s *n=q->next;q->next=n->next;n->next->prev=q;return n;}
static void lv_os_event_queue_node_del(lv_event_info *n){(void)n;}
static void lv_os_event_handle(event_msg *m){(void)m;++handled;}
bool standby_timer_check(void){++standby_ticks;return true;}
static void standby_status_refresh_after_flip(void){}
'''
    return fixture + "\n" + code + "\n" + event + r'''
static void reset(void){
    busy=true;fail_timer=false;cur_layout=pLAYOUT(home);media_wait_layout=NULL;media_wait_task=NULL;
    entered=quit_calls=cleaned=resumes=cancels=0;channel=1;way=4;
}
int main(void){
    const layout *targets[]={pLAYOUT(monitor),pLAYOUT(cctv),pLAYOUT(file_list),pLAYOUT(video),
        pLAYOUT(photo),pLAYOUT(setting_ipc),pLAYOUT(call),pLAYOUT(interphone),
        pLAYOUT(media_photo),pLAYOUT(media_music)};
    for(unsigned i=0;i<sizeof(targets)/sizeof(*targets);i++){
        reset();assert(goto_layout(targets[i]) && !entered && !quit_calls && !cleaned);
        media_layout_wait_task(&slot);assert(!entered);
        channel=99;way=88;busy=false;media_layout_wait_task(&slot);
        assert(cur_layout==targets[i] && entered==1 && quit_calls==1);
        bool monitoring=targets[i]==pLAYOUT(monitor)||targets[i]==pLAYOUT(cctv);
        assert(restored_channel==(monitoring?1:0) && restored_way==(monitoring?4:0));
        assert(resumes==(layout_uses_audio(targets[i])?1:0));
    }
    reset();sdcard_insert_msg_box=&slot;assert(goto_layout(pLAYOUT(monitor)));assert(sdcard_insert_msg_box==&slot);
    assert(goto_layout(pLAYOUT(home)));assert(!sdcard_insert_msg_box);
    assert(!media_wait_task && !media_wait_layout && entered==1 && !resumes);
    reset();assert(goto_layout(pLAYOUT(monitor)));channel=2;way=5;
    assert(goto_layout(pLAYOUT(cctv)));busy=false;media_layout_wait_task(&slot);
    assert(cur_layout==pLAYOUT(cctv) && restored_channel==2 && restored_way==5);
    reset();fail_timer=true;assert(!goto_layout(pLAYOUT(monitor)) && !entered && !media_wait_layout);
    reset();busy=false;cur_layout=pLAYOUT(monitor);
    assert(goto_layout(pLAYOUT(call)));assert(busy && cur_layout==pLAYOUT(standby));
    assert(quit_calls==1 && entered==1 && media_wait_layout==pLAYOUT(call));
    busy=false;media_layout_wait_task(&slot);assert(cur_layout==pLAYOUT(call) && quit_calls==2 && entered==2);
    reset();busy=false;cur_layout=pLAYOUT(standby);
    for(int pass=0;pass<100;pass++){
        assert(goto_layout(pLAYOUT(monitor)) && cur_layout==pLAYOUT(monitor));
        assert(cleaned==2*pass+1 && quit_calls==cleaned && entered==cleaned);
        assert(goto_layout(pLAYOUT(standby)) && cur_layout==pLAYOUT(standby));
        assert(busy && !media_wait_layout && cleaned==2*pass+2 && quit_calls==cleaned && entered==cleaned);
        busy=false;
    }
    puts("PASS 100 standby/monitor round trips clean the active screen and enter standby during shutdown");
    for(int type=OS_EVENT_TYPE_OUTDOOR_CALL;type<=OS_EVENT_TYPE_MONITOR_BUSY;type++){
        lv_event_info a={.msg={type}},b={.msg={OS_EVENT_TYPE_RECORD}};
        a.prev=&lv_os_event_queue_head;a.next=&b;b.prev=&a;b.next=&lv_os_event_queue_head;
        lv_os_event_queue_head.next=(queue_s*)&a;lv_os_event_queue_head.prev=(queue_s*)&b;
        handled=standby_ticks=polls=0;busy=true;
        scanning=true;sdcard_insert_msg_box=&slot;
        lv_os_event_task(NULL);assert(!handled && standby_ticks==1 && polls==1 && !sdcard_insert_msg_box);
        lv_os_event_task(NULL);assert(!handled && !sdcard_insert_msg_box);
        scanning=false;
        busy=false;lv_os_event_task(NULL);assert(handled==1 && lv_os_event_queue_head.next==(queue_s*)&b);
        lv_os_event_task(NULL);assert(handled==2 && queue_empty(&lv_os_event_queue_head));
    }
    puts("PASS UI defer/resume/cancel/overwrite/timer-failure/direct-transition/FIFO events");
}
'''


def standby_clock_source(source):
    start = source.index("static lv_task_t *standby_timer_ptask")
    end = source.index("\n/*\n\nstatic void standy_call_records_btn_down", start)
    return source[start:end].replace('#include "tuya_ipc_stream_storage.h"', "")


def standby_fixture():
    source = (ROOT / "src/layout/layout_standby.c").read_text()
    start = source.index("static lv_task_t *standby_media_resume_t;")
    end = source.index("\nstatic void LAYOUT_ENETER_FUNC(standby)", start)
    resume = source[start:end]
    clock = standby_clock_source(source)
    start_icons = source.index("\n#endif", source.index("static lv_obj_t *OUTDOOR2_LOCK_MODULE_CREATE("))
    icons = source[start_icons + len("\n#endif"):source.index("static lv_obj_t *motion_channel_label")]
    mailbox_resource = re.search(r"^static rom_bin_info info_mailbox = .+$", source, re.M).group()
    display = (ROOT / "src/layout/layout_define.c").read_text()
    event = function(display, r"static void lv_os_event_task\(")
    mailbox_push = function(display, r"bool mailbox_status_detect_push\(")
    network = (ROOT / "src/api/network/network_common.c").read_text()
    mailbox_receive = function(network, r"static void net_common_mailbox_status_func\(")
    registrations = "\n".join(function(display, rf"void {name}_status_event_register\(")
                              for name in ("dev_info", "mailbox"))
    status_dispatch = re.findall(r"^\tcase OS_EVENT_TYPE_(?:OUTDOOR_STATUS|MAILBOX):\n.*?^\t\tbreak;",
                                 function(display, r"static void lv_os_event_handle\("), re.M | re.S)
    assert len(status_dispatch) == 2
    handler = ("static void lv_os_event_handle(const event_msg *msg)\n{\n\tswitch (msg->type) {\n"
               + "\n".join(status_dispatch) + "\n\tdefault: assert(false);\n\t}\n}\n")
    renderer = display[display.index("#define ICON_OFFSET"):display.index("static const layout *media_wait_layout;")]
    black_screen = function(source, r"void standby_black_screen\(")
    hide_widgets = function(source, r"static void standby_obj_disable\(")
    shortcuts = function(source, r"static void standby_shortcuts_hide\(")
    sleep = function(source, r"static void standby_task\(lv_task_t \*task_t\)")
    enter = function(source, r"static void LAYOUT_ENETER_FUNC\(standby\)")
    quit_fn = function(source, r"static void LAYOUT_QUIT_FUNC\(standby\)")
    fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <stdio.h>
#include <string.h>
#define Debug(...) ((void)0)
#define MAILBOX_MODULE_EN
#define PUBLIC_VERSION
#define MEIOU_VERSION
#define LAYOUT_ENETER_FUNC(x) standby_page_enter(void)
#define LAYOUT_QUIT_FUNC(x) standby_quit(void)
enum {LV_LABEL_PART_MAIN,LV_STATE_DEFAULT,LV_OPA_TRANSP,ROM_RES_BG_BG3_JPG,
LV_TASK_PRIO_HIGH,MOTION_DELECT_INTERVAL=100,DEVICE_INDOOR_ID1=1,MUTE_PATTERN=9,
FILE_TYPE_SD_PICTURE=20,FILE_TYPE_SD_MUSIC,LV_LINE_PART_MAIN,LV_OPA_0,LV_OPA_100,
LV_CONT_PART_MAIN,BLACK_SCREEN,E_IPC_ACTIVEATED,WIRED_NET,DEVICE_OUTDOOR_1,DEVICE_OUTDOOR_2,
MONITOR_ENTER_CALL,ROM_RES_STANDY_MAILBOX1_PNG,ROM_RES_SETTING_WIFI_3_PNG,
ROM_RES_TUYA_REGISTER_PNG,ROM_RES_NO_DOOR1_PNG,ROM_RES_NO_DOOR2_PNG,LV_OBJ_PART_MAIN,
LV_LABEL_LONG_CROP,LV_LABEL_ALIGN_CENTER,LV_TASK_PRIO_LOWEST,TUYA_EVENT_MAILBOX_STATUS};
typedef int rom_bin_info;
typedef struct lv_obj {
    void *user_data;
    struct lv_obj *parent;
    const rom_bin_info *image_source;
    int id, layer;
    bool hidden, alive;
} lv_obj_t;
typedef struct _lv_task_t {void (*callback)(struct _lv_task_t *);int period;} lv_task_t;
typedef int btn_data;
typedef int lv_font_t;
typedef struct {int x,y,width,high;} Controls_location;
typedef void (*event_pro_callback)(unsigned long, unsigned long);
typedef struct layout {int unused;} layout;
static layout layout_standby,layout_home;
#define pLAYOUT(n) (&layout_##n)
#define FONT_SIZE_L(size) (&(lv_font_t){size})
static lv_obj_t screen, widgets[24];
static unsigned widget_count, icon_binds[ROM_RES_NO_DOOR2_PNG + 1];
static unsigned background_moves;
static lv_obj_t *sdcard_insert_msg_box,*back_btn;
enum {SHORTCUT_CONT,MONITOR_MODULE,CALL_MODULE,MESSAGE_MODULE,MOTION_MODULE,SHORTCUT_TOTAL};
typedef struct {lv_obj_t *obj;} user_obj;
static user_obj STORTCAT_OBJ[SHORTCUT_TOTAL];
#define USER_OBJ_GET(group,id) ((group)[id])
#define USER_OBJ_GROUP_CREATE(group) create_shortcut_bar()
#define USER_OBJ_GROUP_DESTROY(group) memset(group,0,sizeof(group))
static lv_task_t *motion_time_ptask,*motion_record_task_t,*digital_picture_ptask;
static void *picture_data;
static int motion_timeout_val;
enum {MONITOR_ENTER_MONTION=30};
static struct {int condition;} weather;
#define tuya_weather_get() (&weather)
static void watch_dog_feed(void){}
static event_pro_callback status_listener,mail_listener;
static bool backlight,flipped;
static bool busy,pending,card,custom_music_power,fail_timer,finish_during_enter,mute_during_enter;
static int photos,music,backgrounds,navigations,timer_deletes,photo_count,music_count;
static lv_task_t slots[32],*standby_task_t,*motion_detect_task_t;
static unsigned slot_count;
static unsigned mailbox_event_attempts,mailbox_visibility_writes;
static bool drop_mailbox_event;
static enum {MAILBOX_ALLOC_OK, MAILBOX_ALLOC_CONTAINER, MAILBOX_ALLOC_IMAGE, MAILBOX_ALLOC_BIND} mailbox_fail;
static layout *current=&layout_standby;
typedef struct {int motion_sensitivity,mailbox_num;} outdoor_settings;
static struct {struct {int screen_saver,model,network_device,brightness,date_format;} other;
    outdoor_settings door1,door2;
    struct {bool wifi_connect_flag;} wifi;
    int pairing_mode;
    struct {int digital_photo_frame_sw,bg_music_sw;} scene;} settings;
static bool wifi_control;
void gui_raw_clear(void){}
static bool monitor_shutdown_busy(void){return busy;}
static bool layout_media_waiting(void){return pending;}
static layout *current_layout_get(void){return current;}
static bool goto_layout(const layout *l){assert(!busy && l==&layout_standby);++navigations;return true;}
static void standby_time_display_task(lv_task_t *task);
static void motion_detect_task(lv_task_t *task){(void)task;}
static void lv_task_del(lv_task_t *task){assert(task);task->callback=NULL;++timer_deletes;}
static lv_task_t *lv_task_create(void (*callback)(lv_task_t *),int period,int priority,void *data){
    (void)priority;(void)data;
    if(callback==standby_time_display_task){
        if(finish_during_enter)busy=false;
        if(mute_during_enter)settings.other.model=MUTE_PATTERN;
    }
    if(fail_timer)return NULL;
    assert(slot_count<sizeof(slots)/sizeof(*slots));
    lv_task_t *task=&slots[slot_count++];*task=(lv_task_t){callback,period};return task;
}
static lv_obj_t *lv_scr_act(void){return &screen;}
static lv_obj_t *lv_cont_create(lv_obj_t *parent,lv_obj_t *copy){
    if(mailbox_fail==MAILBOX_ALLOC_CONTAINER){mailbox_fail=MAILBOX_ALLOC_OK;return NULL;}
    (void)copy;assert(widget_count<sizeof(widgets)/sizeof(*widgets));
    lv_obj_t *obj=&widgets[widget_count++];
    *obj=(lv_obj_t){.parent=parent,.layer=(int)widget_count,.alive=true};
    return obj;
}
static void create_shortcut_bar(void){
    lv_obj_t *bar=lv_cont_create(&screen,NULL);
    STORTCAT_OBJ[SHORTCUT_CONT].obj=bar;
    for(unsigned i=MONITOR_MODULE;i<SHORTCUT_TOTAL;i++)
        STORTCAT_OBJ[i].obj=lv_cont_create(bar,NULL);
}
#define lv_label_create lv_cont_create
static lv_obj_t *lv_img_create(lv_obj_t *parent,lv_obj_t *copy){
    if(parent->id==101 && mailbox_fail==MAILBOX_ALLOC_IMAGE){mailbox_fail=MAILBOX_ALLOC_OK;return NULL;}
    return lv_cont_create(parent,copy);
}
static lv_obj_t *lv_obj_get_child_form_id(lv_obj_t *parent,int id){
    for(unsigned i=0;i<widget_count;i++)if(widgets[i].alive && widgets[i].parent==parent && widgets[i].id==id)return &widgets[i];
    return NULL;
}
static void lv_obj_set_id(lv_obj_t *obj,int id){obj->id=id;}
static void lv_obj_move_background(lv_obj_t *obj){
    int low=obj->layer;
    for(unsigned i=0;i<widget_count;i++)
        if(widgets[i].alive && widgets[i].parent==obj->parent && widgets[i].layer<low)low=widgets[i].layer;
    obj->layer=low-1;
    ++background_moves;
}
static void lv_obj_set_hidden(lv_obj_t *obj,bool hide){
    assert(obj && obj->alive);
    if(obj->id==101)++mailbox_visibility_writes;
    obj->hidden=hide;
}
static bool lv_obj_get_hidden(lv_obj_t *obj){assert(obj && obj->alive);return obj->hidden;}
static void lv_obj_del(lv_obj_t *obj){
    assert(obj->alive);
    for(unsigned i=0;i<widget_count;i++)if(widgets[i].alive && widgets[i].parent==obj)lv_obj_del(&widgets[i]);
    obj->alive=false;
}
static void standby_weather_widgets_create(void){
    lv_obj_t *panel=lv_cont_create(&screen,NULL);
    lv_obj_set_id(panel,8);
    lv_obj_set_hidden(panel,!weather.condition);
}
static void standby_weather_widgets_hidden(bool hidden){
    lv_obj_t *panel=lv_obj_get_child_form_id(&screen,8);
    if(panel)lv_obj_set_hidden(panel,hidden);
}
static void lv_img_set_src(lv_obj_t *obj,const rom_bin_info *info){
    assert(obj->alive);
    if(*info==ROM_RES_STANDY_MAILBOX1_PNG && mailbox_fail==MAILBOX_ALLOC_BIND){mailbox_fail=MAILBOX_ALLOC_OK;return;}
    obj->image_source=info;
    ++icon_binds[*info];
}
static const void *lv_img_get_src(lv_obj_t *obj){assert(obj->alive);return obj->image_source;}
static bool backlight_status_get(void){return backlight;}
static void backlight_open(bool on,bool monitor,int brightness){(void)monitor;(void)brightness;backlight=on;}
static bool disp_layout_first_flip_done(void){return flipped;}
static bool wifi_usb_module_enable(void){return true;}
static int tuya_ipc_register_status_get(void){return E_IPC_ACTIVEATED;}
static bool device_online_state_get(int device){assert(device==DEVICE_OUTDOOR_1 || device==DEVICE_OUTDOOR_2);return true;}
#define user_data_get() (&settings)
#define btn_data_up_create(...) 0
#define rom_bin_info_get(resource) resource
static bool is_sdcard_insert(void){return card;}
static int media_file_total_get(int type,int filter){(void)filter;return type==FILE_TYPE_SD_PICTURE?photo_count:music_count;}
static int picture_play_parameter_init(void){assert(!busy);++photos;return photo_count;}
static void music_play_parameter_init(void){assert(!busy);++music;custom_music_power=true;}
static struct tm *clock_localtime(const time_t *seconds,struct tm *out){
    (void)seconds;*out=(struct tm){.tm_year=126,.tm_mon=11,.tm_mday=9,.tm_hour=8};return out;
}
#define localtime_r clock_localtime
static bool system_bg_loading(rom_bin_info *i,bool ext){(void)i;(void)ext;assert(!busy);++backgrounds;return true;}
unsigned long long os_get_ms(void){return 1;}
typedef struct queue_s {struct queue_s *prev,*next;} queue_s;
typedef struct {int type;unsigned long arg1,arg2;} event_msg;
typedef struct {void *prev,*next;event_msg msg;} lv_event_info;
enum {OS_EVENT_TYPE_OUTDOOR_CALL,OS_EVENT_TYPE_TUYA,OS_EVENT_TYPE_MOTION_DETECT,
OS_EVENT_TYPE_INTERPHONE,OS_EVENT_TYPE_INDOOR_CMD,OS_EVENT_TYPE_ALARM,
OS_EVENT_TYPE_MECHANICAL_KEY,OS_EVENT_TYPE_MONITOR_BUSY,OS_EVENT_TYPE_OUTDOOR_STATUS,
OS_EVENT_TYPE_MAILBOX};
static queue_s lv_os_event_queue_head={&lv_os_event_queue_head,&lv_os_event_queue_head};
static int lv_os_event_queue_head_mutex;
static lv_event_info node;
static bool queue_empty(queue_s *head){return head->next==head;}
static queue_s *queue_delete_next(queue_s *head){queue_s *out=head->next;head->next=head->prev=head;return out;}
static void lv_os_event_queue_node_del(lv_event_info *node){(void)node;}
static lv_event_info *lv_os_event_queue_node_new(void){
    ++mailbox_event_attempts;
    assert(queue_empty(&lv_os_event_queue_head));
    return drop_mailbox_event?NULL:&node;
}
static void queue_insert(queue_s *node,queue_s *head){head->next=head->prev=node;}
typedef struct {int send_device,arg1;} net_common_pack_info;
static struct mailbox_devices {outdoor_settings *outdoor1,*outdoor2;} mailbox_devices={&settings.door1,&settings.door2};
static struct mailbox_devices *monitor_config_get(void){return &mailbox_devices;}
#define PRINTF_GREEN ""
static bool standby_timer_check(void){return false;}
static int monitor_enter_way_get(void){return 0;}
static bool sdcard_is_scanning(void){return false;}
static bool format_sd_card_status(void){return false;}
static void lv_obj_del_reload(lv_obj_t **obj){if(*obj)lv_obj_del(*obj);*obj=NULL;}
'''
    ignored = "sdcard_event_register alarm_event_register lv_obj_set_style_local_bg_opa fb_video_mode_enable btn_touch_event_listen lv_obj_set_click lv_obj_invalidate standby_bg_display system_bg_fill_color lv_obj_set_style_local_bg_color lv_obj_set_pos lv_obj_set_size set_location monitor_video_mode_close audio_talk_close record_video_stop fb_background_enable system_bg_enable_set motion_detect_event_register custom_music_play_stop audio_play_stop_set monitor_shutdown_poll ak_thread_mutex_lock ak_thread_mutex_unlock"
    ignored += " lv_task_ready lv_label_set_text lv_label_set_text_static lv_obj_set_x lv_obj_set_width lv_label_set_long_mode lv_label_set_align lv_obj_set_style_local_text_font"
    ignored += " monitor_enter_way_set tuya_event_register ak_mem_dma_free lv_disp_set_bg_image outdoor_order_set wait_video_record_finish video_raw_clear"
    for name in ignored.split():
        fixture += "\n#define " + name + "(...) ((void)0)"
    fixture += "\n#define get_outdoor_talk_state(...) false\n#define tuya_monitor_state_get(...) false"
    fixture += "\n#define standby_home_blocked() false"
    handlers = (registrations + "\n" + handler).replace("info_status_callback", "status_listener")
    handlers = handlers.replace("mailbox_status_callback", "mail_listener")
    return "\n".join((fixture, "static void standby_status_disable(void);", clock, mailbox_resource,
                      handlers, renderer, icons, black_screen, shortcuts, hide_widgets,
                      sleep, resume, enter, quit_fn, event, mailbox_push, mailbox_receive)) + r'''
static void reset(void){
    standby_quit();
    standby_media_resume_cancel();
    settings=(typeof(settings)){0};settings.other.screen_saver=1;
    busy=true;pending=false;card=true;custom_music_power=false;fail_timer=false;
    finish_during_enter=mute_during_enter=false;current=&layout_standby;photo_count=music_count=2;
    photos=music=backgrounds=navigations=timer_deletes=slot_count=0;
    standby_task_t=motion_detect_task_t=NULL;
    widget_count=background_moves=0;backlight=true;flipped=false;
    mailbox_event_attempts=mailbox_visibility_writes=0;
    drop_mailbox_event=false;mailbox_fail=MAILBOX_ALLOC_OK;
    for(unsigned i=0;i<sizeof(icon_binds)/sizeof(*icon_binds);i++)icon_binds[i]=0;
}
static void send_event(int type,unsigned long arg1){
    node.msg=(event_msg){type,arg1,0};
    lv_os_event_queue_head.next=lv_os_event_queue_head.prev=(queue_s*)&node;
    lv_os_event_task(NULL);
}
static unsigned mailbox_bindings(void){return icon_binds[ROM_RES_STANDY_MAILBOX1_PNG];}
static void receive_mailbox_count(int count){
    net_common_mailbox_status_func((net_common_pack_info){DEVICE_OUTDOOR_1,count});
    lv_os_event_task(NULL);
}
static void tick_standby_clock(void){
    assert(standby_timer_ptask && standby_timer_ptask->callback && standby_timer_ptask->period==1000);
    standby_timer_ptask->callback(standby_timer_ptask);
}
static unsigned status_bindings(void){
    return icon_binds[ROM_RES_SETTING_WIFI_3_PNG]+icon_binds[ROM_RES_TUYA_REGISTER_PNG]+
           icon_binds[ROM_RES_NO_DOOR1_PNG]+icon_binds[ROM_RES_NO_DOOR2_PNG];
}
static void check_mailbox(void){
    reset();standby_page_enter();
    assert(mail_listener && !mailbox_bindings() && "empty mailbox must defer image binding");
    settings.door1.mailbox_num=1;send_event(OS_EVENT_TYPE_MAILBOX,0);
    lv_obj_t *mailbox=lv_obj_get_child_form_id(&screen,101);
    assert(mailbox && !mailbox->hidden && mailbox_bindings()==1);
    settings.door1.mailbox_num=0;send_event(OS_EVENT_TYPE_MAILBOX,0);assert(mailbox->hidden);
    settings.door1.mailbox_num=2;send_event(OS_EVENT_TYPE_MAILBOX,0);
    assert(!mailbox->hidden && mailbox_bindings()==1);
    standby_quit();assert(!mail_listener);
    reset();settings.door1.mailbox_num=3;standby_page_enter();
    mailbox=lv_obj_get_child_form_id(&screen,101);
    assert(mailbox && !mailbox->hidden && mailbox_bindings()==1 && !flipped);
    puts("PASS standby mailbox lazy binding, initial mail, hide/show and listener teardown");
}
static void check_mailbox_dropped_event(bool clearing){
    reset();standby_page_enter();
    if(clearing)receive_mailbox_count(1);
    unsigned attempts=mailbox_event_attempts;
    drop_mailbox_event=true;
    receive_mailbox_count(clearing?0:1);
    assert(settings.door1.mailbox_num==(clearing?0:1) && mailbox_event_attempts==attempts+1);
    assert(queue_empty(&lv_os_event_queue_head));
    tick_standby_clock();
    lv_obj_t *mailbox=lv_obj_get_child_form_id(&screen,101);
    assert(mailbox && mailbox->hidden==clearing && "clock tick must reconcile a dropped mailbox event");
    unsigned writes=mailbox_visibility_writes;
    unsigned widgets_created=widget_count;
    tick_standby_clock();
    assert(mailbox_visibility_writes==writes && widget_count==widgets_created && mailbox_bindings()==1);
    standby_obj_disable();
    assert(!standby_timer_ptask && !mail_listener && mailbox->hidden);
    drop_mailbox_event=false;
    receive_mailbox_count(2);
    assert(mailbox->hidden && mailbox_bindings()==1);
    puts(clearing?"PASS clock reconciles a missed mailbox clear":"PASS clock reconciles a missed mailbox arrival");
}
static void check_mailbox_retry(int failure){
    reset();standby_page_enter();
    mailbox_fail=failure;
    receive_mailbox_count(1);
    assert(mailbox_fail==MAILBOX_ALLOC_OK && mail_listener && !mailbox_bindings());
    assert(!lv_obj_get_child_form_id(&screen,101) && "failed mailbox creation must remove partial objects");
    tick_standby_clock();
    lv_obj_t *mailbox=lv_obj_get_child_form_id(&screen,101);
    assert(mailbox && !mailbox->hidden && mailbox_bindings()==1 && "clock tick must retry mailbox creation");
    puts("PASS clock retries failed mailbox creation or source binding");
}
/* Normal standby builds status inline. Exercise the deferred path explicitly
 * so a late status image still cannot cover a dialog created before the flip. */
static void create_deferred_widgets(void){
    perf_trace_stamp perf[6];
    standby_task_t=lv_task_create(standby_task,60000,LV_TASK_PRIO_HIGH,NULL);
    standby_clock_widgets_create(true,perf);
}
static void check_standby_modal_layering(bool status){
    reset();
    if(status)create_deferred_widgets();else standby_page_enter();
    /* SD confirmation and formatting windows are root children. */
    lv_obj_t *modal=lv_cont_create(&screen,NULL);
    if(status){
        flipped=true;
        lv_os_event_task(NULL);
    }else{
        receive_mailbox_count(1);
    }
    lv_obj_t *icon=lv_obj_get_child_form_id(&screen,status?100:101);
    assert(icon && icon->layer<modal->layer && "late standby icons must remain below an existing modal");
    unsigned moves=background_moves;
    if(status){
        send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,0);
        send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,1);
    }else{
        receive_mailbox_count(0);
        receive_mailbox_count(1);
    }
    assert(!icon->hidden && background_moves==moves && icon->layer<modal->layer);
    puts(status?"PASS first-flip status stays below an existing modal":"PASS late mailbox icon stays below an existing modal");
}
static void check_status(void){
    reset();settings.wifi.wifi_connect_flag=true;standby_page_enter();
    assert(status_listener && !flipped && status_bindings()==4);
    lv_obj_t *inline_info=lv_obj_get_child_form_id(&screen,100);
    assert(inline_info && !inline_info->hidden);
    standby_quit();assert(inline_info->hidden && !status_listener);
    reset();settings.wifi.wifi_connect_flag=true;create_deferred_widgets();
    assert(status_listener && !status_bindings() && !lv_obj_get_child_form_id(&screen,100) &&
           "deferred status must wait for the first flip");
    send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,0);
    send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,1);
    for(int i=0;i<4;i++)lv_os_event_task(NULL);
    assert(!status_bindings() && !lv_obj_get_child_form_id(&screen,100));
    flipped=true;lv_os_event_task(NULL);
    lv_obj_t *info=lv_obj_get_child_form_id(&screen,100);
    assert(info && !info->hidden && status_bindings()==4);
    lv_os_event_task(NULL);assert(status_bindings()==4);
    send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,0);assert(info->hidden);
    send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,1);assert(!info->hidden && status_bindings()==4);
    standby_black_screen(true);assert(info->hidden && !status_listener && !mail_listener);
    standby_black_screen(false);send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,1);assert(info->hidden);

    reset();settings.wifi.wifi_connect_flag=true;create_deferred_widgets();
    send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,1);send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,0);
    flipped=true;lv_os_event_task(NULL);
    assert(!status_bindings() && !lv_obj_get_child_form_id(&screen,100));
    standby_quit();assert(!lv_obj_get_child_form_id(&screen,100));

    reset();settings.wifi.wifi_connect_flag=true;create_deferred_widgets();
    send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,0);flipped=true;lv_os_event_task(NULL);
    send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,1);assert(status_bindings()==4);

    for(int stop=0;stop<4;stop++){
        reset();settings.wifi.wifi_connect_flag=true;create_deferred_widgets();
        if(stop==0)standby_task(standby_task_t);
        else if(stop==1){
            standby_obj_disable();standby_black_screen(false);
        }else if(stop==2){
            backlight=false;standby_task(standby_task_t);
        }else standby_quit();
        assert(!status_listener && !mail_listener && !lv_obj_get_child_form_id(&screen,100));
        flipped=true;send_event(OS_EVENT_TYPE_OUTDOOR_STATUS,1);
        assert(!status_bindings() && !lv_obj_get_child_form_id(&screen,100));
        reset();create_deferred_widgets();lv_os_event_task(NULL);assert(!status_bindings());
        flipped=true;lv_os_event_task(NULL);assert(status_bindings()==2);
    }

    reset();settings.scene.digital_photo_frame_sw=1;standby_page_enter();
    assert(status_listener && mail_listener && standby_media_resume_t);
    busy=false;standby_media_resume_task(standby_media_resume_t);assert(navigations==1);
    unsigned before_photo=status_bindings();
    standby_quit();widget_count=0;
    standby_page_enter();flipped=true;lv_os_event_task(NULL);
    assert(!status_listener && !mail_listener && status_bindings()==before_photo && !mailbox_bindings());

    reset();current=&layout_home;settings.wifi.wifi_connect_flag=true;
    lv_obj_t *older_child=lv_cont_create(&screen,NULL);
    dev_info_status_callback(0,0);
    info=lv_obj_get_child_form_id(&screen,100);
    assert(info && info->hidden && "shared renderer retains Home/Settings hide handling");
    dev_info_status_callback(1,0);
    assert(!info->hidden && !flipped && status_bindings()==4);
    assert(!background_moves && info->layer>older_child->layer);
    puts("PASS standby inline and deferred status, sleep, preview, reentry and photo restore");
}
static void check_standby_rebuild(void){
    reset();
    settings.door1.mailbox_num=1;
    for(unsigned pass=0;pass<100;pass++){
        weather.condition=pass%2;
        standby_page_enter();
        lv_obj_t *bar=STORTCAT_OBJ[SHORTCUT_CONT].obj;
        assert(bar && bar->alive && !bar->hidden && bar->parent==&screen);
        for(unsigned i=MONITOR_MODULE;i<SHORTCUT_TOTAL;i++){
            lv_obj_t *btn=STORTCAT_OBJ[i].obj;
            assert(btn && btn->parent==bar && btn->alive && !btn->hidden);
        }
        assert(backlight && standby_task_t && standby_timer_ptask);
        assert(standby_clock_cont && !time_obj_group[HOUR_FOUMAT]->hidden && !time_obj_group[MIN_FOUMAT]->hidden);
        assert(!time_obj_group[DATE_FOUMAT]->hidden && time_obj_group[PUNCTUATION]->hidden);
        assert(lv_obj_get_child_form_id(&screen,8)->hidden==!weather.condition);
        assert(status_listener && mail_listener && mailbox_bindings()==pass+1);
        if(pass%3==0)standby_task(standby_task_t); /* screen timeout */
        if(pass%3==1)standby_obj_disable(); /* preview overlay */
        assert(bar->hidden==(pass%3!=2));
        standby_quit();
        assert(!status_listener && !mail_listener && !standby_mailbox && !standby_clock_cont);
        assert(!standby_timer_ptask && !standby_task_t);
        for(unsigned i=0;i<slot_count;i++)assert(!slots[i].callback);
        for(unsigned i=0;i<SHORTCUT_TOTAL;i++)assert(!STORTCAT_OBJ[i].obj);
        for(unsigned i=0;i<sizeof(time_obj_group)/sizeof(*time_obj_group);i++)assert(!time_obj_group[i]);
        /* Model lv_obj_clean(lv_scr_act()) after the page drops its references. */
        for(unsigned i=0;i<widget_count;i++)
            if(widgets[i].alive && widgets[i].parent==&screen)lv_obj_del(&widgets[i]);
        for(unsigned i=0;i<widget_count;i++)assert(!widgets[i].alive);
        widget_count=slot_count=0;
    }
    weather.condition=0;
    puts("PASS 100 standby rebuilds after sleep, preview and normal exit with fresh clock and shortcuts");
}
int main(int argc,char **argv){
    if(argc==2 && !strcmp(argv[1],"mailbox")){check_mailbox();return 0;}
    if(argc==2 && !strcmp(argv[1],"status")){check_status();return 0;}
    if(argc==2 && !strcmp(argv[1],"mailbox-missed-show")){check_mailbox_dropped_event(false);return 0;}
    if(argc==2 && !strcmp(argv[1],"mailbox-missed-hide")){check_mailbox_dropped_event(true);return 0;}
    if(argc==2 && !strcmp(argv[1],"mailbox-retry-container")){check_mailbox_retry(MAILBOX_ALLOC_CONTAINER);return 0;}
    if(argc==2 && !strcmp(argv[1],"mailbox-retry-image")){check_mailbox_retry(MAILBOX_ALLOC_IMAGE);return 0;}
    if(argc==2 && !strcmp(argv[1],"mailbox-retry-bind")){check_mailbox_retry(MAILBOX_ALLOC_BIND);return 0;}
    if(argc==2 && !strcmp(argv[1],"standby-modal-mailbox")){check_standby_modal_layering(false);return 0;}
    if(argc==2 && !strcmp(argv[1],"standby-modal-status")){check_standby_modal_layering(true);return 0;}
    reset();standby_page_enter();assert(!standby_media_resume_t && !navigations);
    for(int saver=0;saver<=1;saver++)for(int mask=0;mask<4;mask++){
        reset();settings.other.screen_saver=saver;
        settings.scene.digital_photo_frame_sw=mask&1;settings.scene.bg_music_sw=mask&2;
        standby_page_enter();assert(!photos&&!music&&!backgrounds);
        lv_task_t *timer=standby_media_resume_t;
        assert((timer!=NULL)==(mask!=0));
        if(!timer)continue;
        standby_media_resume_task(timer);assert(!photos&&!music&&!navigations&&standby_media_resume_t==timer);
        busy=false;standby_media_resume_task(timer);
        assert(!standby_media_resume_t && navigations==!!(mask&1) && music==(!(mask&1)&&!!(mask&2)));
        int before=timer_deletes;standby_media_resume_task(timer);
        assert(timer_deletes==before && music<=1 && navigations<=1);
    }
    for(int blocker=0;blocker<8;blocker++){
        reset();settings.scene.digital_photo_frame_sw=settings.scene.bg_music_sw=1;
        standby_page_enter();lv_task_t *timer=standby_media_resume_t;assert(timer);
        if(blocker==0)card=false;
        if(blocker==1)settings.door1.motion_sensitivity=1;
        if(blocker==2)settings.door2.motion_sensitivity=1;
        if(blocker==3)settings.scene.digital_photo_frame_sw=settings.scene.bg_music_sw=0;
        if(blocker==4)photo_count=music_count=0;
        if(blocker==5)pending=true;
        if(blocker==6)current=&layout_home;
        if(blocker==7){settings.scene.digital_photo_frame_sw=0;settings.other.model=MUTE_PATTERN;}
        busy=false;standby_media_resume_task(timer);
        assert(!standby_media_resume_t&&!photos&&!music&&!navigations);
    }
    reset();settings.scene.digital_photo_frame_sw=settings.scene.bg_music_sw=1;
    photo_count=music_count=0;standby_page_enter();assert(!standby_media_resume_t);
    reset();settings.scene.bg_music_sw=1;settings.other.model=MUTE_PATTERN;
    standby_page_enter();assert(!standby_media_resume_t);
    reset();settings.scene.bg_music_sw=1;finish_during_enter=true;
    standby_page_enter();assert(!busy && !music && standby_media_resume_t);
    standby_media_resume_task(standby_media_resume_t);assert(music==1&&!navigations);
    reset();settings.scene.bg_music_sw=1;standby_page_enter();
    custom_music_power=true;busy=false;standby_media_resume_task(standby_media_resume_t);assert(!music);
    reset();settings.scene.bg_music_sw=1;standby_page_enter();
    standby_quit();assert(!standby_media_resume_t&&!standby_resume_photo&&!standby_resume_music);
    reset();settings.scene.bg_music_sw=1;fail_timer=true;standby_page_enter();
    assert(!standby_media_resume_t&&!standby_resume_photo&&!standby_resume_music&&!music);
    reset();busy=false;settings.scene.bg_music_sw=1;mute_during_enter=true;
    standby_page_enter();assert(!music&&!standby_media_resume_t);
    for(int saver=0;saver<=1;saver++){
        reset();busy=false;settings.other.screen_saver=saver;settings.scene.bg_music_sw=1;
        standby_page_enter();assert(!standby_media_resume_t&&music==1&&backgrounds==!saver);
        reset();busy=false;settings.scene.digital_photo_frame_sw=settings.scene.bg_music_sw=1;
        standby_page_enter();assert(photos==1&&music==1&&!standby_media_resume_t);
    }
    puts("PASS standby: disabled/empty/photo/music/both, gates, cancellation, settings/card changes, duplicate, timer failure");
    check_standby_rebuild();
    check_mailbox();check_status();
    check_mailbox_dropped_event(false);check_mailbox_dropped_event(true);
    for(int failure=MAILBOX_ALLOC_CONTAINER;failure<=MAILBOX_ALLOC_BIND;failure++)check_mailbox_retry(failure);
    check_standby_modal_layering(false);check_standby_modal_layering(true);
}
'''


def clock_fixture():
    source = (ROOT / "src/layout/layout_standby.c").read_text()
    clock = standby_clock_source(source)
    fixture = r'''
#include <assert.h>
#include <stdbool.h>
#include <string.h>
typedef int btn_data;
typedef int lv_font_t;
typedef struct {int x,y,width,high;} Controls_location;
typedef struct {
    void *user_data;
    char text[100];
    int font,font_sets,text_sets,first_numeric_font;
    bool hidden,first_numeric_written,placeholder_styled;
} lv_obj_t;
typedef struct _lv_task_t {void (*callback)(struct _lv_task_t *);int period;bool ready;} lv_task_t;
enum {LV_OBJ_PART_MAIN,LV_STATE_DEFAULT,LV_LABEL_LONG_CROP,LV_LABEL_ALIGN_CENTER,
      LV_TASK_PRIO_LOWEST,MON_CH_DOOR_1,MON_CH_DOOR_2};
#define FONT_SIZE_L(size) (&(lv_font_t){size})
#define btn_data_up_create(...) 0
#define pLAYOUT(...) NULL
#define goto_layout(...) ((void)0)
#define standby_home_blocked() false
#define get_outdoor_talk_state(...) false
#define tuya_monitor_state_get(...) false
#define Debug(...) ((void)0)
static bool backlight_status_get(void){return true;}
static struct {struct {int date_format;} other;} settings;
#define user_data_get() (&settings)
static struct {int condition;} weather;
#define tuya_weather_get() (&weather)
static struct tm now = {.tm_year=126,.tm_mon=10,.tm_mday=7,.tm_hour=8,.tm_min=11};
static lv_obj_t screen,objects[10];
static unsigned object_count;
static lv_task_t timer;
static perf_trace_stamp first_font_set,last_font_set;
static unsigned font_writes;
static lv_obj_t *lv_scr_act(void){return &screen;}
static lv_obj_t *lv_cont_create(lv_obj_t *parent,lv_obj_t *copy){
    (void)parent;(void)copy;assert(object_count<10);return &objects[object_count++];
}
static lv_obj_t *lv_label_create(lv_obj_t *parent,lv_obj_t *copy){
    lv_obj_t *obj=lv_cont_create(parent,NULL);
    strcpy(obj->text,copy?copy->text:"Text");
    obj->font=copy?copy->font:0;
    return obj;
}
static void lv_label_set_text(lv_obj_t *obj,const char *text){
    if (!obj->first_numeric_written && *text>='0' && *text<='9') {
        obj->first_numeric_written=true;
        obj->first_numeric_font=obj->font;
    }
    strcpy(obj->text,text);
    ++obj->text_sets;
}
static void lv_label_set_text_static(lv_obj_t *obj,const char *text){lv_label_set_text(obj,text);}
static void lv_obj_set_style_local_text_font(lv_obj_t *obj,int part,int state,const lv_font_t *font){
    (void)part;(void)state;
    if (!font_writes++) first_font_set=perf_trace_now();
    obj->placeholder_styled |= !strcmp(obj->text,"Text");
    obj->font=*font;
    ++obj->font_sets;
    last_font_set=perf_trace_now();
}
static void lv_obj_set_hidden(lv_obj_t *obj,bool hidden){obj->hidden=hidden;}
static bool lv_obj_get_hidden(lv_obj_t *obj){return obj->hidden;}
static lv_task_t *lv_task_create(void (*callback)(lv_task_t *),int period,int priority,void *user_data){
    (void)priority;(void)user_data;timer=(lv_task_t){.callback=callback,.period=period};return &timer;
}
static void lv_task_ready(lv_task_t *task){task->ready=true;}
static void lv_task_del(lv_task_t *task){assert(task);}
static struct tm *clock_localtime(const time_t *seconds, struct tm *out){(void)seconds;*out=now;return out;}
#define localtime_r clock_localtime
#define time(...) ((time_t)0)
'''
    for name in "dev_info_status_callback standby_status_disable lv_obj_invalidate lv_obj_set_pos lv_obj_set_size btn_touch_event_listen lv_obj_set_x lv_obj_set_width lv_label_set_long_mode lv_label_set_align".split():
        fixture += "\n#define " + name + "(...) ((void)0)"
    return fixture + "\n" + clock + r'''
int main(void){
    standby_time_display_create();
    lv_obj_t *hour=time_obj_group[HOUR_FOUMAT],*minute=time_obj_group[MIN_FOUMAT];
    lv_obj_t *punctuation=time_obj_group[PUNCTUATION],*date=time_obj_group[DATE_FOUMAT];
#ifdef MEIOU_VERSION
    int clock_font=100;assert(date->font==28);
#else
    int clock_font=42;
#endif
    assert(hour->font==clock_font && minute->font==clock_font && punctuation->font==clock_font);
    assert(hour->font_sets==1 && minute->font_sets==1 && punctuation->font_sets==1);
    assert(!strcmp(hour->text,"08") && !strcmp(minute->text,"11") && !strcmp(date->text,"2026-11-07"));
    assert(hour->first_numeric_font==clock_font && minute->first_numeric_font==clock_font &&
           "initial digits must be measured with the final font");
    assert(date->first_numeric_font==date->font);
    assert(!hour->placeholder_styled && !minute->placeholder_styled && !punctuation->placeholder_styled && !date->placeholder_styled);
    assert(perf_trace_us(standby_clock_perf[1].wall_ns,first_font_set.wall_ns)>=0);
    assert(perf_trace_us(last_font_set.wall_ns,standby_clock_perf[2].wall_ns)>=0);
    const char *font_phase[]={"fonts"};
    perf_trace_report("standby clock creation",font_phase,&standby_clock_perf[1],1);
    assert(!strcmp(punctuation->text,":") && punctuation->hidden && timer.period==1000 && timer.ready);
    int punctuation_writes=punctuation->text_sets;
    timer.callback(&timer);assert(!punctuation->hidden);
    timer.callback(&timer);assert(punctuation->hidden);
    assert(punctuation->text_sets==punctuation_writes && punctuation->font_sets==1 &&
           "the clock tick should only toggle colon visibility");
    int hour_writes=hour->text_sets,minute_writes=minute->text_sets,date_writes=date->text_sets;
    ++now.tm_min;timer.callback(&timer);
    assert(hour->text_sets==hour_writes && minute->text_sets==minute_writes+1 && !strcmp(minute->text,"12"));
    ++now.tm_hour;timer.callback(&timer);
    assert(hour->text_sets==hour_writes+1 && minute->text_sets==minute_writes+1 && !strcmp(hour->text,"09"));
    assert(hour->font_sets==1 && minute->font_sets==1 && date->text_sets==date_writes);
    settings.other.date_format=1;timer.callback(&timer);assert(!strcmp(date->text,"11-07-2026"));
    settings.other.date_format=2;timer.callback(&timer);assert(!strcmp(date->text,"07-11-2026"));
    ++now.tm_mon;timer.callback(&timer);assert(!strcmp(date->text,"07-12-2026"));
    ++now.tm_year;timer.callback(&timer);assert(!strcmp(date->text,"07-12-2027"));
    standby_time_display_disable();assert(!standby_timer_ptask);
    standby_time_display_create();assert(!strcmp(time_obj_group[HOUR_FOUMAT]->text,"09"));
    standby_time_display_disable();
    printf("PASS standby clock font %d, colon cadence, changed labels, formats and reentry\n",clock_font);
}
'''


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--sanitize", action="store_true")
    args = parser.parse_args()
    cc = [os.environ.get("HOST_CC", "cc"), "-std=gnu11", "-O1", "-g", "-pthread", "-I" + str(ROOT / "src/include/api")]
    if args.sanitize:
        cc += ["-fsanitize=address,undefined", "-fno-omit-frame-pointer", "-no-pie"]
    with tempfile.TemporaryDirectory(prefix="meiou-exit-ui-") as tmp:
        clock = clock_fixture()
        for name, contents in (("quit", quit_fixture()), ("navigation", navigation_fixture()),
                               ("hangup", hangup_fixture()),
                               ("standby", standby_fixture()), ("clock", clock),
                               ("clock-meiou", "#define MEIOU_VERSION\n" + clock)):
            source = Path(tmp) / (name + ".c")
            binary = Path(tmp) / name
            source.write_text('#include "monitor_exit_trace.h"\n' + contents)
            subprocess.run(cc + [str(source), "-o", str(binary)], check=True)
            subprocess.run([str(binary)], check=True, timeout=5)


if __name__ == "__main__":
    main()
