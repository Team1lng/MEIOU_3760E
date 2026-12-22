/* Exercise the real record UI handlers with the real index and GUI/codec edges. */
#include <errno.h>
#include <limits.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <unistd.h>

#include "../src/include/api/file_api.h"
#undef SD_BASE_PATH
#define SD_BASE_PATH "./sd"
#include "../src/layout/layout_define.h"
#include "../src/api/filelist/record_index.h"

/* Registration is the host boundary; tests call the actual handlers below. */
#undef CREATE_LAYOUT
#define CREATE_LAYOUT(name) layout layout_##name
#undef Debug
#define Debug(...) ((void)0)

#define CHECK(condition) do { \
    if (!(condition)) { \
        fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #condition); \
        exit(1); \
    } \
} while (0)

void test_photo_display(void);
void test_photo_left(void);
void test_photo_right(void);
void test_video_display(void);
void test_video_left(void);
void test_video_right(void);
void test_video_play(void);
void test_photo_enter(void);
void test_video_enter(void);
void test_photo_quit(void);
void test_video_quit(void);

#if defined(TEST_RECORD_PHOTO)

#include "../src/layout/layout_photo.c"

void test_photo_display(void) { media_photo_display(); }
void test_photo_enter(void) { layout_photo_enter(); }
void test_photo_quit(void) { layout_photo_quit(pLAYOUT(file_list)); }
void test_photo_left(void)
{
    lv_obj_t button = {0}, image = {0};
    btn_data data = {.user_data = &image};
    button.user_data = &data;
    media_photo_left_btn_up(&button);
}
void test_photo_right(void)
{
    lv_obj_t button = {0}, image = {0};
    btn_data data = {.user_data = &image};
    button.user_data = &data;
    media_photo_right_btn_up(&button);
}

#elif defined(TEST_RECORD_VIDEO)

#include "../src/layout/layout_video.c"

void test_video_display(void) { (void)media_video_display(); }
void test_video_enter(void) { layout_video_enter(); }
void test_video_quit(void) { layout_video_quit(pLAYOUT(file_list)); }
void test_video_left(void)
{
    lv_obj_t button = {0}, image = {0};
    btn_data data = {.user_data = &image};
    button.user_data = &data;
    media_video_left_btn_up(&button);
}
void test_video_right(void)
{
    lv_obj_t button = {0}, image = {0};
    btn_data data = {.user_data = &image};
    button.user_data = &data;
    media_video_right_btn_up(&button);
}
void test_video_play(void) { media_video_play_btn_up(NULL); }

#else

#include "../src/layout/layout_file_list.c"

enum { HOST_OBJECTS = 1024, HOST_LABEL = 1, HOST_ROW = 2, HOST_PROMPT = 3 };
typedef struct {
    lv_obj_t obj;
    int live;
    int kind;
    unsigned long sequence;
    char text[128];
    lv_color_t color;
} host_object;

static host_object objects[HOST_OBJECTS];
static unsigned long object_sequence;
static const layout *destination;
static int prompt_count, prompt_id, thumbnail_calls, playback_calls;
static char thumbnail_path[MEDIA_PATH_MAX], playback_path[MEDIA_PATH_MAX];
static int page_calls, validate_calls, mark_calls, legacy_calls;
static int page_error, lookup_error, mark_error, thumbnail_error;
static int failed_lookups, delete_busy_calls, delete_result;
static int invalidate_on_validate, clean_on_navigation, layout_returned;
static media_type fixture_type;
static media_info legacy_cache;
static lv_task_t host_task;
layout layout_event;

static host_object *object_data(const lv_obj_t *obj)
{
    CHECK(obj != NULL);
    for (int n = 0; n < HOST_OBJECTS; ++n)
        if (objects[n].live && &objects[n].obj == obj) return &objects[n];
    CHECK(!"unknown GUI object");
    return NULL;
}

static lv_obj_t *object_create(lv_obj_t *parent, int kind)
{
    CHECK(!layout_returned); /* The old layout must stop after a synchronous switch. */
    for (int n = 1; n < HOST_OBJECTS; ++n) {
        if (objects[n].live) continue;
        memset(&objects[n], 0, sizeof(objects[n]));
        objects[n].live = 1;
        objects[n].kind = kind;
        objects[n].sequence = ++object_sequence;
        objects[n].obj.parent = parent;
        objects[n].obj.obj_id = 0xFFFFFF;
        return &objects[n].obj;
    }
    CHECK(!"unbounded GUI allocation");
    return NULL;
}

lv_disp_t *lv_disp_get_default(void) { return NULL; }
lv_obj_t *lv_disp_get_scr_act(lv_disp_t *display)
{ (void)display; return &objects[0].obj; }
lv_obj_t *lv_cont_create(lv_obj_t *parent, const lv_obj_t *copy)
{ (void)copy; return object_create(parent, 0); }
lv_obj_t *lv_img_create(lv_obj_t *parent, const lv_obj_t *copy)
{ (void)copy; return object_create(parent, 0); }
lv_obj_t *lv_label_create(lv_obj_t *parent, const lv_obj_t *copy)
{ (void)copy; return object_create(parent, HOST_LABEL); }
lv_obj_t *lv_list_create(lv_obj_t *parent, const lv_obj_t *copy)
{ (void)copy; return object_create(parent, 0); }
lv_obj_t *lv_btn_create(lv_obj_t *parent, const lv_obj_t *copy)
{ (void)copy; return object_create(parent, 0); }
lv_obj_t *lv_bar_create(lv_obj_t *parent, const lv_obj_t *copy)
{ (void)copy; return object_create(parent, 0); }
lv_obj_t *lv_list_add_btn(lv_obj_t *list, const void *image, const char *text)
{ (void)image; (void)text; return object_create(list, HOST_ROW); }
lv_obj_t *lv_obj_get_child(const lv_obj_t *parent, const lv_obj_t *after)
{
    unsigned long before = after ? object_data(after)->sequence : ULONG_MAX;
    host_object *found = NULL;
    if (!parent) return NULL;
    for (int n = 1; n < HOST_OBJECTS; ++n) {
        host_object *candidate = &objects[n];
        if (candidate->live && candidate->obj.parent == parent &&
            candidate->sequence < before &&
            (!found || candidate->sequence > found->sequence)) found = candidate;
    }
    return found ? &found->obj : NULL;
}
lv_obj_t *lv_obj_get_child_form_id(const lv_obj_t *parent, unsigned int id)
{
    for (lv_obj_t *child = lv_obj_get_child(parent, NULL); child;
         child = lv_obj_get_child(parent, child))
        if (child->obj_id == id) return child;
    return NULL;
}
lv_res_t lv_obj_del(lv_obj_t *obj)
{
    lv_obj_t *child;
    while ((child = lv_obj_get_child(obj, NULL)) != NULL) lv_obj_del(child);
    object_data(obj)->live = 0;
    return LV_RES_INV;
}
void lv_list_clean(lv_obj_t *list)
{
    lv_obj_t *child;
    while ((child = lv_obj_get_child(list, NULL)) != NULL) lv_obj_del(child);
}
void lv_obj_set_id(lv_obj_t *obj, unsigned int id) { CHECK(obj); obj->obj_id = id; }
void lv_obj_set_state(lv_obj_t *obj, lv_state_t state) { CHECK(obj); obj->state = state; }
void lv_obj_set_pos(lv_obj_t *obj, lv_coord_t x, lv_coord_t y)
{ CHECK(obj); obj->coords.x1 = x; obj->coords.y1 = y; }
void lv_obj_set_y(lv_obj_t *obj, lv_coord_t y) { CHECK(obj); obj->coords.y1 = y; }
void lv_obj_set_size(lv_obj_t *obj, lv_coord_t width, lv_coord_t height)
{ CHECK(obj); obj->coords.x2 = obj->coords.x1 + width; obj->coords.y2 = obj->coords.y1 + height; }
void lv_obj_align(lv_obj_t *obj, const lv_obj_t *base, lv_align_t align,
                  lv_coord_t x, lv_coord_t y)
{ CHECK(!layout_returned); CHECK(obj); (void)base; (void)align; (void)x; (void)y; }
void lv_obj_set_click(lv_obj_t *obj, bool enabled) { CHECK(obj); obj->click = enabled; }
void lv_obj_set_hidden(lv_obj_t *obj, bool hidden) { CHECK(obj); obj->hidden = hidden; }
void lv_img_set_src(lv_obj_t *obj, const void *source) { CHECK(obj); (void)source; }
void lv_label_set_text(lv_obj_t *obj, const char *text)
{
    CHECK(text);
    CHECK(strlen(text) < sizeof(object_data(obj)->text));
    strcpy(object_data(obj)->text, text);
}
void lv_label_set_align(lv_obj_t *obj, lv_label_align_t align) { CHECK(obj); (void)align; }
void lv_label_set_long_mode(lv_obj_t *obj, lv_label_long_mode_t mode)
{ CHECK(obj); (void)mode; }
void _lv_obj_set_style_local_color(lv_obj_t *obj, uint8_t part,
                                   lv_style_property_t property, lv_color_t color)
{
    (void)part;
    if ((property & ~LV_STYLE_STATE_MASK) == LV_STYLE_TEXT_COLOR)
        object_data(obj)->color = color;
}
void _lv_obj_set_style_local_int(lv_obj_t *obj, uint8_t part,
                                 lv_style_property_t property, lv_style_int_t value)
{ (void)obj; (void)part; (void)property; (void)value; }
void _lv_obj_set_style_local_opa(lv_obj_t *obj, uint8_t part,
                                 lv_style_property_t property, lv_opa_t value)
{ (void)obj; (void)part; (void)property; (void)value; }
void _lv_obj_set_style_local_ptr(lv_obj_t *obj, uint8_t part,
                                 lv_style_property_t property, const void *value)
{ (void)obj; (void)part; (void)property; (void)value; }
lv_obj_t *lv_page_get_scrollable(const lv_obj_t *page) { return (lv_obj_t *)page; }
void lv_page_set_edge_flash(lv_obj_t *page, bool enabled) { (void)page; (void)enabled; }
bool lv_page_on_edge(lv_obj_t *page, lv_page_edge_t edge) { (void)page; (void)edge; return false; }
void set_location(lv_obj_t *obj, int x, int y, int width, int height)
{ lv_obj_set_pos(obj, x, y); lv_obj_set_size(obj, width, height); }
void btn_touch_event_listen(lv_obj_t *obj) { CHECK(obj); }
char *text_str(enum btn_string_id id)
{
    static char text[STR_TOTAL][24];
    CHECK(id >= 0 && id < STR_TOTAL);
    snprintf(text[id], sizeof(text[id]), "text:%d", id);
    return text[id];
}
bool goto_layout(const layout *next)
{
    destination = next;
    if (clean_on_navigation && next == pLAYOUT(file_list)) {
        lv_list_clean(lv_scr_act()); /* Production goto_layout synchronously frees objects. */
        layout_returned = 1;
    }
    return true;
}
/* Keep the real helper verbatim; the wrapper only observes the returned object. */
#define prompt_window_create actual_prompt_window_create
#include "record_prompt_helper.inc"
#undef prompt_window_create
lv_obj_t *prompt_window_create(char *text, void (*up)(lv_obj_t *obj))
{
    CHECK(text);
    ++prompt_count;
    prompt_id = atoi(text + 5);
    lv_obj_t *overlay = actual_prompt_window_create(text, up);
    object_data(overlay)->kind = HOST_PROMPT;
    return overlay;
}
lv_obj_t *list_window_btn_create(lv_obj_t *parent, int x, int y, int width,
                                int height, btn_data *data, const void *first,
                                const void *second, char *text)
{
    (void)x; (void)y; (void)width; (void)height;
    (void)data; (void)first; (void)second; (void)text;
    return object_create(parent, 0);
}
lv_task_t *lv_task_create(lv_task_cb_t callback, uint32_t period,
                         lv_task_prio_t priority, void *data)
{ (void)callback; (void)period; (void)priority; host_task.user_data = data; return &host_task; }
void lv_task_del(lv_task_t *task) { (void)task; }
void lv_obj_del_reload(lv_obj_t **obj) { if (*obj) lv_obj_del(*obj); *obj = NULL; }
lv_obj_t *msg_window_create(char *text, bool loading)
{ (void)text; (void)loading; return object_create(lv_scr_act(), 0); }
bool media_thumb_device_open(int width, int height) { (void)width; (void)height; return true; }
bool video_decode_wait_thread_status(void) { return false; }
bool monitor_shutdown_busy(void) { return false; } /* The selection fixture starts after cleanup. */
bool is_video_recording(void) { return false; }
bool media_thumb_load(int x, int y, int width, int height, const char *path)
{
    (void)x; (void)y; (void)width; (void)height;
    CHECK(path && path[0] && strlen(path) < sizeof(thumbnail_path));
    strcpy(thumbnail_path, path);
    ++thumbnail_calls;
    return !thumbnail_error && access(path, F_OK) == 0;
}
bool video_play_open(const char *path)
{
    CHECK(path && path[0] && strlen(path) < sizeof(playback_path));
    strcpy(playback_path, path);
    ++playback_calls;
    return access(path, F_OK) == 0;
}
bool video_play_stop(void) { return true; }
bool video_play_pause(void) { return true; }
bool video_play_wait_thread_quit(void) { return true; }
bool media_thumb_wait_thread_quit(void) { return true; }
bool media_thumb_device_close(void) { return true; }
void fb_video_mode_enable(bool enabled) { (void)enabled; }
void screen_force_refresh(void) {}
enum video_play_update video_play_take_update(void) { return VIDEO_PLAY_NO_UPDATE; }
char video_play_get_status(void) { return 0; }
bool video_play_duration_get(int *current, int *total)
{ *current = 0; *total = 1; return true; }
void lv_bar_set_value(lv_obj_t *bar, int16_t value, lv_anim_enable_t animation)
{ (void)bar; (void)value; (void)animation; }
void lv_bar_set_range(lv_obj_t *bar, int16_t minimum, int16_t maximum)
{ (void)bar; (void)minimum; (void)maximum; }
void lv_bar_set_anim_time(lv_obj_t *bar, uint16_t milliseconds)
{ (void)bar; (void)milliseconds; }
lv_anim_value_t lv_anim_path_overshoot(const lv_anim_path_t *path, const lv_anim_t *animation)
{ (void)path; (void)animation; return 0; }
void sdcard_event_register(event_pro_callback callback) { (void)callback; }
void alarm_event_register(event_pro_callback callback) { (void)callback; }
void setting_sdcard_callback(unsigned long first, unsigned long second)
{ (void)first; (void)second; }
lv_obj_t *home_back_btn_create(void (*up)(lv_obj_t *), void (*down)(lv_obj_t *))
{ (void)up; (void)down; return object_create(lv_scr_act(), 0); }
void gui_draw_area_set(const lv_area_t *areas, int count) { (void)areas; (void)count; }
void ak_sleep_ms(const int milliseconds) { (void)milliseconds; }
void forced_scan_media_file(media_type type) { (void)type; }
bool is_sdcard_insert(void) { return true; }

int media_record_count(media_type type, int only_new) { return record_index_count(type, only_new); }
int media_record_read(media_type type, int index, media_record_snapshot *out)
{ return lookup_error ? lookup_error : record_index_read(type, index, out); }
int media_record_page(media_type type, int offset, int capacity,
                       media_record_snapshot *out, int *total)
{
    ++page_calls;
    CHECK(capacity >= 0 && capacity <= 50);
    return page_error ? page_error : record_index_page(type, offset, capacity, out, total);
}
int media_record_validate(const media_record_snapshot *selected, media_record_snapshot *out)
{
    ++validate_calls;
    if (invalidate_on_validate && --invalidate_on_validate == 0) {
        media_info added = selected->info;
        snprintf(added.file_name, sizeof(added.file_name), "20261001_900001.%s",
                 added.file_type == VIDEO_TYPE ? "avi" : "jpg");
        CHECK(record_index_append(added.type, &added, NULL) == 0);
    }
    return lookup_error ? lookup_error : record_index_validate(selected, out);
}
int media_record_step_wrap(const media_record_snapshot *selected, int delta,
                            media_record_snapshot *out)
{ return lookup_error ? lookup_error : record_index_step_wrap(selected, delta, out); }
int media_record_mark_read(const media_record_snapshot *selected, media_record_snapshot *out)
{
    ++mark_calls;
    if (mark_error && mark_error != -EUCLEAN) return mark_error;
    int result = record_index_mark_read(selected, out);
    if (!result && mark_error == -EUCLEAN) { mark_error = -EROFS; return -EUCLEAN; }
    return result;
}
static int delete_record(const media_info *info, int index, void *context)
{ (void)info; (void)index; (void)context; return 0; }
int media_record_delete(const media_record_snapshot *selected)
{ return record_index_remove(selected, delete_record, NULL); }

/* Legacy API is a transient slot, so retaining it across lookups is observable. */
media_info *media_info_get(media_type type, int index)
{
    ++legacy_calls;
    if (page_error || lookup_error) {
        CHECK(++failed_lookups <= 5); /* Fail boundedly instead of an old UI retry loop. */
        return NULL;
    }
    media_record_snapshot snapshot;
    if (record_index_read(type, index, &snapshot)) return NULL;
    legacy_cache = snapshot.info;
    return &legacy_cache;
}
int media_file_total_get(media_type type, char only_new) { return media_record_count(type, only_new); }
int media_file_new_clear(media_type type, int index)
{
    media_record_snapshot snapshot;
    int result = record_index_read(type, index, &snapshot);
    return result ? result : media_record_mark_read(&snapshot, &snapshot);
}
int media_file_delete(media_type type, int index)
{
    media_record_snapshot snapshot;
    int result = record_index_read(type, index, &snapshot);
    return result ? result : media_record_delete(&snapshot);
}
void start_delete_media(enum delete_flag flags) { (void)flags; delete_busy_calls = 0; }
int delete_media_status(void) { CHECK(++delete_busy_calls <= 4); return delete_busy_calls == 1; }
int delete_media_result(void) { return delete_result; }

static const char *directory_for(media_type type)
{ return type == FILE_TYPE_SD_ALARM ? "./sd/alarm_record" : "./sd/call_record"; }

static media_info fixture_info(media_type type, int number, record_file_type kind)
{
    media_info info = {0};
    snprintf(info.file_name, sizeof(info.file_name), "20261001_%06d.%s", number,
             kind == VIDEO_TYPE ? "avi" : kind == TEXT_TYPE ? "txt" : "jpg");
    info.mode = type == FILE_TYPE_SD_ALARM ? REC_MODE_ALARM : REC_MODE_MANUAL;
    info.ch = 1;
    info.is_new = 1;
    info.type = type;
    info.file_type = kind;
    return info;
}

static void fixture_create(media_type type, int count, int mixed)
{
    fixture_type = type;
    char path[MEDIA_PATH_MAX];
    snprintf(path, sizeof(path), "%s/.config", directory_for(type));
    FILE *config = fopen(path, "wb");
    CHECK(config);
    for (int n = 0; n < count; ++n) {
        record_file_type kind = type == FILE_TYPE_SD_ALARM ? TEXT_TYPE :
                                mixed && (n & 1) ? VIDEO_TYPE : PHOTO_TYPE;
        media_info info = fixture_info(type, n, kind);
        CHECK(fwrite(&info, sizeof(info), 1, config) == 1);
        if (count < 1000 || n == 0 || n == count - 1) {
            snprintf(path, sizeof(path), "%s/%s", directory_for(type), info.file_name);
            FILE *media = fopen(path, "wb");
            CHECK(media && fclose(media) == 0);
        }
    }
    CHECK(fclose(config) == 0);
    CHECK(record_index_open(type, directory_for(type)) == 0);
    objects[0].live = 1;
    carr_record_way_set(type);
    data_list_page_create();
    record_play_parameter_init();
}

static lv_obj_t *row_button(int row)
{
    lv_obj_t *button = lv_obj_get_child_form_id(data_list, (unsigned)row);
    CHECK(button && object_data(button)->kind == HOST_ROW);
    return button;
}
static host_object *row_label(int row)
{
    lv_obj_t *container = lv_obj_get_child_form_id(row_button(row), (unsigned)row);
    CHECK(container);
    lv_obj_t *label = lv_obj_get_child_form_id(container, (unsigned)row);
    CHECK(label && object_data(label)->kind == HOST_LABEL);
    return object_data(label);
}
static int row_count(void)
{
    int count = 0;
    for (int n = 1; n < HOST_OBJECTS; ++n)
        count += objects[n].live && objects[n].obj.parent == data_list &&
                 objects[n].kind == HOST_ROW && objects[n].obj.obj_id < 50;
    return count;
}
static int modal_visible(void) { return lv_obj_get_child_form_id(lv_scr_act(), 8888) != NULL; }
static void click_row(int row) { data_list_btn_up(row_button(row)); }
static void close_modal(void) { window_close_btn_up(NULL); }
static void background_delete(int index)
{
    media_record_snapshot snapshot;
    CHECK(record_index_read(fixture_type, index, &snapshot) == 0);
    CHECK(record_index_remove(&snapshot, delete_record, NULL) == 0);
}
static void background_append(int number)
{
    media_info info = fixture_info(fixture_type, number, PHOTO_TYPE);
    CHECK(record_index_append(fixture_type, &info, NULL) == 0);
}
static int media_destination(void) { return destination == pLAYOUT(photo) || destination == pLAYOUT(video); }

static void test_page_order(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 123, 0);
    CHECK(row_count() == 50 && record_total_get() == 123);
    media_info expected = fixture_info(fixture_type, 122, PHOTO_TYPE);
    CHECK(!strcmp(row_label(0)->text, expected.file_name));
    expected = fixture_info(fixture_type, 73, PHOTO_TYPE);
    CHECK(!strcmp(row_label(49)->text, expected.file_name));
    data_list_next_page_flush();
    CHECK(row_count() == 50);
    expected = fixture_info(fixture_type, 72, PHOTO_TYPE);
    CHECK(!strcmp(row_label(0)->text, expected.file_name));
    data_list_next_page_flush();
    CHECK(row_count() == 23);
    expected = fixture_info(fixture_type, 0, PHOTO_TYPE);
    CHECK(!strcmp(row_label(22)->text, expected.file_name));
    CHECK(page_calls == 3 && legacy_calls == 0);
}
static void test_stale_row(int append)
{
    fixture_create(FILE_TYPE_SD_CALL, 3, 0);
    if (append) background_append(3); else background_delete(0);
    click_row(1);
    CHECK(!modal_visible());
    CHECK(!media_destination());
    CHECK(thumbnail_calls == 0 && playback_calls == 0);
}
static void test_stale_open(int remount)
{
    fixture_create(FILE_TYPE_SD_CALL, 3, 0);
    click_row(1);
    CHECK(modal_visible());
    if (remount) {
        CHECK(record_index_close(fixture_type) == 0);
        CHECK(record_index_open(fixture_type, directory_for(fixture_type)) == 0);
    } else background_delete(0);
    destination = NULL;
    window_open_file_btn_up(NULL);
    CHECK(!media_destination());
    CHECK(thumbnail_calls == 0);
}
static void test_stale_delete(int remount)
{
    fixture_create(FILE_TYPE_SD_CALL, 4, 0);
    click_row(1);
    if (remount) {
        CHECK(record_index_close(fixture_type) == 0);
        CHECK(record_index_open(fixture_type, directory_for(fixture_type)) == 0);
    } else background_delete(0);
    int before = record_index_count(fixture_type, 0);
    window_delete_file_btn_up(NULL);
    CHECK(record_index_count(fixture_type, 0) == before);
}
static void test_cache_copy(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 600, 1);
    click_row(1); /* 598 is a photograph. */
    media_record_snapshot ignored;
    for (int n = 0; n < 600; n += 127)
        CHECK(media_record_read(fixture_type, n, &ignored) == 0);
    CHECK(media_info_get(fixture_type, 1) != NULL); /* Evict the legacy API slot. */
    window_open_file_btn_up(NULL);
    CHECK(destination == pLAYOUT(photo));
    test_photo_display();
    media_info expected = fixture_info(fixture_type, 598, PHOTO_TYPE);
    CHECK(strstr(thumbnail_path, expected.file_name));
}
static void test_readonly(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 3, 0);
    mark_error = -EROFS;
    click_row(0);
    window_open_file_btn_up(NULL);
    CHECK(destination == pLAYOUT(photo));
    test_photo_display();
    CHECK(thumbnail_calls == 1 && mark_calls == 1);
    CHECK(record_index_count(fixture_type, 1) == 3);
    test_photo_right();
    media_info expected = fixture_info(fixture_type, 1, PHOTO_TYPE);
    CHECK(thumbnail_calls == 2 && strstr(thumbnail_path, expected.file_name));
    CHECK(record_index_count(fixture_type, 1) == 3);
}
static void test_alarm_mark(int failure)
{
    fixture_create(FILE_TYPE_SD_ALARM, 3, 0);
    mark_error = failure;
    click_row(0);
    if (failure && failure != -EUCLEAN) {
        CHECK(record_index_count(fixture_type, 1) == 3);
        CHECK(row_label(0)->color.full == lv_color_hex(0xff1111).full);
    } else {
        CHECK(record_index_count(fixture_type, 1) == 2);
        CHECK(row_label(0)->color.full == lv_color_hex(0xffffff).full);
        if (failure == -EUCLEAN) CHECK(prompt_count > 0 && prompt_id == STR_FILE_RW_ERROR);
        close_modal();
        click_row(1); /* The UI's own mark must not stale the rest of the page. */
        CHECK(modal_visible());
        CHECK(record_index_count(fixture_type, 1) == (failure ? 2 : 1));
    }
}
static void test_wrapped_navigation(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 4, 1);
    click_row(0);
    window_open_file_btn_up(NULL);
    CHECK(destination == pLAYOUT(video));
    test_video_display();
    test_video_left(); /* Newest -> oldest photograph. */
    CHECK(destination == pLAYOUT(photo));
    test_photo_display();
    media_info expected = fixture_info(fixture_type, 0, PHOTO_TYPE);
    CHECK(strstr(thumbnail_path, expected.file_name));
    test_photo_right(); /* Oldest -> newest video. */
    CHECK(destination == pLAYOUT(video));
    test_video_display();
    expected = fixture_info(fixture_type, 3, VIDEO_TYPE);
    CHECK(strstr(thumbnail_path, expected.file_name));
    test_video_right();
    CHECK(destination == pLAYOUT(photo));
    test_photo_display();
    test_photo_left();
    CHECK(destination == pLAYOUT(video));
}
static void test_navigation_stale(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 4, 1);
    click_row(0);
    window_open_file_btn_up(NULL);
    test_video_display();
    background_append(4);
    destination = NULL;
    test_video_right();
    CHECK(!media_destination());
    CHECK(thumbnail_calls == 1);
}
static void test_last_page(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 51, 0);
    data_list_next_page_flush();
    CHECK(row_count() == 1);
    click_row(0);
    window_delete_file_btn_up(NULL);
    record_play_parameter_init();
    CHECK(record_total_get() == 50 && row_count() == 50);
    CHECK(record_index_get() >= 0 && record_index_get() < 50);
    while (record_index_count(fixture_type, 0)) background_delete(0);
    record_play_parameter_init();
    CHECK(record_total_get() == 0 && row_count() == 0);
    CHECK(record_index_get() == -1);
}
static void test_page_failure(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 3, 0);
    page_error = -EIO;
    file_list_flush();
    CHECK(row_count() == 0);
    CHECK(page_calls <= 4 && failed_lookups == 0);
}
static void test_lookup_failure(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 3, 0);
    click_row(0);
    lookup_error = -EIO;
    destination = NULL;
    window_open_file_btn_up(NULL);
    CHECK(!media_destination());
    CHECK(thumbnail_calls == 0 && prompt_count > 0);
}
static void test_missing_file(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 2, 1);
    click_row(0);
    window_open_file_btn_up(NULL);
    test_video_display();
    CHECK(thumbnail_calls == 1);
    CHECK(unlink(thumbnail_path) == 0);
    test_video_play();
    CHECK(playback_calls == 0 && prompt_count > 0);
}
static void test_display_lookup_failure(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 2, 0);
    click_row(0);
    window_open_file_btn_up(NULL);
    CHECK(destination == pLAYOUT(photo));
    lookup_error = -EIO;
    test_photo_display();
    CHECK(thumbnail_calls == 0 && prompt_count > 0);
}
static void test_thumbnail_failure(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 2, 1);
    click_row(0);
    window_open_file_btn_up(NULL);
    thumbnail_error = 1;
    test_video_display();
    CHECK(thumbnail_calls == 1 && mark_calls == 0);
    CHECK(prompt_count > 0 && prompt_id == STR_FILE_CORRUPTED);
    CHECK(record_index_count(fixture_type, 1) == 2);
}
static void test_full_delete_error(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 2, 0);
    delete_result = -EIO;
    window_delete_all_file_btn_up(NULL);
    CHECK(delete_busy_calls >= 2 && delete_busy_calls <= 4);
    CHECK(prompt_count > 0 && prompt_id == STR_FILE_RW_ERROR);
}
static void test_empty(void)
{
    fixture_create(FILE_TYPE_SD_CALL, 0, 0);
    CHECK(row_count() == 0 && record_total_get() == 0);
    CHECK(record_index_get() == -1);
    data_list_next_page_flush();
    data_list_prev_page_flush();
    CHECK(row_count() == 0 && record_index_get() == -1);
}
static void test_max_pages(void)
{
    fixture_create(FILE_TYPE_SD_CALL, SD_RECORD_MAX, 0);
    for (int page = 0; page < SD_RECORD_MAX / 50; ++page) {
        CHECK(row_count() == 50);
        media_info expected = fixture_info(fixture_type, SD_RECORD_MAX - page * 50 - 1,
                                           PHOTO_TYPE);
        CHECK(!strcmp(row_label(0)->text, expected.file_name));
        expected = fixture_info(fixture_type, SD_RECORD_MAX - (page + 1) * 50,
                                 PHOTO_TYPE);
        CHECK(!strcmp(row_label(49)->text, expected.file_name));
        data_list_next_page_flush();
    }
    CHECK(record_total_get() == SD_RECORD_MAX);
    CHECK(legacy_calls == 0 && page_calls == SD_RECORD_MAX / 50);
}

static void test_metadata_stale(int video)
{
    fixture_create(FILE_TYPE_SD_CALL, 2, 1);
    click_row(video ? 0 : 1);
    window_open_file_btn_up(NULL);
    CHECK(destination == (video ? pLAYOUT(video) : pLAYOUT(photo)));
    lv_list_clean(lv_scr_act());
    clean_on_navigation = 1;
    /* Invalidate after the thumbnail and mark-read, before metadata labels. */
    invalidate_on_validate = 2;
    if (video) test_video_enter(); else test_photo_enter();
    CHECK(layout_returned && destination == pLAYOUT(file_list));
    CHECK(thumbnail_calls == 1);
}

static int prompt_live_count(void)
{
    int count = 0;
    for (int n = 1; n < HOST_OBJECTS; ++n)
        count += objects[n].live && objects[n].kind == HOST_PROMPT;
    return count;
}

static lv_obj_t *latest_prompt(void)
{
    host_object *latest = NULL;
    for (int n = 1; n < HOST_OBJECTS; ++n)
        if (objects[n].live && objects[n].kind == HOST_PROMPT &&
            (!latest || objects[n].sequence > latest->sequence)) latest = &objects[n];
    CHECK(latest);
    return &latest->obj;
}

static void confirm_prompt(lv_obj_t *overlay)
{
    host_object *saved = object_data(overlay);
    unsigned long sequence = saved->sequence;
    lv_obj_t *box = lv_obj_get_child(overlay, NULL);
    lv_obj_t *button = lv_obj_get_child(box, NULL);
    CHECK(button && button->user_data);
    btn_data *handler = button->user_data;
    CHECK(handler->OPS_UP);
    handler->OPS_UP(button);
    CHECK(!saved->live || saved->sequence != sequence);
}

static void create_warning(int kind, int failure)
{
    fixture_create(kind == 1 ? FILE_TYPE_SD_ALARM : FILE_TYPE_SD_CALL, 2, 1);
    if (kind == 0) {
        page_error = failure;
        file_list_flush();
    } else {
        mark_error = failure;
        click_row(kind == 2 ? 1 : 0);
        if (kind > 1) {
            window_open_file_btn_up(NULL);
            if (kind == 3) test_video_display(); else test_photo_display();
        }
    }
}

static void test_dialog_confirm(int kind, int failure)
{
    create_warning(kind, failure);
    CHECK(prompt_live_count() == 1);
    CHECK(prompt_window == NULL); /* The record UI must not adopt the unrelated global. */
    int unread = record_index_count(fixture_type, 1);
    CHECK(unread == (failure == -EUCLEAN ? 1 : 2));
    confirm_prompt(latest_prompt());
    CHECK(prompt_live_count() == 0);
    CHECK(record_index_count(fixture_type, 1) == unread);
    if (kind > 1) {
        mark_error = -EROFS;
        int previous = thumbnail_calls;
        if (kind == 3) test_video_display(); else test_photo_display();
        CHECK(thumbnail_calls == previous + 1 && prompt_live_count() == 0);
    }
}

static int external_confirm_calls;
static void external_prompt_confirm(lv_obj_t *button)
{
    ++external_confirm_calls;
    lv_obj_del(button->parent->parent);
}

static void test_dialog_mixed(void)
{
    create_warning(0, -EIO);
    for (int n = 0; n < 3; ++n) {
        file_list_flush();
        CHECK(prompt_live_count() == 1);
    }
    record_selection_error(-ENOENT);
    CHECK(prompt_live_count() == 1);
    file_list_flush(); /* Replace a return-to-list dialog with a dismiss-only warning. */
    CHECK(prompt_live_count() == 1);
    destination = NULL;
    confirm_prompt(latest_prompt());
    CHECK(prompt_live_count() == 0 && destination == NULL);

    file_list_flush();
    lv_obj_t *owned = latest_prompt();
    lv_obj_t *external = prompt_window_create(text_str(STR_FILE_RW_ERROR), external_prompt_confirm);
    CHECK(prompt_live_count() == 2);
    confirm_prompt(owned); /* Another helper call must not rewrite this button's callback. */
    CHECK(external_confirm_calls == 0 && object_data(external)->live);
    confirm_prompt(external);
    CHECK(external_confirm_calls == 1 && prompt_live_count() == 0);

    file_list_flush();
    record_selection_error(-ENOENT);
    CHECK(prompt_live_count() == 1);
    clean_on_navigation = 1;
    confirm_prompt(latest_prompt());
    CHECK(prompt_live_count() == 0 && destination == pLAYOUT(file_list));
}

static void test_dialog_exit(int kind)
{
    create_warning(kind, -EIO);
    host_object *saved = object_data(latest_prompt());
    if (kind == 2) test_photo_quit();
    else if (kind == 3) test_video_quit();
    else layout_file_list_quit(pLAYOUT(file_list));
    CHECK(!saved->live && prompt_live_count() == 0);
    lv_list_clean(lv_scr_act());
    lv_obj_t *sentinel = NULL;
    for (int n = 1; n < HOST_OBJECTS && sentinel != &saved->obj; ++n)
        sentinel = lv_cont_create(lv_scr_act(), NULL);
    CHECK(sentinel == &saved->obj); /* Reuse the retired overlay's exact address. */
    unsigned long sequence = object_data(sentinel)->sequence;
    data_list_page_create();
    page_error = -EIO;
    file_list_flush();
    CHECK(object_data(sentinel)->sequence == sequence);
    CHECK(prompt_live_count() == 1);
    confirm_prompt(latest_prompt());
    CHECK(object_data(sentinel)->sequence == sequence && prompt_live_count() == 0);
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *name = argv[1];
    if (!strcmp(name, "page-order")) test_page_order();
    else if (!strcmp(name, "row-after-delete")) test_stale_row(0);
    else if (!strcmp(name, "row-after-append")) test_stale_row(1);
    else if (!strcmp(name, "open-after-delete")) test_stale_open(0);
    else if (!strcmp(name, "remount")) test_stale_open(1);
    else if (!strcmp(name, "delete-after-delete")) test_stale_delete(0);
    else if (!strcmp(name, "delete-after-remount")) test_stale_delete(1);
    else if (!strcmp(name, "cache-copy")) test_cache_copy();
    else if (!strcmp(name, "readonly")) test_readonly();
    else if (!strcmp(name, "alarm-readonly")) test_alarm_mark(-EROFS);
    else if (!strcmp(name, "mark-error")) test_alarm_mark(-EIO);
    else if (!strcmp(name, "mark-refresh")) test_alarm_mark(0);
    else if (!strcmp(name, "durability")) test_alarm_mark(-EUCLEAN);
    else if (!strcmp(name, "wrap")) test_wrapped_navigation();
    else if (!strcmp(name, "navigation-stale")) test_navigation_stale();
    else if (!strcmp(name, "last-page")) test_last_page();
    else if (!strcmp(name, "page-failure")) test_page_failure();
    else if (!strcmp(name, "lookup-failure")) test_lookup_failure();
    else if (!strcmp(name, "missing-file")) test_missing_file();
    else if (!strcmp(name, "display-lookup-failure")) test_display_lookup_failure();
    else if (!strcmp(name, "thumbnail-failure")) test_thumbnail_failure();
    else if (!strcmp(name, "full-delete-error")) test_full_delete_error();
    else if (!strcmp(name, "empty")) test_empty();
    else if (!strcmp(name, "max-pages")) test_max_pages();
    else if (!strcmp(name, "photo-metadata-stale")) test_metadata_stale(0);
    else if (!strcmp(name, "video-metadata-stale")) test_metadata_stale(1);
    else if (!strcmp(name, "dialog-page-eio")) test_dialog_confirm(0, -EIO);
    else if (!strcmp(name, "dialog-page-enodev")) test_dialog_confirm(0, -ENODEV);
    else if (!strcmp(name, "dialog-alarm-eio")) test_dialog_confirm(1, -EIO);
    else if (!strcmp(name, "dialog-alarm-euclean")) test_dialog_confirm(1, -EUCLEAN);
    else if (!strcmp(name, "dialog-photo-eio")) test_dialog_confirm(2, -EIO);
    else if (!strcmp(name, "dialog-video-eio")) test_dialog_confirm(3, -EIO);
    else if (!strcmp(name, "dialog-mixed")) test_dialog_mixed();
    else if (!strcmp(name, "dialog-exit-list")) test_dialog_exit(0);
    else if (!strcmp(name, "dialog-exit-photo")) test_dialog_exit(2);
    else if (!strcmp(name, "dialog-exit-video")) test_dialog_exit(3);
    else { fprintf(stderr, "Unknown case: %s\n", name); return 2; }
    CHECK(record_index_close_all() == 0);
    printf("PASS record-selection %s\n", name);
    return 0;
}

#endif
