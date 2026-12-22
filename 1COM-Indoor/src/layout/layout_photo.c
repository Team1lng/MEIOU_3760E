#include "layout_define.h"
#include <errno.h>

extern int record_total_get(void);
extern int record_selected_get(media_record_snapshot *out);
extern int record_selected_path(char *path, size_t capacity, media_record_snapshot *out);
extern int record_selected_step(int delta, media_record_snapshot *out);
extern int record_selected_mark_read(void);
extern void record_selection_error(int result);
extern void record_prompt_show(enum btn_string_id message, bool return_to_list);
extern void record_prompt_clear(void);

static void photo_back_btn_up(lv_obj_t *obj);
static bool media_photo_info_label_display(void);
// static void media_photo_lock_img_display(bool en);

static bool media_photo_display(void)
{
	media_record_snapshot selected;
	char file_path[MEDIA_PATH_MAX];
	int result = record_selected_path(file_path, sizeof(file_path), &selected);
	if (result || selected.info.file_type != PHOTO_TYPE)
	{
		record_selection_error(result ? result : -ENOTSUP);
		return false;
	}
	if (media_thumb_load(0, 0, 1024, 600, file_path) == false)
	{
		record_prompt_show(STR_FILE_CORRUPTED, true);
		return false;
	}

	result = record_selected_mark_read();
	if (result == -ESTALE || result == -ENODEV)
	{
		record_selection_error(result);
		return false;
	}
	/* Read-only media stay viewable; a failed write does not clear unread. */
	if (result && result != -EROFS)
		record_prompt_show(STR_FILE_RW_ERROR, false);
	return true;
}

static void media_photo_btn_state_set(lv_obj_t *obj, lv_state_t state)
{
	btn_data *pdata = (btn_data *)obj->user_data;
	lv_obj_t *children = (lv_obj_t *)pdata->user_data;
	lv_obj_set_state(children, state);
}

static void media_photo_btn_img_transform_set(lv_obj_t *obj)
{
	lv_obj_set_style_local_transform_zoom(obj, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, 256);
	lv_obj_set_style_local_transform_zoom(obj, LV_LABEL_PART_MAIN, LV_STATE_PRESSED, 300);

	lv_obj_set_style_local_transition_prop_1(obj, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, LV_STYLE_TRANSFORM_ZOOM);
	lv_obj_set_style_local_transition_prop_2(obj, LV_LABEL_PART_MAIN, LV_STATE_PRESSED, LV_STYLE_TRANSFORM_ZOOM);

	lv_obj_set_style_local_transition_time(obj, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, 200);
	lv_obj_set_style_local_transition_time(obj, LV_LABEL_PART_MAIN, LV_STATE_PRESSED, 200);

	static lv_anim_path_t path;
	path.cb = lv_anim_path_overshoot,
	path.user_data = NULL;
	lv_obj_set_style_local_transition_path(obj, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, &path);
	lv_obj_set_style_local_transition_path(obj, LV_LABEL_PART_MAIN, LV_STATE_PRESSED, &path);
}

static lv_obj_t *media_photo_btn_create(int x, int y, int w, int h, btn_data *btn_pdata, const void *img_src, bool bg_color)
{
	lv_obj_t *btn = lv_btn_create(lv_scr_act(), NULL);
	lv_obj_set_pos(btn, x, y);
	lv_obj_set_size(btn, w, h);

	if (bg_color == true)
	{
		lv_obj_set_style_local_bg_color(btn, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, LV_COLOR_MAKE(57, 57, 57));
		lv_obj_set_style_local_bg_color(btn, LV_LABEL_PART_MAIN, LV_STATE_PRESSED, LV_COLOR_MAKE(0x4d, 0x7a, 0xFF));

		lv_obj_set_style_local_bg_opa(btn, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_70);
		lv_obj_set_style_local_bg_opa(btn, LV_LABEL_PART_MAIN, LV_STATE_PRESSED, LV_OPA_70);

		lv_obj_set_style_local_radius(btn, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, 45);
		lv_obj_set_style_local_radius(btn, LV_LABEL_PART_MAIN, LV_STATE_PRESSED, 45);
	}
	else
	{
		lv_obj_set_style_local_bg_opa(btn, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_TRANSP);
		lv_obj_set_style_local_bg_opa(btn, LV_LABEL_PART_MAIN, LV_STATE_PRESSED, LV_OPA_TRANSP);
	}

	lv_obj_t *img = lv_img_create(lv_scr_act(), NULL);
	lv_img_set_src(img, img_src);

	media_photo_btn_img_transform_set(img);
	lv_obj_align(img, btn, LV_ALIGN_CENTER, 0, 0);

	btn_pdata->user_data = img;
	btn->user_data = btn_pdata;
	btn_touch_event_listen(btn);

	return btn;
}

/*

static void media_photo_delete_btn_down(lv_obj_t* obj)
{
	media_photo_btn_state_set(obj,LV_STATE_PRESSED);
}




static void media_photo_msgbox_btn_up(lv_obj_t* obj)
{
	unsigned int btn_id = lv_msgbox_get_active_btn(obj);
	if(btn_id  == 1)
	{
		int select_index = record_index_get();
		int total = record_total_get();
		const media_type type = record_file_type_get();
		media_file_delete(type, total - select_index - 1);
		total = media_file_total_get(type, false);
		if(total < 1)
		{
			goto_layout(pLAYOUT(media));
		}
		else
		{
			photo_total_set(total);
			if((select_index) > (total - 1))
			{
				record_index_set(total - 1);
			}
			media_info* info = media_info_get(type, total - select_index - 1);
			if(info->type != FILE_TYPE_SD_MIXED_VIDEO)
			{

				media_photo_info_label_display();
				media_photo_display();
				lv_obj_del(obj);
			}
			else
			{
				goto_layout(pLAYOUT(video));
			}
		}
	}
	else if(btn_id == 0)
	{
		lv_obj_del(obj);
	}
}


static void media_photo_delete_msgbox_create(void)
{
	lv_obj_t* msg_box = lv_msgbox_create(lv_scr_act(), NULL);
	lv_obj_set_id(msg_box, 200);
	lv_obj_set_style_local_bg_color(msg_box,LV_OBJ_PART_MAIN,LV_STATE_DEFAULT,LV_COLOR_MAKE(57,57,57));
	lv_obj_set_style_local_bg_opa(msg_box,LV_LABEL_PART_MAIN,LV_STATE_DEFAULT,LV_OPA_COVER);

	static const char * btns[] ={"Close", "Apple", ""};
	lv_msgbox_set_text(msg_box, "\n\nDelete ?\n\n");
	lv_msgbox_add_btns(msg_box, btns);
	lv_obj_set_size(msg_box, 470,300);

	static btn_data btn_data = btn_data_up_create(media_photo_msgbox_btn_up);
	msg_box->user_data = &btn_data;
	btn_touch_event_listen(msg_box);
	lv_obj_align(msg_box, NULL, LV_ALIGN_CENTER, 0, 0); //Align to the corner

	lv_obj_t* btnmatri_btn = lv_msgbox_get_btnmatrix(msg_box);

	lv_obj_set_style_local_bg_color(btnmatri_btn,LV_BTNMATRIX_PART_BTN,LV_STATE_PRESSED,LV_COLOR_MAKE(0xFF,0,0));
	lv_obj_set_style_local_radius(btnmatri_btn,LV_BTNMATRIX_PART_BTN,LV_STATE_DEFAULT,45);
}



static void media_photo_delete_btn_up(lv_obj_t* obj)
{
	media_photo_btn_state_set(obj,LV_STATE_DEFAULT);

	lv_obj_t* msgbox = lv_obj_get_child_form_id(lv_scr_act(), 200);
	if(msgbox != NULL)
	{
		lv_obj_del(msgbox);
	}
	else
	{
		media_photo_delete_msgbox_create();
	}
}

static void media_photo_delete_btn_create(void)
{
	static btn_data btn_data  = btn_data_create(media_photo_delete_btn_down, media_photo_delete_btn_up, NULL);
	rom_bin_info info = rom_bin_info_get(ROM_RES_MEDIA_DELETE_PNG);
	media_photo_btn_create(917,25,60,60,&btn_data,&info,true);
}

*/

static void media_photo_left_btn_down(lv_obj_t *obj)
{
	media_photo_btn_state_set(obj, LV_STATE_PRESSED);
}

static void media_photo_step(int delta)
{
	media_record_snapshot selected;
	int result = record_selected_step(delta, &selected);
	if (result)
	{
		record_selection_error(result);
		return;
	}
	if (selected.info.file_type == PHOTO_TYPE)
	{
		if (media_photo_display())
			media_photo_info_label_display();
	}
	else if (selected.info.file_type == VIDEO_TYPE)
		goto_layout(pLAYOUT(video));
	else
		record_selection_error(-ENOTSUP);
}

static void media_photo_left_btn_up(lv_obj_t *obj)
{
	media_photo_btn_state_set(obj, LV_STATE_DEFAULT);
	media_photo_step(1); /* Left is newer in the displayed reverse order. */
}

static void media_photo_left_btn_create(void)
{
	int total = record_total_get();
	if (total < 2)
	{
		return;
	}

	static btn_data btn_data = btn_data_create(media_photo_left_btn_down, media_photo_left_btn_up, NULL);
	rom_bin_info info = rom_bin_info_get(ROM_RES_MEDIA_PAGE_LEFT_PNG);
	media_photo_btn_create(0, 260, 80, 80, &btn_data, &info, false);
}

static void media_photo_right_btn_down(lv_obj_t *obj)
{
	media_photo_btn_state_set(obj, LV_STATE_PRESSED);
}

static void media_photo_right_btn_up(lv_obj_t *obj)
{
	media_photo_btn_state_set(obj, LV_STATE_DEFAULT);
	media_photo_step(-1);
}

static void media_photo_right_btn_create(void)
{
	int total = record_total_get();
	if (total < 2)
	{
		return;
	}

	static btn_data btn_data = btn_data_create(media_photo_right_btn_down, media_photo_right_btn_up, NULL);
	rom_bin_info info = rom_bin_info_get(ROM_RES_MEDIA_PAGE_RIGHT_PNG);
	media_photo_btn_create(944, 260, 80, 80, &btn_data, &info, false);
}

static bool media_photo_info_label_display(void)
{
	lv_obj_t *parent = lv_obj_get_child_form_id(lv_scr_act(), 0);
	if (parent != NULL)
	{
		media_record_snapshot selected;
		int result = record_selected_get(&selected);
		if (result)
		{
			record_selection_error(result);
			return false;
		}
		const media_info *info = &selected.info;

		lv_obj_t *label_channel = lv_obj_get_child_form_id(parent, 0);
		if (label_channel != NULL)
		{
			lv_label_set_text(label_channel, info->ch == MON_CH_DOOR_1 ? text_str(STR_DOOR1) : info->ch == MON_CH_DOOR_2 ? text_str(STR_DOOR2)
																						   : info->ch == MON_CH_CCTV_1	 ? text_str(STR_CAMERA1)
																														 : text_str(STR_CAMERA2));
		}

		lv_obj_t *label_time = lv_obj_get_child_form_id(parent, 1);
		if (label_time != NULL)
		{
			char str[128];
			if (strlen(info->file_name) >= 15)
				snprintf(str, sizeof(str), "%.4s-%.2s-%.2s  %.2s:%.2s:%.2s", info->file_name,
					info->file_name + 4, info->file_name + 6, info->file_name + 9,
					info->file_name + 11, info->file_name + 13);
			else
				snprintf(str, sizeof(str), "%s", info->file_name);
			lv_label_set_text(label_time, str);
		}
	}
	return true;
}

static bool media_photo_info_label_create(void)
{
	lv_obj_t *obj = lv_cont_create(lv_scr_act(), NULL);
	lv_obj_set_id(obj, 0);
	lv_obj_set_pos(obj, 38, 500);
	lv_obj_set_size(obj, 400, 70);

	lv_obj_t *label_channel = lv_label_create(obj, NULL);
	lv_obj_set_id(label_channel, 0);
	lv_obj_t *label_time = lv_label_create(obj, NULL);
	lv_obj_set_id(label_time, 1);
	if (!media_photo_info_label_display())
		return false;

	lv_obj_align(label_channel, obj, LV_ALIGN_IN_TOP_LEFT, 0, 0);
	lv_obj_align(label_time, obj, LV_ALIGN_IN_BOTTOM_LEFT, 0, 0);
	return true;
}

// static void media_photo_lock_img_display(bool en)
// {
// 	lv_obj_t* obj = lv_obj_get_child_form_id(lv_scr_act(),1);
// 	if(obj != NULL)
// 	{
// 		lv_obj_set_hidden(obj, en?false:true);
// 	}

// }

static void media_photo_lock_img_create(void)
{
	lv_obj_t *obj = lv_img_create(lv_scr_act(), NULL);
	lv_obj_set_id(obj, 1);
	lv_obj_set_pos(obj, 499, 30);
	lv_obj_set_size(obj, 27, 32);

	rom_bin_info info = rom_bin_info_get(ROM_RES_THUMB_LOCK_PNG);
	lv_img_set_src(obj, &info);
	lv_obj_set_hidden(obj, true);
}

static void photo_back_btn_up(lv_obj_t *obj)
{
	goto_layout(pLAYOUT(file_list));
}

static void file_list_sdcard_callback(unsigned long arg1, unsigned long arg2)
{
	// printf("%s ==========================>>%d\n\r",__func__,curr_insert_state);
	goto_layout(pLAYOUT(file_list));
	setting_sdcard_callback(arg1, arg2);
}

static void LAYOUT_ENETER_FUNC(photo)
{

	Debug("++++++++++++++++++++++++++++++++++>\n");
	media_photo_lock_img_create();

	// media_photo_delete_btn_create();

	sdcard_event_register(file_list_sdcard_callback);
	if (!media_photo_display())
		return;

	media_photo_left_btn_create();

	media_photo_right_btn_create();

	if (!media_photo_info_label_create())
		return;

	home_back_btn_create(photo_back_btn_up, NULL);
}

static void LAYOUT_QUIT_FUNC(photo)
{
	record_prompt_clear();
	if ((layout *)target_layout != &layout_file_list && (layout *)target_layout != &layout_video)
	{
		video_play_stop();
		extern bool video_play_wait_thread_quit(void);
		video_play_wait_thread_quit();
		media_thumb_device_close();
		extern bool media_thumb_wait_thread_quit(void);
		media_thumb_wait_thread_quit();
	}
}

CREATE_LAYOUT(photo);
