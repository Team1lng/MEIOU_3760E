#include "layout_define.h"
#include "ak_drv_wdt.h"
#include "monitor_exit_trace.h"
static void motion_detect_func(unsigned long arg1, unsigned long arg2);
static void monitor_video_mode_close(void);
static void motion_2_head_create(void);
static void standby_obj_disable(void);
static void motion_channel_label_display(void);
static void custom_music_play_stop(void);
static void standby_shortcuts_hide(void);
static void standby_status_disable(void);
extern void gui_raw_clear(void);

bool motion_record_mode_temp = false;
extern bool wifi_control;
static int picture_total;
static int music_total;

static unsigned char *picture_data = NULL;
static int cur_picture_index = 0;
static media_type picture_file_type = FILE_TYPE_SD_PICTURE;
static int cur_music_index = 0;
static media_type music_file_type = FILE_TYPE_SD_MUSIC;

static lv_task_t *digital_picture_ptask = NULL;
static lv_obj_t *back_btn = NULL;
#ifdef MEIOU_VERSION
#define MOTION_DELECT_INTERVAL 30000
#else
#define MOTION_DELECT_INTERVAL 10000
#endif

#define SHORTCUT_KEY_WIDTH 87
#define SHORTCUT_KEY_NUM (SHORTCUT_TOTAL - 1)
#define SHORTCUT_KEY_OFFSET (SHORTCUT_KEY_NUM == 2	 ? 410 \
							 : SHORTCUT_KEY_NUM == 4 ? 258 \
							 : SHORTCUT_KEY_NUM == 5 ? 185 \
							 : SHORTCUT_KEY_NUM == 6 ? 111 \
													 : 134)
#define SHORTCUT_KEY_INTERVAL (1024 - (SHORTCUT_KEY_OFFSET * 2 + SHORTCUT_KEY_NUM * SHORTCUT_KEY_WIDTH)) / (SHORTCUT_KEY_NUM - 1)
#define SHORTCUT_KEY_X(x) SHORTCUT_KEY_OFFSET + ((SHORTCUT_KEY_INTERVAL + SHORTCUT_KEY_WIDTH) * (x - 1))

typedef enum
{
	SHORTCUT_CONT,
	MONITOR_MODULE,
	CALL_MODULE,
	MESSAGE_MODULE,
	MOTION_MODULE,
#if defined(ALARM_MODULE_ENABLE)
	ALARM_MODULE,
#endif

#ifndef PUBLIC_VERSION
	OUTDOOR1_LOCK_MODULE,
	OUTDOOR2_LOCK_MODULE,
#endif
	SHORTCUT_TOTAL,
} standby_shortcut;

typedef enum
{
	WEATHER_MODULE = 8,
	WEATHER_TEMP,
	WEATHER_CONDITION,
	WEATHER_TEMPRANG,
	WEATHER_ICON,
	BLACK_SCREEN,
	TOTAL_MODULE
} standby_module_list;

USER_OBJ_DECLARATION(STORTCAT_OBJ, SHORTCUT_TOTAL);

static rom_bin_info info_monitor = rom_bin_info_get(ROM_RES_MONITOR_MONITOR_UNFOCUS_PNG);
static rom_bin_info info1_monitor = rom_bin_info_get(ROM_RES_MONITOR_MONITOR_FOCUS_PNG);
// static rom_bin_info info_intercam = rom_bin_info_get(ROM_RES_STANDY_TRANSFER_UNFOCUS_PNG);
// static rom_bin_info info1_intercam = rom_bin_info_get(ROM_RES_STANDY_TRANSFER_FOCUS_PNG);

static rom_bin_info info_call = rom_bin_info_get(ROM_RES_STANDY_CALL_UNFOCUS_PNG);
static rom_bin_info info1_call = rom_bin_info_get(ROM_RES_STANDY_CALL_FOCUS_PNG);

static rom_bin_info info_msg = rom_bin_info_get(ROM_RES_STANDY_MESSAGE_UNFOCUS_PNG);
static rom_bin_info info1_msg = rom_bin_info_get(ROM_RES_STANDY_MESSAGE_FOCUS_PNG);
static rom_bin_info info_motion = rom_bin_info_get(ROM_RES_STANDY_MOTION_UNFOCUS_PNG);
static rom_bin_info info1_motion = rom_bin_info_get(ROM_RES_STANDY_MOTION_FOCUS_PNG);

#if defined(ALARM_MODULE_ENABLE)
static rom_bin_info info_alarm = rom_bin_info_get(ROM_RES_STANDY_ALARM_UNFOCUS_PNG);
static rom_bin_info info1_alarm = rom_bin_info_get(ROM_RES_STANDY_ALARM_FOCUS_PNG);
#endif

#ifndef PUBLIC_VERSION
static rom_bin_info info_lock = rom_bin_info_get(ROM_RES_MONITOR_LOCK_UNFOCUS_PNG);
static rom_bin_info info1_lock = rom_bin_info_get(ROM_RES_MONITOR_LOCK_FOCUS_PNG);
static rom_bin_info info_gate1 = rom_bin_info_get(ROM_RES_STANDY_INDOOR_LOCK_UNFOCUS_PNG);
static rom_bin_info info1_gate1 = rom_bin_info_get(ROM_RES_STANDY_INDOOR_LOCK_FOCUS_PNG);
#endif

#ifdef MAILBOX_MODULE_EN
static rom_bin_info info_mailbox = rom_bin_info_get(ROM_RES_STANDY_MAILBOX1_PNG);
#endif

/* R36: keep standby clock/icon resources warm while the monitor page is
 * active, so a long monitor stay does not leave them cold for exit. */
void standby_resource_prewarm(void)
{
	static const uint32_t clock_glyphs[] = {
		'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', ':', 0
	};
	static const uint32_t date_glyphs[] = {
		'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '-', '/', 0
	};
	static const uint32_t weather_glyphs[] = {
		'0', '1', '2', '3', '4', '5', '6', '7', '8', '9', '-', ' ', '~', 0x2103, 0
	};
	const lv_font_t *fonts[] = {FONT_SIZE_L(100), FONT_SIZE_L(28), FONT_SIZE_L(60)};
	const uint32_t *sets[] = {clock_glyphs, date_glyphs, weather_glyphs};
	for (unsigned i = 0; i < sizeof(fonts) / sizeof(fonts[0]); ++i) {
		const lv_font_t *font = fonts[i];
		if (!font)
			continue;
		for (const uint32_t *ch = sets[i]; *ch; ++ch) {
			lv_font_glyph_dsc_t glyph;
			(void)lv_font_get_glyph_dsc(font, &glyph, *ch, 0);
		}
	}

	static rom_bin_info tip = rom_bin_info_get(ROM_RES_STANDY_TIP_PNG);
	static rom_bin_info door1 = rom_bin_info_get(ROM_RES_NO_DOOR1_PNG);
	static rom_bin_info door2 = rom_bin_info_get(ROM_RES_NO_DOOR2_PNG);
	static rom_bin_info tuya = rom_bin_info_get(ROM_RES_TUYA_REGISTER_PNG);
	static rom_bin_info wifi = rom_bin_info_get(ROM_RES_SETTING_WIFI_3_PNG);
	const rom_bin_info *images[] = {
		&info_monitor, &info1_monitor,
		&info_call, &info1_call,
		&info_msg, &info1_msg,
		&info_motion, &info1_motion,
		&tip, &door1, &door2, &tuya, &wifi,
#ifdef MAILBOX_MODULE_EN
		&info_mailbox,
#endif
	};
	lv_draw_img_dsc_t img_dsc;
	lv_draw_img_dsc_init(&img_dsc);
	for (unsigned i = 0; i < sizeof(images) / sizeof(images[0]); ++i) {
#if !LV_MEM_CUSTOM && LV_USE_ASSERT_MEM
		lv_mem_monitor_t memory;
		lv_mem_monitor(&memory);
		if (memory.free_biggest_size < sizeof(rom_bin_info))
			break;
#endif
		(void)_lv_img_cache_open(images[i], img_dsc.recolor);
	}
}

extern void carr_record_way_set(media_type way);

extern bool backlight_status_get(void);

static lv_task_t *standby_task_t = NULL;
static void standby_task(lv_task_t *task_t);
static void gui_draw_area_set_2();
static void standby_click_up(lv_obj_t *obj);
extern void send_monitor_talk_cmd(bool talk_en);
extern void send_monitor_hang_cmd(void);
extern void tuya_event_extern_proc(unsigned long arg1, unsigned long arg2);

void standby_black_screen(bool black)
{
	lv_obj_t *black_screen_obj = NULL;
	if (black)
	{
		standby_status_disable();
		if (lv_obj_get_child_form_id(lv_scr_act(), BLACK_SCREEN) == NULL)
		{
			Debug("!!!!!!!!!!!\n\n");
			black_screen_obj = lv_cont_create(lv_scr_act(), NULL);
			set_location(black_screen_obj, 0, 0, 1024, 600);
			lv_obj_set_id(black_screen_obj, BLACK_SCREEN);
			static btn_data btn_data = btn_data_up_create(standby_click_up);
			black_screen_obj->user_data = &btn_data;
			btn_touch_event_listen(black_screen_obj);
			lv_obj_set_click(black_screen_obj, true);
			lv_obj_set_style_local_bg_opa(black_screen_obj, LV_CONT_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_100);
			lv_obj_set_style_local_bg_color(black_screen_obj, LV_CONT_PART_MAIN, LV_STATE_DEFAULT, lv_color_hex(0x0));
		}
	}
	else
	{
		if ((black_screen_obj = lv_obj_get_child_form_id(lv_scr_act(), BLACK_SCREEN)))
		{
			Debug("!!!!!!!!!!!\n\n");
			lv_obj_del(black_screen_obj);
		}
	}
	backlight_open(!black, false, user_data_get()->other.brightness);
}

void standby_bg_display(void)
{
	// system_bg_fill_color(0xff002538,0,0,1024,600);
	lv_disp_set_bg_opa(lv_disp_get_default(), LV_OPA_COVER);
	lv_disp_set_bg_color(lv_disp_get_default(), lv_color_hex(0xFF1E1E1E));
}
void standby_bg_disable(void)
{
	// system_bg_fill_color(0xff002538,0,0,1024,600);
	lv_disp_set_bg_opa(lv_disp_get_default(), LV_OPA_TRANSP);
}

void tuya_event_motion_proc(unsigned long arg1, unsigned long arg2)
{
	static bool is_tuya_talking = false;
	tuya_event ev = (tuya_event)arg1;
	Debug("tuya_event_motion_proc ====================+>>>>%d\n\n\n", ev);
	switch (ev)
	{
	/*切换监控*/
	case TUYA_EVENT_MONITOR_SWAP:
	{
		Debug("TUYA_EVENT_MONITOR_SWAP ====================+>>>>\n\n\n");
		extern void tuya_switch_camera(char channel);
		tuya_switch_camera(arg2);
		motion_channel_label_display();
		// monitor_channel_label_display();			  //通道的文本显示
		break;
	}

		/*开锁*/
	case TUYA_EVENT_OPEN_LOCK:
	{
		// Debug("=======>>AAAAAAAAAAAAAAAAAAAAAAAAAAAAAAAA\n\n\n");
		printf("%s,%d,TUYA_EVENT_OPEN_LOCK\n", __func__, __LINE__);
		MONITOR_CH ch = monitor_channel_get();
		if (ch == MON_CH_DOOR_1)
		{
			tuya_unlock_start();
		}
		else if (ch == MON_CH_DOOR_2)
		{

#ifdef PUBLIC_VERSION
#if defined(MEIOU_VERSION)
			tuya_unlock_start();
#else
			if (user_data_get()->tuya_info.lock_id == false)
				tuya_unlock_start();
			else
				tuya_ungate1_start();
#endif
#else
			tuya_unlock_start();
#endif
		}
		break;
	}

	/* 开锁2*/
	case TUYA_EVENT_OPEN_GATE1:
	{

#if defined(PUBLIC_VERSION)
		if (user_data_get()->tuya_info.lock_id == false)
		{
			tuya_ungate1_start();
		}
		else
		{
			tuya_ungate2_start();
		}
#else
		tuya_ungate1_start();
#endif
		break;
	}
	case TUYA_EVENT_OPEN_GATE2:
	{
		tuya_ungate2_start();
		break;
	}
		/*通话*/
	case TUYA_EVENT_TALK:
		if (arg2 == true)
		{
			MONITOR_CH monitor_ch = monitor_channel_get();
			network_device devcie = monitor_ch == MON_CH_DOOR_1 ? DEVICE_OUTDOOR_1 : DEVICE_OUTDOOR_2;
			audio_talk_ctrl ctrl = {{devcie}, (OPERATION_OPTION(AUDIO_SEND_EN) | OPERATION_OPTION(AUDIO_RECEIVE_EN)), AI_AO_C, true, false, monitor_ch == MON_CH_DOOR_1 ? user_data_get()->door1.talk_volume * VOLUME_INTERVAL + VOLUME_MIN : user_data_get()->door2.talk_volume * VOLUME_INTERVAL + VOLUME_MIN};
			audio_talk_open(ctrl);
			send_monitor_talk_cmd(true);
			is_tuya_talking = true;
		}
		// else
		// {
		// 	send_monitor_talk_cmd(false);
		// 	is_talking = false;
		// 	is_tuya_talking = false;
		// }
		break;
		/*进入监控*/
	case TUYA_EVENT_MONITOR_ENTER:
		record_video_stop(true);
		gui_draw_area_set_2();
		if (user_data_get()->other.MD_preview == false)
		{
			if (user_data_get()->other.screen_saver)
				standby_obj_disable();

			motion_2_head_create(); // 画UI
			standby_black_screen(false);//backlight_open(true, false, user_data_get()->other.brightness);
			lv_obj_set_click(lv_scr_act(), false);
		}
		tuya_channel_valid_report();
		monitor_enter_way_set(MONITOR_ENTER_TUYA);
		// send_monitor_talk_cmd(true);
		if (back_btn != NULL)
		{
			lv_obj_set_hidden(back_btn, true);
		}
		fb_background_enable(false);
		break;
		/*退出监控*/
	case TUYA_EVENT_MONITOR_QUIT:
	{

		fb_video_mode_enable(is_fb_video_mode_enable());
		send_monitor_hang_cmd();
		monitor_channel_set(MON_CH_NONE);
		monitor_enter_way_set(MONITOR_ENTER_NONE);
		tuya_event_register(tuya_event_extern_proc); // 涂鸦

		if (is_tuya_talking)
		{
			// send_monitor_talk_cmd(false);
			is_tuya_talking = false;
		}

		goto_layout(pLAYOUT(standby));
	}
	break;
	/* 截屏 */
	case TUYA_EVENT_SCREENSHOT:
	{
		extern int tuya_dp_236_response_screenshot(BOOL_T state);
		extern void screen_capture();
		screen_capture();
		tuya_dp_236_response_screenshot(false);
	}
	break;
	/* 氛围灯 */
	case TUYA_EVENT_ATMOSPHERE:
	{
		bool en = (bool)arg2;
		atmosphere_ctrl(en);
	}
	break;
	/*MQTT 掉线*/
	case TUYA_EVENT_MQTT_OFFLINE:
	{
		if (Wlan0UsesRtl8188())
			wifi_recover(true);
	}
	break;
	default:
		/*Don't do anything*/
		break;
	}
	return;
}

#ifdef MEIOU_VERSION
/*************************************************************************
 * @brief  天气小组件-屏蔽
 * @date   2022-12-15 10:16
 * @author link
 **************************************************************************/
void standby_weather_widgets_hidden(bool hidden)
{
	lv_obj_t *w_obj = lv_obj_get_child_form_id(lv_scr_act(), WEATHER_MODULE);
	if (w_obj != NULL)
		lv_obj_set_hidden(w_obj, hidden);
}

/*************************************************************************
 * @brief  天气小组件
 * @date   2022-12-15 10:16
 * @author xiaole
 **************************************************************************/
static void standby_clock_cont_layout(void);
void home_time_date_weather_widgets_refresh(void);
void standby_weather_widgets_create(void)
{

	lv_obj_t *cont = lv_cont_create(lv_scr_act(), NULL);
	lv_obj_set_style_local_pad_top(cont, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, 12);
	lv_obj_set_style_local_pad_left(cont, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, 24);
	lv_obj_set_style_local_pad_right(cont, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, 24);
	lv_obj_set_style_local_pad_bottom(cont, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, 12);
	lv_obj_set_id(cont, WEATHER_MODULE);
	lv_obj_set_size(cont, 320, 200);
	lv_obj_align(cont, NULL, LV_ALIGN_CENTER, 180, -50);
	lv_obj_set_hidden(cont, true);
	lv_obj_set_click(cont, false);

	// lv_obj_set_style_local_bg_opa(cont, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_10);
	// lv_obj_set_style_local_bg_color(cont, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, lv_color_hex(0xFFFFFF));

	lv_obj_t *line = lv_obj_create(cont, NULL);
	lv_obj_set_size(line, 2, 180);
	lv_obj_align(line, cont, LV_ALIGN_IN_LEFT_MID, 0, 0);
	lv_obj_set_click(line, false);
	lv_obj_set_style_local_bg_opa(line, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_100);
	lv_obj_set_style_local_bg_color(line, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, lv_color_hex(0xFFFFFF));

	/* 温度 */
	lv_obj_t *temp = lv_label_create(cont, NULL);
	lv_obj_set_id(temp, WEATHER_TEMP);
	lv_label_set_align(temp, LV_LABEL_ALIGN_LEFT);
	lv_label_set_long_mode(temp, LV_LABEL_LONG_EXPAND);
	lv_obj_set_style_local_text_font(temp, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, FONT_SIZE_L(60));
	lv_label_set_text_fmt(temp, "%d℃", tuya_weather_get()->temp);
	lv_obj_align(temp, cont, LV_ALIGN_IN_LEFT_MID, 20, -40);

	/* 天气状况 */
	lv_obj_t *condition = lv_label_create(cont, NULL);
	lv_obj_set_id(condition, WEATHER_CONDITION);
	lv_label_set_align(condition, LV_LABEL_ALIGN_LEFT);
	lv_label_set_long_mode(condition, LV_LABEL_LONG_EXPAND);
	lv_obj_set_style_local_text_font(condition, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, FONT_SIZE(28));
	lv_obj_align(condition, temp, LV_ALIGN_OUT_BOTTOM_LEFT, 4, 5);
	lv_obj_set_auto_realign(condition, true);

	/* 最高&最低 */
	lv_obj_t *tempRang = lv_label_create(cont, NULL);
	lv_obj_set_id(tempRang, WEATHER_TEMPRANG);
	lv_label_set_align(tempRang, LV_LABEL_ALIGN_LEFT);
	lv_label_set_long_mode(tempRang, LV_LABEL_LONG_EXPAND);
	lv_obj_set_style_local_text_font(tempRang, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, FONT_SIZE(28));
	lv_obj_align(tempRang, condition, LV_ALIGN_OUT_BOTTOM_LEFT, 2, 5);
	lv_obj_set_auto_realign(tempRang, true);

	/* 图标 */
	lv_obj_t *obj = lv_obj_create(cont, NULL);
	lv_obj_set_id(obj, WEATHER_ICON);
	lv_obj_set_size(obj, 120, 120);
	lv_obj_align(obj, cont, LV_ALIGN_IN_TOP_RIGHT, 0, 0);

	// lv_obj_set_style_local_bg_opa(obj, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_10);
	// lv_obj_set_style_local_bg_color(obj, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, lv_color_hex(0xFFFFFF));

	// LOG_WHITE("weather condition:%d\n", tuya_weather_get()->condition);
	if (tuya_weather_get()->condition != 0)
	{
		home_time_date_weather_widgets_refresh();
	}
}

/*************************************************************************
 * @brief  刷新时间和天气的显示
 * @date   2022-12-17 10:06
 * @author xiaole
 **************************************************************************/
void home_time_date_weather_widgets_refresh(void)
{
	standby_clock_cont_layout();
	if (tuya_weather_get()->condition == 0)
	{
		return;
	}

	// lv_obj_t *t_obj  = xl_obj_find_by_id(HOME_TIME_DATE_CONT);
	// lv_obj_t *t_date = xl_obj_find_by_id(HOME_DATE_LABEL_ID);
	lv_obj_t *w_obj = lv_obj_get_child_form_id(lv_scr_act(), WEATHER_MODULE);
	lv_obj_t *w_icon = lv_obj_get_child_form_id(w_obj, WEATHER_ICON);
	lv_obj_t *w_text = lv_obj_get_child_form_id(w_obj, WEATHER_TEMP);
	lv_obj_t *w_cond = lv_obj_get_child_form_id(w_obj, WEATHER_CONDITION);
	lv_obj_t *w_rang = lv_obj_get_child_form_id(w_obj, WEATHER_TEMPRANG);

	// lv_obj_align_x(t_obj, NULL, LV_ALIGN_CENTER, -160);				/* 移动 时间组件 */
	// lv_obj_align_x(t_date, t_obj, LV_ALIGN_IN_BOTTOM_RIGHT, -16);	/* 移动 日期组件 */

	lv_obj_set_hidden(w_obj, false);																	 /* 显示天气 */
	lv_label_set_text_fmt(w_text, "%d℃", tuya_weather_get()->temp);										 /* 更新温度 */
	lv_label_set_text_fmt(w_rang, "%d℃ ~ %d℃", (tuya_weather_get()->tlow), (tuya_weather_get()->thigh)); /* 更新温度 */

	static rom_bin_info img = rom_bin_info_get(ROM_RES_WEATHER_CLOUD_PNG);
	const char *str = NULL;
	switch (tuya_weather_get()->condition)
	{
	case 120:
		img.offset = ROM_RES_WEATHER_SUNNY_PNG;
		img.size = ROM_RES_WEATHER_SUNNY_PNG_SIZE;
		str = text_str(STR_SUNNY);
		printf("%s \n", str);
		break;
	case 146:
		str = text_str(STR_MOSTLY_CLEAR);
		printf("%s \n", str);
		break;
	case 119:
		img.offset = ROM_RES_WEATHER_SUNDAY_PNG;
		img.size = ROM_RES_WEATHER_SUNDAY_PNG_SIZE;
		str = text_str(STR_SUNDAY);
		printf("%s \n", str);
		break;

	case 132:
		img.offset = ROM_RES_WEATHER_CLOUDY_PNG;
		img.size = ROM_RES_WEATHER_CLOUDY_PNG_SIZE;
		str = text_str(STR_OVERCAST);
		printf("%s \n", str);

		break;
	case 142:
		img.offset = ROM_RES_WEATHER_OVERCAST_PNG;
		img.size = ROM_RES_WEATHER_OVERCAST_PNG_SIZE;
		str = text_str(STR_CLOUDY);
		printf("%s \n", str);
		break;
	case 129:
		img.offset = ROM_RES_WEATHER_CLOUD_PNG;
		img.size = ROM_RES_WEATHER_CLOUD_PNG_SIZE;
		str = text_str(STR_PARTLY_CLOUDY);
		printf("%s \n", str);
		break;

	case 112:
		str = text_str(STR_RAIN);
		printf("%s \n", str);
		break;
	case 139:
		img.offset = ROM_RES_WEATHER_LIGHT_RAIN_PNG;
		img.size = ROM_RES_WEATHER_LIGHT_RAIN_PNG_SIZE;
		str = text_str(STR_LIGHT_RAIN);
		printf("%s \n", str);
		break;
	case 118:
		str = text_str(STR_LIGHT_TO_MODERATE_RAIN);
		printf("%s \n", str);
		break;

	case 141:
		img.offset = ROM_RES_WEATHER_MODERATE_RAIN_PNG;
		img.size = ROM_RES_WEATHER_MODERATE_RAIN_PNG_SIZE;
		str = text_str(STR_MODERATE_RAIN);
		printf("%s \n", str);
		break;
	case 144:
		str = text_str(STR_MODERATE_TO_HEAVY_RAIN);
		printf("%s \n", str);
		break;
	case 101:
		img.offset = ROM_RES_WEATHER_HEAVY_RAIN_PNG;
		img.size = ROM_RES_WEATHER_HEAVY_RAIN_PNG_SIZE;
		str = text_str(STR_HEAVY_RAIN);
		printf("%s \n", str);
		break;
	case 145:
		str = text_str(STR_HEAVY_TO_RAINSTORM);
		printf("%s \n", str);
		break;
	case 107:
		str = text_str(STR_RAIN);
		printf("%s \n", str);
		break;
	case 134:
		str = text_str(STR_RAIN);
		printf("%s \n", str);
		break;
	case 125:
		img.offset = ROM_RES_WEATHER_RAINSTORM_PNG;
		img.size = ROM_RES_WEATHER_RAINSTORM_PNG_SIZE;
		str = text_str(STR_HEAVY_RAIN);
		printf("%s \n", str);
		break;
	case 108:
		str = text_str(STR_ISOLATED_SHOWERS);
		printf("%s \n", str);
		break;
	case 111:
		str = text_str(STR_LIGHT_SHOWERS);
		printf("%s \n", str);
		break;
	case 122:
		str = text_str(STR_SHOWER);
		printf("%s \n", str);
		break;
	case 123:
		str = text_str(STR_HEAVY_SHOWERS);
		printf("%s \n", str);
		break;
	case 113:
		img.offset = ROM_RES_WEATHER_SLEET_PNG;
		img.size = ROM_RES_WEATHER_SLEET_PNG_SIZE;
		str = text_str(STR_RAIN_AND_SNOW);
		printf("%s \n", str);
		break;
	case 143:
		str = text_str(STR_THUNDER_SHOWER);
		printf("%s \n", str);
		break;

	case 105:
		str = text_str(STR_SNOW);
		printf("%s \n", str);
		break;
	case 104:
		img.offset = ROM_RES_WEATHER_MINOR_SNOW_PNG;
		img.size = ROM_RES_WEATHER_MINOR_SNOW_PNG_SIZE;
		str = text_str(STR_LIGHT_SNOW);
		printf("%s \n", str);
		break;
	case 128:
		str = text_str(STR_LIGHT_TO_MODERATE_SNOW);
		printf("%s \n", str);
		break;
	case 131:
		img.offset = ROM_RES_WEATHER_MODERATE_SNOW_PNG;
		img.size = ROM_RES_WEATHER_MODERATE_SNOW_PNG_SIZE;
		str = text_str(STR_MODERATE_SNOW);
		printf("%s \n", str);
		break;
	case 124:
		img.offset = ROM_RES_WEATHER_MAJOR_SNOW_PNG;
		img.size = ROM_RES_WEATHER_MAJOR_SNOW_PNG_SIZE;
		str = text_str(STR_HEAVY_SNOW);
		printf("%s \n", str);
		break;
	case 130:
		str = text_str(STR_LIGHT_SNOW_SHOWERS);
		printf("%s \n", str);
		break;
	case 138:
		str = text_str(STR_SNOW_SHOWERS);
		printf("%s \n", str);
		break;
	case 126:
		img.offset = ROM_RES_WEATHER_BLIZZARD_PNG;
		img.size = ROM_RES_WEATHER_BLIZZARD_PNG_SIZE;
		str = text_str(STR_BLIZZARD);
		printf("%s \n", str);
		break;
	case 106:
		str = text_str(STR_POGONIP);
		printf("%s \n", str);
		break;
	case 127:
		str = text_str(STR_HAIL);
		printf("%s \n", str);
		break;
	case 137:
		str = text_str(STR_FREEZING_RAIN);
		printf("%s \n", str);
		break;
	case 133:
		printf("冰针\n");
		str = text_str(STR_HOARFROST);
		break;

	case 102:
		str = text_str(STR_THUNDERSTORM);
		printf("%s \n", str);
		break;
	case 103:
		img.offset = ROM_RES_WEATHER_SAND_STORM_PNG;
		img.size = ROM_RES_WEATHER_SAND_STORM_PNG_SIZE;
		str = text_str(STR_SANDSTORM);
		printf("%s \n", str);
		break;
	case 109:
		str = text_str(STR_FLOATING_DUST);
		printf("%s \n", str);
		break;
	case 110:
		str = text_str(STR_LIGHTNING);
		printf("%s \n", str);
		break;
	case 114:
		str = text_str(STR_DUST_TORNADO);
		printf("%s \n", str);
		break;
	case 115:
		str = text_str(STR_ICE_PELLET);
		printf("%s \n", str);
		break;
	case 116:
		str = text_str(STR_STRONG_SANDSTORM);
		printf("%s \n", str);
		break;
	case 117:
		str = text_str(STR_BLOWING_SAND);
		printf("%s \n", str);
		break;
	case 140:
		img.offset = ROM_RES_WEATHER_SMOG_PNG;
		img.size = ROM_RES_WEATHER_SMOG_PNG_SIZE;
		str = text_str(STR_SMOG);
		printf("%s \n", str);
		break;
	case 121:
		printf("%s \n", str);
		str = text_str(STR_FOG);
		break;

	default:

		img.offset = ROM_RES_WEATHER_CLOUDY_PNG;
		img.size = ROM_RES_WEATHER_CLOUDY_PNG_SIZE;
		break;
	}

	lv_obj_set_style_local_pattern_image(w_icon, LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, &img);
	lv_label_set_text(w_cond, str); /* 更新天气状况 */
}

#else

#endif

static void digital_picture_diplay(media_info info)
{

#if 1
	extern bool lv_jpg_decode_data(const char *file, rom_bin_info *info, int dst_w, int dst_h);
	static rom_bin_info img = rom_bin_raw_get();
	if (picture_data == NULL)
	{
		picture_data = (unsigned char *)ak_mem_dma_alloc(MODULE_ID_GUI, 1024 * 600 * 4);
		rom_bin_raw_init(img, picture_data, 1024, 600);
	}
	char picture_name[64] = {0};
	bzero(picture_name, sizeof(picture_name));
	sprintf(picture_name, SD_PICTURE_PATH "%s", info.file_name);
	lv_jpg_decode_data(picture_name, &img, 1024, 600);
	lv_disp_set_bg_opa(lv_disp_get_default(), LV_OPA_COVER);
	lv_disp_set_bg_image(lv_disp_get_default(), &img);
#endif
}

static void digital_picture_task(lv_task_t *task)
{
	if (cur_picture_index >= picture_total)
	{
		cur_picture_index = 0;
	}
	media_info *info = media_info_get(picture_file_type, cur_picture_index);
	printf("digital_picture_task index :%d       name:%s\n\r", cur_picture_index, info->file_name);
	if (info->file_name == NULL)
	{
		if (digital_picture_ptask != NULL)
		{
			lv_task_del(digital_picture_ptask);
			digital_picture_ptask = NULL;
		}
		return;
	}
	digital_picture_diplay(*info);
	cur_picture_index++;
}
/*
static lv_task_t* standby_clock_ptask = NULL;
static void standby_clock_update_task(lv_task_t* task)
{
	struct tm* pre_clock = NULL;
	if(task != NULL)
	{
		pre_clock  = (struct tm*)task->user_data;
	}

	time_t seconds = time(NULL);
	struct tm cur_clock;
	localtime_r(&seconds,&cur_clock);
	if((task == NULL)||(cur_clock.tm_sec != pre_clock->tm_sec))
	{
		if(pre_clock  != NULL)
		{
			*pre_clock = cur_clock;
		}

		lv_obj_t* parent = lv_obj_get_child_form_id(lv_scr_act(), 0);
		if(parent != NULL)
		{
			lv_obj_t* hour_obj = lv_obj_get_child_form_id(parent, 0);
			if(hour_obj != NULL)
			{
				float hour;
				if (cur_clock.tm_hour > 12)
					hour = (float)(cur_clock.tm_hour - 12);
				else
					hour = (float)cur_clock.tm_hour;

				hour += cur_clock.tm_min / 60.0f;

				int16_t angle = 360.0f / 12.0f * hour*10;
				lv_img_set_angle(hour_obj, (int16_t) angle);
			}

			lv_obj_t* min_obj = lv_obj_get_child_form_id(parent, 1);
			if(min_obj != NULL)
			{
				int16_t angle = 360.0f / 60.0f * cur_clock.tm_min*10;
				lv_img_set_angle(min_obj, (int16_t) angle);
			}

			lv_obj_t* sec_obj = lv_obj_get_child_form_id(parent, 2);
			if(sec_obj != NULL)
			{
				int16_t angle = 360.0f / 60.0f * cur_clock.tm_sec*10;
				lv_img_set_angle(sec_obj, (int16_t) angle);
			}
		}
	}
}
static void standby_analog_create(void)
{

	lv_obj_t * bg_obj = lv_img_create(lv_scr_act(),NULL);
	lv_obj_set_id(bg_obj, 0);

	rom_bin_info img_bg = rom_bin_info_get(ROM_RES_STANDBY_CLOCK_BG_PNG);
	lv_img_set_src(bg_obj, &img_bg);
	lv_obj_set_size(bg_obj, 380, 380);
	lv_obj_set_auto_realign(bg_obj, true);
	lv_obj_align(bg_obj, NULL, LV_ALIGN_CENTER, 0, 0);
	lv_obj_set_style_local_bg_opa(bg_obj,LV_OBJ_PART_MAIN,LV_STATE_DEFAULT,LV_OPA_COVER);
	lv_obj_set_style_local_radius(bg_obj,LV_OBJ_PART_MAIN,LV_STATE_DEFAULT,360);
	lv_obj_set_style_local_bg_color(bg_obj,LV_OBJ_PART_MAIN,LV_STATE_DEFAULT,lv_color_make(0x27,0x27,0x27));
	lv_obj_set_style_local_bg_grad_color(bg_obj,LV_OBJ_PART_MAIN,LV_STATE_DEFAULT,lv_color_make(0x15,0x15,0x15));
	lv_obj_set_style_local_bg_main_stop(bg_obj,LV_OBJ_PART_MAIN,LV_STATE_DEFAULT,0);
	lv_obj_set_style_local_bg_grad_stop(bg_obj,LV_OBJ_PART_MAIN,LV_STATE_DEFAULT,128);
	lv_obj_set_style_local_bg_grad_dir(bg_obj,LV_OBJ_PART_MAIN,LV_STATE_DEFAULT,LV_GRAD_DIR_VER);



	lv_obj_t* hour_obj = lv_img_create(bg_obj,NULL);  // 时针
	lv_obj_set_id(hour_obj, 0);
	rom_bin_info img_hour = rom_bin_info_get(ROM_RES_STANDBY_CLOCK_HOUR_PNG);
	lv_img_set_src( hour_obj, &img_hour);
	lv_obj_align(  hour_obj, bg_obj,LV_ALIGN_CENTER, 0, -23);
	lv_img_set_pivot(hour_obj,lv_obj_get_width(hour_obj)/2,lv_obj_get_height(hour_obj) - 26);

 // uint16_t h = Hour * 300 + Minute / 12 % 12 * 60;
 // lv_img_set_angle(hour_obj, h);
	lv_obj_t* min_obj = lv_img_create(bg_obj,NULL);
	lv_obj_set_id(min_obj, 1);
	rom_bin_info img_min = rom_bin_info_get(ROM_RES_STANDBY_CLOCK_MIN_PNG);
	lv_img_set_src( min_obj, &img_min);
	lv_obj_align( min_obj, bg_obj,LV_ALIGN_CENTER, 0, -36);
	lv_img_set_pivot(min_obj,lv_obj_get_width(min_obj)/2,lv_obj_get_height(min_obj) - 26);


	lv_obj_t* sec_obj  = lv_img_create(bg_obj,NULL);  //秒针
	lv_obj_set_id(sec_obj, 2);
	rom_bin_info img_sec = rom_bin_info_get(ROM_RES_STANDBY_CLOCK_SEC_PNG);
	lv_img_set_src( sec_obj, &img_sec);
	lv_obj_align(  sec_obj, bg_obj,LV_ALIGN_CENTER, 0, -50);
	lv_img_set_pivot(sec_obj,lv_obj_get_width(sec_obj)/2,lv_obj_get_height(sec_obj) - 26);


	lv_obj_t* dot_obj = lv_img_create(bg_obj,NULL);
	rom_bin_info img_dot = rom_bin_info_get(ROM_RES_STANDBY_CLOCK_DOT_PNG);
	lv_img_set_src(dot_obj, &img_dot);
	lv_obj_align(dot_obj, bg_obj, LV_ALIGN_CENTER, 0, 0);

	static struct tm clock;
	time_t seconds = time(NULL);
	localtime_r(&seconds,&clock);
	standby_clock_update_task(NULL);
	standby_clock_ptask = lv_task_create(standby_clock_update_task, 100, LV_TASK_PRIO_MID, &clock);  // 1秒任务
}
*/
bool get_outdoor_talk_state(MONITOR_CH ch);
static bool standby_home_blocked(void)
{
	return tuya_monitor_state_get() || outdoor_busy_blocks_home(DEVICE_OUTDOOR_1) ||
		outdoor_busy_blocks_home(DEVICE_OUTDOOR_2);
}

static void standby_click_up(lv_obj_t *obj)
{

	bool blocked = standby_home_blocked();
	Debug("tuya=%d door1=%d door2=%d home_blocked=%d\n", tuya_monitor_state_get(),
	      get_outdoor_talk_state(MON_CH_DOOR_1), get_outdoor_talk_state(MON_CH_DOOR_2), blocked);
	if (blocked)
	{
		return;
	}

	if (backlight_status_get() == false && user_data_get()->other.screen_saver)
	{
		goto_layout(pLAYOUT(standby));
		// backlight_open(true,false,user_data_get()->other.brightness);
		// if(standby_task_t == NULL)
		// standby_task_t = lv_task_create(standby_task, 60000, LV_TASK_PRIO_HIGH, NULL);
	}
	else /*  if(backlight_status_get()) */
	{
		goto_layout(pLAYOUT(home));
	}
}

static lv_task_t *standby_timer_ptask = NULL;
static lv_obj_t *time_obj_group[4] = {NULL};
typedef enum time_module_list
{
	HOUR_FOUMAT,
	PUNCTUATION,
	MIN_FOUMAT,
	DATE_FOUMAT,
	TIME_TOUCH,
} time_module_list;

#ifndef MEIOU_VERSION
#define DATA_TIME_COORDINATE_INIT { \
	{14, 0, 50, 36},                \
	{60, 0, 10, 36},                \
	{74, 0, 50, 36},                \
	{4, 46, 122, 28},               \
	{447, 204, 130, 74},            \
};

#else
#define DATA_TIME_COORDINATE_INIT { \
	{0, 2, 120, 75},                \
	{122, 2, 30, 75},               \
	{154, 2, 120, 75},              \
	{0, 105, 275, 34},              \
	{244, 168, 275, 140},           \
};
#define DATA_TIME_COORDINATE_INIT2 { \
	{0, 2, 120, 75},                 \
	{122, 2, 30, 75},                \
	{154, 2, 120, 75},               \
	{0, 105, 275, 34},               \
	{386, 175, 275, 140},            \
};
#endif

static lv_obj_t *standby_clock_cont = NULL;

#ifdef MEIOU_VERSION
/* 天气数据晚到时重新对齐时钟，避免与天气控件重叠。 */
static void standby_clock_cont_layout(void)
{
	lv_obj_t *cont = standby_clock_cont;
	if (cont == NULL)
		return;
	Controls_location coordinate[] = DATA_TIME_COORDINATE_INIT;
	Controls_location *module_coordinate = coordinate;
	Controls_location coordinate2[] = DATA_TIME_COORDINATE_INIT2;
	if (tuya_weather_get()->condition == 0)
		module_coordinate = coordinate2;
	lv_obj_set_pos(cont, module_coordinate[TIME_TOUCH].x, module_coordinate[TIME_TOUCH].y);
	lv_obj_set_size(cont, module_coordinate[TIME_TOUCH].width, module_coordinate[TIME_TOUCH].high);
	lv_obj_invalidate(cont);
}
#endif

static void standby_time_label_set(time_module_list module, int value)
{
	char text[12];
	snprintf(text, sizeof(text), "%02d", value);
	lv_label_set_text(time_obj_group[module], text);
}

#include "tuya_ipc_stream_storage.h"
static void standby_date_display(const struct tm *tm, int date_format)
{
	char date_str[100] = {0};

	if (date_format == 0)
	{
		sprintf(date_str, "%04d-%02d-%02d", tm->tm_year + 1900, tm->tm_mon + 1, tm->tm_mday);
	}
	else if (date_format == 1)
	{
		sprintf(date_str, "%02d-%02d-%04d", tm->tm_mon + 1, tm->tm_mday, tm->tm_year + 1900);
	}
	else if (date_format == 2)
	{
		sprintf(date_str, "%02d-%02d-%04d", tm->tm_mday, tm->tm_mon + 1, tm->tm_year + 1900);
	}

	lv_label_set_text(time_obj_group[DATE_FOUMAT], date_str);
}

/* Clock diagnostics cover the initial render. */
static perf_trace_stamp standby_clock_perf[10];
static bool standby_clock_perf_valid;
#ifdef MAILBOX_MODULE_EN
static void mailbox_status_refresh(bool report_creation);
static perf_trace_stamp standby_mailbox_perf[4];
static bool standby_mailbox_perf_valid;
#endif

static void standby_time_display_task(struct _lv_task_t *task_t)
{
	if (!task_t) standby_clock_perf[4] = perf_trace_now();
	time_t seconds = time(NULL);
	struct tm tm = {0};
	static struct tm prev_tm = {0};
	static int prev_date_format;
	localtime_r(&seconds, &tm);
	if (!task_t) standby_clock_perf[5] = perf_trace_now();
	int date_format = user_data_get()->other.date_format;
	if (!task_t || prev_date_format != date_format || prev_tm.tm_year != tm.tm_year ||
	    prev_tm.tm_mon != tm.tm_mon || prev_tm.tm_mday != tm.tm_mday)
	{
		standby_date_display(&tm, date_format);
		prev_date_format = date_format;
	}
	if (!task_t) standby_clock_perf[6] = perf_trace_now();
	bool hour_changed = !task_t || prev_tm.tm_hour != tm.tm_hour;
	bool minute_changed = !task_t || prev_tm.tm_min != tm.tm_min;
	if (hour_changed || minute_changed)
	{
		if (hour_changed)
			standby_time_label_set(HOUR_FOUMAT, tm.tm_hour);
		if (minute_changed)
			standby_time_label_set(MIN_FOUMAT, tm.tm_min);
		if (!task_t) standby_clock_perf[7] = perf_trace_now();
#if PERF_TRACE_VERBOSE
		printf("[TIME_DRIFT] %04d-%02d-%02d %02d:%02d:%02d\n",
		       tm.tm_year + 1900, tm.tm_mon + 1, tm.tm_mday,
		       tm.tm_hour, tm.tm_min, tm.tm_sec);
#endif
	}
	if (!task_t) standby_clock_perf[8] = perf_trace_now();
	lv_obj_t *colon = time_obj_group[PUNCTUATION];
	lv_obj_set_hidden(colon, !task_t || !lv_obj_get_hidden(colon));
	prev_tm = tm;
	if (!task_t) standby_clock_perf[9] = perf_trace_now();

#ifdef MAILBOX_MODULE_EN
	/* The network count can change even when the UI event queue is full. */
	if (task_t)
		mailbox_status_refresh(true);
#endif
}

static void standby_time_touch_up(lv_obj_t *obj)
{
	bool blocked = standby_home_blocked();
	Debug("backlight=%d home_blocked=%d\n", backlight_status_get(), blocked);
	if (blocked)
	{
		return;
	}
	extern bool backlight_status_get(void);
	if (backlight_status_get() == false /*  && user_data_get()->other.screen_saver */)
	{
		goto_layout(pLAYOUT(standby));
		// backlight_open(true,false,user_data_get()->other.brightness);
		// if(standby_task_t == NULL)
		// standby_task_t = lv_task_create(standby_task, 60000, LV_TASK_PRIO_HIGH, NULL);
	}
	else /*  if(backlight_status_get()) */
	{
		goto_layout(pLAYOUT(home));
	}
}

static void standby_time_display_disable(void)
{
	for (size_t i = 0; i < sizeof(time_obj_group) / sizeof(*time_obj_group); i++)
	{
		if (time_obj_group[i])
			lv_obj_set_hidden(time_obj_group[i], true);
	}
	if (standby_timer_ptask != NULL)
	{
		lv_task_del(standby_timer_ptask);
	}
	standby_timer_ptask = NULL;

	standby_status_disable();
}

static void standby_time_display_create(void)
{
	standby_clock_perf[0] = perf_trace_now();
	standby_clock_perf_valid = true;
	if (standby_timer_ptask != NULL)
	{
		lv_task_del(standby_timer_ptask);
		standby_timer_ptask = NULL;
	}

	Controls_location *module_coordinate = NULL;

	Controls_location coordinate[] = DATA_TIME_COORDINATE_INIT;
#ifdef MEIOU_VERSION
	Controls_location coordinate2[] = DATA_TIME_COORDINATE_INIT2;
	if (tuya_weather_get()->condition == 0)
	{
		module_coordinate = coordinate2;
	}
	else
#endif
	{
		module_coordinate = coordinate;
	}

	lv_obj_t *cont = lv_cont_create(lv_scr_act(), NULL);
	standby_clock_cont = cont;
	lv_obj_set_pos(cont, module_coordinate[TIME_TOUCH].x, module_coordinate[TIME_TOUCH].y);
	lv_obj_set_size(cont, module_coordinate[TIME_TOUCH].width, module_coordinate[TIME_TOUCH].high);
	static btn_data btn_data = btn_data_up_create(standby_time_touch_up);
	cont->user_data = &btn_data;
	btn_touch_event_listen(cont);

	time_obj_group[HOUR_FOUMAT] = lv_label_create(cont, NULL);
	/* The minute and colon labels copy this template. Clear the default text
	 * before applying the clock font so its glyphs are only used for the clock. */
	lv_label_set_text_static(time_obj_group[HOUR_FOUMAT], "");
	lv_obj_set_pos(time_obj_group[HOUR_FOUMAT], module_coordinate[HOUR_FOUMAT].x, module_coordinate[HOUR_FOUMAT].y);
	lv_obj_set_size(time_obj_group[HOUR_FOUMAT], module_coordinate[HOUR_FOUMAT].width, module_coordinate[HOUR_FOUMAT].high);

	time_obj_group[PUNCTUATION] = lv_label_create(cont, time_obj_group[HOUR_FOUMAT]);
	lv_obj_set_x(time_obj_group[PUNCTUATION], module_coordinate[PUNCTUATION].x);
	lv_obj_set_width(time_obj_group[PUNCTUATION], module_coordinate[PUNCTUATION].width);

	time_obj_group[MIN_FOUMAT] = lv_label_create(cont, time_obj_group[HOUR_FOUMAT]);
	lv_obj_set_x(time_obj_group[MIN_FOUMAT], module_coordinate[MIN_FOUMAT].x);

	time_obj_group[DATE_FOUMAT] = lv_label_create(cont, NULL);
#ifdef MEIOU_VERSION
	lv_label_set_text_static(time_obj_group[DATE_FOUMAT], "");
#endif
	lv_label_set_long_mode(time_obj_group[DATE_FOUMAT], LV_LABEL_LONG_CROP);
	lv_obj_set_pos(time_obj_group[DATE_FOUMAT], module_coordinate[DATE_FOUMAT].x, module_coordinate[DATE_FOUMAT].y);
	lv_obj_set_size(time_obj_group[DATE_FOUMAT], module_coordinate[DATE_FOUMAT].width, module_coordinate[DATE_FOUMAT].high);
	lv_label_set_align(time_obj_group[DATE_FOUMAT], LV_LABEL_ALIGN_CENTER);

	standby_clock_perf[1] = perf_trace_now();
#ifdef MEIOU_VERSION
	const lv_font_t *clock_font = FONT_SIZE_L(100);
	lv_obj_set_style_local_text_font(time_obj_group[DATE_FOUMAT], LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, FONT_SIZE_L(28));
#else
	const lv_font_t *clock_font = FONT_SIZE_L(42);
#endif
	lv_obj_set_style_local_text_font(time_obj_group[HOUR_FOUMAT], LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, clock_font);
	lv_obj_set_style_local_text_font(time_obj_group[MIN_FOUMAT], LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, clock_font);
	lv_obj_set_style_local_text_font(time_obj_group[PUNCTUATION], LV_OBJ_PART_MAIN, LV_STATE_DEFAULT, clock_font);
	standby_clock_perf[2] = perf_trace_now();

	lv_label_set_text_static(time_obj_group[PUNCTUATION], ":");
	standby_clock_perf[3] = perf_trace_now();
	standby_timer_ptask = lv_task_create(standby_time_display_task, 1000, LV_TASK_PRIO_LOWEST, NULL);
	if (standby_timer_ptask)
		lv_task_ready(standby_timer_ptask);
	standby_time_display_task(NULL);
}

/*

static void standy_call_records_btn_down(lv_obj_t *obj)
{
	//home_btn_state_set(obj, LV_STATE_PRESSED);
	btn_data *pdata = (btn_data *) obj->user_data;
	lv_obj_t * img = (lv_obj_t *) pdata->user_data;
	rom_bin_info info = rom_bin_info_get(ROM_RES_STANDY_CALL_FOCUS_PNG);
	lv_img_set_src(img, &info);
	lv_obj_align(img, obj, LV_ALIGN_CENTER, 0, 0);

	lv_obj_t * label = lv_obj_get_child_form_id(lv_scr_act(),1);
	char str[3] = {0};
	sprintf(str, "%d",user_data_get()->other.senser_records);
	lv_label_set_text(label, str);

}


static void standy_call_records_btn_up(lv_obj_t *obj)
{
	goto_layout(pLAYOUT(call_record));
}


//创建按钮
static void standy_call_records_btn_create(void)
{
	static btn_data btn_data = btn_data_create(standy_call_records_btn_down, standy_call_records_btn_up, NULL);
	rom_bin_info info = rom_bin_info_get(ROM_RES_STANDY_CALL_UNFOCUS_PNG);
	lv_obj_t * obj = standy_btn_create(258, 500, SHORTCUT_KEY_WIDTH,SHORTCUT_KEY_WIDTH, NULL, &btn_data, &info, false);

	lv_obj_t * img = (lv_obj_t *) btn_data.user_data;
	lv_obj_align(img, obj, LV_ALIGN_CENTER, 0, 0);
	lv_obj_set_auto_realign(img, true);

	rom_bin_info info1 = rom_bin_info_get(ROM_RES_STANDY_TIP_PNG);
	lv_obj_t * img1 = lv_img_create(lv_scr_act(), NULL);
	lv_img_set_src(img1, &info1);
	lv_obj_set_pos(img1, 315, 494);
	lv_obj_set_size(img1, 40, 28);

	char str[3] = {0};
	sprintf(str, "%d",user_data_get()->other.call_records);
	lv_obj_t * label = lv_label_create(lv_scr_act(), NULL);
	lv_label_set_text(label, str);
	lv_obj_align(label, img1, LV_ALIGN_CENTER, 0, 0);

	lv_obj_set_id(label, 1);
	lv_obj_set_auto_realign(label, true);
}


*/

#ifndef PUBLIC_VERSION
static char lock_2_task_lock_flag = 0;
static lv_task_t *unlock_2_task_t = NULL;
static void standby_Lock_2_task(lv_task_t *task_t)
{
	printf("%s =================>>%d\n\r", __func__, __LINE__);
	lv_obj_t *btn = ((lv_obj_t *)(task_t->user_data));
	// lv_obj_t* btn = lv_obj_get_child_form_id(obj,OUTDOOR2_LOCK_MODULE);
	static rom_bin_info info = rom_bin_info_get(ROM_RES_STANDY_INDOOR_LOCK_UNFOCUS_PNG);

	lv_imgbtn_set_src(btn, LV_BTN_STATE_RELEASED, &info);
	lv_imgbtn_set_src(btn, LV_BTN_STATE_PRESSED, &info);

	tuya_dp_148_response_accessory_lock(false);

	lock_2_task_lock_flag = 0;
	if (unlock_2_task_t)
	{
		lv_task_del(unlock_2_task_t);
		unlock_2_task_t = NULL;
	}
}

static char lock_1_task_lock_flag = 0;
static lv_task_t *unlock_1_task_t = NULL;
static void standby_Lock_1_task(lv_task_t *task_t)
{
	printf("%s =================>>%d\n\r", __func__, __LINE__);
	lv_obj_t *btn = ((lv_obj_t *)(task_t->user_data));
	// lv_obj_t* btn = lv_obj_get_child_form_id(obj,OUTDOOR1_LOCK_MODULE);
	static rom_bin_info info = rom_bin_info_get(ROM_RES_MONITOR_LOCK_UNFOCUS_PNG);

	lv_imgbtn_set_src(btn, LV_BTN_STATE_RELEASED, &info);
	lv_imgbtn_set_src(btn, LV_BTN_STATE_PRESSED, &info);

	tuya_dp_148_response_accessory_lock(false);

	lock_1_task_lock_flag = 0;
	if (unlock_1_task_t)
	{
		lv_task_del(unlock_1_task_t);
		unlock_1_task_t = NULL;
	}
}
#endif

static void standy_menu_btn_up(lv_obj_t *obj)
{
	if (get_outdoor_talk_state(MON_CH_DOOR_1) || get_outdoor_talk_state(MON_CH_DOOR_2) || tuya_monitor_state_get()) // 正在视频对讲其他机子无法操作
	{
		return;
	}

	standby_black_screen(false);//backlight_open(true, false, user_data_get()->other.brightness);

	switch (obj->obj_id)
	{
	case MONITOR_MODULE:
		monitor_channel_set(MON_CH_DOOR_1); // 通道选择 手动进入就是DOOR1

		monitor_enter_way_set(MONITOR_ENTER_MANUAL);
		goto_layout(pLAYOUT(monitor)); // 页面跳转
		int vol = monitor_channel_get() == MON_CH_DOOR_1 ? user_data_get()->door1.talk_volume * VOLUME_INTERVAL + VOLUME_MIN : user_data_get()->door2.talk_volume * VOLUME_INTERVAL + VOLUME_MIN;
		audio_talk_ctrl ctrl = {{DEVICE_OUTDOOR_1}, (OPERATION_OPTION(AUDIO_SEND_EN) | OPERATION_OPTION(AUDIO_RECEIVE_EN)), AI_AO_C, true, false, monitor_channel_get() == MON_CH_DOOR_1 ? user_data_get()->door1.talk_volume * VOLUME_INTERVAL + VOLUME_MIN : user_data_get()->door2.talk_volume * VOLUME_INTERVAL + VOLUME_MIN};
		audio_talk_open(ctrl);
		audio_output_volume_set(vol * VOLUME_INTERVAL + VOLUME_MIN);
		break;
	// case INTERCAM_MODULE:
	// 	goto_layout(pLAYOUT(transfer));
	// 	break;
	case CALL_MODULE:
		carr_record_way_set(FILE_TYPE_SD_CALL);
		goto_layout(pLAYOUT(file_list));
		break;

	case MESSAGE_MODULE:
		carr_record_way_set(FILE_TYPE_SD_MSG);
		goto_layout(pLAYOUT(file_list));
		break;
	case MOTION_MODULE:
		carr_record_way_set(FILE_TYPE_SD_MOTION);
		goto_layout(pLAYOUT(file_list));
		break;
#if defined(ALARM_MODULE_ENABLE)
	case ALARM_MODULE:
		carr_record_way_set(FILE_TYPE_SD_ALARM);
		goto_layout(pLAYOUT(file_list));
		break;
#endif

#ifndef PUBLIC_VERSION
	case OUTDOOR1_LOCK_MODULE:
		if (lock_1_task_lock_flag == 0)
		{
			// monitor_ring_timeout_val = 0;
			audio_play_stop_set();

			static rom_bin_info info = rom_bin_info_get(ROM_RES_MONITOR_UNLOCK_UNFOCUS_PNG);
			lv_imgbtn_set_src(obj, LV_BTN_STATE_RELEASED, &info);
			lv_imgbtn_set_src(obj, LV_BTN_STATE_PRESSED, &info);
			// 开锁
			network_cmd_data data;
			data.device = DEVICE_OUTDOOR_1;
			data.cmd = NET_COMMON_CMD_UNLOCK;
			data.arg1 = user_data_get()->door1.unlock_delay;
			data.arg2 = 1 | user_data_get()->language.index << 2 | user_data_get()->other.unlock_hint << 7;
			network_send_cmd_data(&data);
			tuya_dp_148_response_accessory_lock(true);

			if (unlock_1_task_t == NULL)
			{
				unlock_1_task_t = lv_task_create(standby_Lock_1_task, user_data_get()->door1.unlock_delay * 1000, LV_TASK_PRIO_HIGH, obj);
				lock_1_task_lock_flag = 1;
			}

			// if (user_data_get()->other.model != MUTE_PATTERN)
			// 	open_door_ring_play(80);
		}
		break;
	case OUTDOOR2_LOCK_MODULE:
		if (lock_2_task_lock_flag == 0)
		{
			// monitor_ring_timeout_val = 0;
			audio_play_stop_set();

			static rom_bin_info info = rom_bin_info_get(ROM_RES_STANDY_INDOOR_UNLOCK_UNFOCUS_PNG);
			lv_imgbtn_set_src(obj, LV_BTN_STATE_RELEASED, &info);
			lv_imgbtn_set_src(obj, LV_BTN_STATE_PRESSED, &info);
			// 开锁
			network_cmd_data data;
			data.device = DEVICE_OUTDOOR_2;
			data.cmd = NET_COMMON_CMD_UNLOCK;
			data.arg1 = user_data_get()->door2.unlock_delay;
			data.arg2 = 1 | user_data_get()->language.index << 2 | user_data_get()->other.unlock_hint << 7;
			network_send_cmd_data(&data);
			tuya_dp_148_response_accessory_lock(true);
			if (unlock_2_task_t == NULL)
			{
				unlock_2_task_t = lv_task_create(standby_Lock_2_task, user_data_get()->door2.unlock_delay * 1000, LV_TASK_PRIO_HIGH, obj);
				lock_2_task_lock_flag = 1;
			}

			// if (user_data_get()->other.model != MUTE_PATTERN)
			// 	open_door_ring_play(80);
		}
		break;
#endif
	default:
		break;
	}
}

static void standby_shorcut_refresh(void)
{
	if (USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT).obj == NULL)
		return;

	lv_obj_t *parent = USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT).obj;
	lv_obj_t *child = NULL;
	standby_shortcut index;
	for (index = 0; index < SHORTCUT_TOTAL; index++)
	{
		switch (index)
		{
		case CALL_MODULE:
			if ((child = lv_obj_get_child_form_id(parent, CALL_MODULE * SHORTCUT_TOTAL)) != NULL)
			{
				char str[5] = {0};
				int total = media_file_total_get(FILE_TYPE_SD_CALL, 1);
				if (total < 99)
				{
					sprintf(str, "%d", total);
				}
				else
				{
					sprintf(str, "%s", "99+");
				}
				lv_label_set_text(child, str);
				lv_obj_set_auto_realign(child, true);
			}
			break;

		case MESSAGE_MODULE:

			if ((child = lv_obj_get_child_form_id(parent, MESSAGE_MODULE * SHORTCUT_TOTAL)) != NULL)
			{
				char str[5] = {0};
				int total = media_file_total_get(FILE_TYPE_SD_MSG, 1);
				if (total < 99)
				{
					sprintf(str, "%d", total);
				}
				else
				{
					sprintf(str, "%s", "99+");
				}
				lv_label_set_text(child, str);
				lv_obj_set_auto_realign(child, true);
			}
			break;

		case MOTION_MODULE:

			if ((child = lv_obj_get_child_form_id(parent, MOTION_MODULE * SHORTCUT_TOTAL)) != NULL)
			{
				char str[5] = {0};
				int total = media_file_total_get(FILE_TYPE_SD_MOTION, 1);
				if (total < 99)
				{
					sprintf(str, "%d", total);
				}
				else
				{
					sprintf(str, "%s", "99+");
				}
				lv_label_set_text(child, str);
				lv_obj_set_auto_realign(child, true);
			}
			break;

#if defined(ALARM_MODULE_ENABLE)
		case ALARM_MODULE:

			if ((child = lv_obj_get_child_form_id(parent, ALARM_MODULE * SHORTCUT_TOTAL)) != NULL)
			{
				char str[5] = {0};
				int total = media_file_total_get(FILE_TYPE_SD_ALARM, 1);
				if (total < 99)
				{
					sprintf(str, "%d", total);
				}
				else
				{
					sprintf(str, "%s", "99+");
				}
				lv_label_set_text(child, str);
				lv_obj_set_auto_realign(child, true);
			}
			break;
#endif

		default:
			break;
		}
	}
}

#if PERF_TRACE_VERBOSE
/* UI only, from the start of the deferred task to its snapshot. The normal
 * group constructor visits the container and then each button in ID order. */
static struct {
	bool active;
	struct monitor_widget_cost cost;
	perf_trace_stamp shortcuts[SHORTCUT_TOTAL + 2];
} widget_perf;

static void shortcut_mark(perf_trace_stamp *sum, perf_trace_stamp *last)
{
	if (widget_perf.active) {
		perf_trace_stamp now = perf_trace_now();
		monitor_trace_add_duration(sum, *last, now);
		*last = now;
	}
}
#endif

static lv_obj_t *standy_shortcut_btn_create(user_obj *obj, media_type file_type, rom_bin_info *src_info, rom_bin_info *src_info1)
{
#if PERF_TRACE_VERBOSE
	perf_trace_stamp last = {-1, -1};
	if (widget_perf.active) {
		++widget_perf.cost.buttons;
		last = perf_trace_now();
	}
#endif
	static btn_data btn_data = btn_data_create(NULL, standy_menu_btn_up, NULL);

	int obj_x = SHORTCUT_KEY_X(obj->id);
	// Debug("SHORTCUT_KEY_OFFSET:%d   SHORTCUT_KEY_INTERVAL:%d SHORTCUT_KEY_X:%d\n",SHORTCUT_KEY_OFFSET,SHORTCUT_KEY_INTERVAL,obj_x);
	// Debug("parent obj:%p\n",obj->parent);

	lv_obj_t *imgbtn1 = lv_imgbtn_create(obj->parent->obj, NULL);
	lv_obj_set_pos(imgbtn1, obj_x, obj->area.y);
	lv_obj_set_size(imgbtn1, obj->area.width, obj->area.high);
#if PERF_TRACE_VERBOSE
	shortcut_mark(&widget_perf.cost.button, &last);
#endif

#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_PHASE_USAGE
	struct monitor_usage_point source_start;
	if (widget_perf.active) monitor_usage_capture(&source_start, perf_trace_now());
#endif
	lv_imgbtn_set_src(imgbtn1, LV_BTN_STATE_RELEASED, src_info);
	lv_obj_set_id(imgbtn1, obj->id);

	lv_imgbtn_set_src(imgbtn1, LV_BTN_STATE_PRESSED, src_info1);
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_PHASE_USAGE
	if (widget_perf.active)
		monitor_usage_cost_end(&widget_perf.cost.source_usage, &source_start, perf_trace_now());
#endif
#if PERF_TRACE_VERBOSE
	shortcut_mark(&widget_perf.cost.sources, &last);
#endif
	imgbtn1->user_data = &btn_data;
	lv_imgbtn_set_checkable(imgbtn1, true);
	btn_touch_event_listen(imgbtn1);
#if PERF_TRACE_VERBOSE
	shortcut_mark(&widget_perf.cost.events, &last);
#endif

	if (FILE_TYPE_NONE != file_type)
	{
		rom_bin_info info2 = rom_bin_info_get(ROM_RES_STANDY_TIP_PNG);
		lv_obj_t *img1 = lv_img_create(obj->parent->obj, NULL);
		lv_img_set_src(img1, &info2);
		lv_obj_set_pos(img1, obj_x + 60, 10);
		lv_obj_set_size(img1, 40, 28);

		char str[5] = {0};
#if PERF_TRACE_VERBOSE
		if (widget_perf.active)
			++widget_perf.cost.badges;
		shortcut_mark(&widget_perf.cost.badge, &last);
#endif
		int total = media_file_total_get(file_type, 1);
#if PERF_TRACE_VERBOSE
		shortcut_mark(&widget_perf.cost.count, &last);
#endif
		if (total < 99)
		{
			sprintf(str, "%d", total);
		}
		else
		{
			sprintf(str, "%s", "99+");
		}
		// Debug("%p,%p\n",obj->parent->obj,USER_OBJ_GET(STORTCAT_OBJ,SHORTCUT_CONT).obj);
		lv_obj_t *label = lv_label_create(obj->parent->obj, NULL);
		lv_obj_set_id(label, obj->id * SHORTCUT_TOTAL);
		lv_label_set_text(label, str);
		lv_obj_align(label, img1, LV_ALIGN_CENTER, 0, 0);
		btn_data.user_data = label;

		lv_obj_set_auto_realign(label, true);
#if PERF_TRACE_VERBOSE
		shortcut_mark(&widget_perf.cost.label, &last);
#endif
	}
#if PERF_TRACE_VERBOSE
	if (widget_perf.active && obj->id < SHORTCUT_TOTAL)
		widget_perf.shortcuts[obj->id + 1] = last;
#endif
	return imgbtn1;
}

static lv_obj_t *SHORTCUT_CONT_CREATE(user_obj *obj)
{
	lv_obj_t *cont = lv_cont_create(lv_scr_act(), NULL);
	lv_obj_set_id(cont, obj->id);
	set_location(cont, obj->area.x, obj->area.y, obj->area.width, obj->area.high);
#ifdef MEIOU_VERSION
	lv_obj_set_style_local_bg_opa(cont, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_60);
#endif
#if PERF_TRACE_VERBOSE
	if (widget_perf.active)
		widget_perf.shortcuts[SHORTCUT_CONT + 1] = perf_trace_now();
#endif
	return cont;
}

static lv_obj_t *MONITOR_MODULE_CREATE(user_obj *obj)
{
	return standy_shortcut_btn_create(obj, FILE_TYPE_NONE, &info_monitor, &info1_monitor);
}

static lv_obj_t *CALL_MODULE_CREATE(user_obj *obj)
{
	return standy_shortcut_btn_create(obj, FILE_TYPE_SD_CALL, &info_call, &info1_call);
}
static lv_obj_t *MESSAGE_MODULE_CREATE(user_obj *obj)
{
	return standy_shortcut_btn_create(obj, FILE_TYPE_SD_MSG, &info_msg, &info1_msg);
}

static lv_obj_t *MOTION_MODULE_CREATE(user_obj *obj)
{
	return standy_shortcut_btn_create(obj, FILE_TYPE_SD_MOTION, &info_motion, &info1_motion);
}
#if defined(ALARM_MODULE_ENABLE)
static lv_obj_t *ALARM_MODULE_CREATE(user_obj *obj)
{
	return standy_shortcut_btn_create(obj, FILE_TYPE_SD_ALARM, &info_alarm, &info1_alarm);
}
#endif

#ifndef PUBLIC_VERSION
static lv_obj_t *OUTDOOR1_LOCK_MODULE_CREATE(user_obj *obj)
{
	return standy_shortcut_btn_create(obj, FILE_TYPE_NONE, &info_lock, &info1_lock);
}

static lv_obj_t *OUTDOOR2_LOCK_MODULE_CREATE(user_obj *obj)
{
	return standy_shortcut_btn_create(obj, FILE_TYPE_NONE, &info_gate1, &info1_gate1);
}
#endif

#ifdef MAILBOX_MODULE_EN
static lv_obj_t *standby_mailbox;
static bool standby_mailbox_active;

static lv_obj_t *mailbox_status_create(void)
{
	standby_mailbox_perf[0] = perf_trace_now();
	lv_obj_t *mailbox = lv_cont_create(lv_scr_act(), NULL);
	if (!mailbox)
		return NULL;

	lv_obj_set_pos(mailbox, 40, 14);
	lv_obj_set_size(mailbox, 55, 35);
	lv_obj_set_style_local_bg_opa(mailbox, LV_LINE_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_0);
	lv_obj_set_id(mailbox, 101);

	lv_obj_t *image = lv_img_create(mailbox, NULL);
	if (!image)
	{
		lv_obj_del(mailbox);
		return NULL;
	}
	standby_mailbox_perf[1] = perf_trace_now();
	lv_img_set_src(image, &info_mailbox);
	standby_mailbox_perf[2] = perf_trace_now();
	if (!lv_img_get_src(image))
	{
		lv_obj_del(mailbox);
		return NULL;
	}
	lv_obj_set_pos(image, 0, 7);
	lv_obj_set_size(image, 40, 28);
	lv_obj_move_background(mailbox);
	standby_mailbox_perf[3] = perf_trace_now();
	standby_mailbox_perf_valid = true;
	return mailbox;
}

static void standby_mailbox_perf_report(void)
{
	if (standby_mailbox_perf_valid)
	{
		const char *names[] = {"objects", "image", "state"};
		monitor_exit_group("standby mailbox", names, standby_mailbox_perf, 3);
		standby_mailbox_perf_valid = false;
	}
}

static void mailbox_status_refresh(bool report_creation)
{
	if (!standby_mailbox_active)
		return;

	bool visible = __atomic_load_n(&user_data_get()->door1.mailbox_num, __ATOMIC_RELAXED) != 0;
	if (standby_mailbox)
	{
		if (lv_obj_get_hidden(standby_mailbox) == visible)
			lv_obj_set_hidden(standby_mailbox, !visible);
	}
	else if (visible)
	{
		standby_mailbox = mailbox_status_create();
		if (report_creation && standby_mailbox)
			standby_mailbox_perf_report();
	}
}

static void mailbox_status_callback(unsigned long arg1, unsigned long arg2)
{
	mailbox_status_refresh(true);
}

static void mailbox_status_enable(void)
{
	standby_mailbox_active = true;
	mailbox_status_event_register(mailbox_status_callback);
	mailbox_status_refresh(false);
}

static void mailbox_status_disable(void)
{
	if (!standby_mailbox_active)
		return;

	standby_mailbox_active = false;
	mailbox_status_event_register(NULL);
	if (standby_mailbox)
		lv_obj_set_hidden(standby_mailbox, true);
	standby_mailbox = NULL;
}
#endif

static enum
{
	STANDBY_STATUS_INACTIVE,
	STANDBY_STATUS_WAITING_FOR_FLIP,
	STANDBY_STATUS_READY,
} standby_status;
static unsigned long standby_info_arg1;
static unsigned long standby_info_arg2;

static void standby_info_status_callback(unsigned long arg1, unsigned long arg2)
{
	if (standby_status == STANDBY_STATUS_WAITING_FOR_FLIP)
	{
		standby_info_arg1 = arg1;
		standby_info_arg2 = arg2;
	}
	else if (standby_status == STANDBY_STATUS_READY)
	{
		if (arg1)
			dev_info_status_callback(arg1, arg2);
		else
			dev_info_status_hide();
	}
}

static void standby_status_enable(bool defer_until_flip)
{
	standby_info_arg1 = 1;
	standby_info_arg2 = 0;
	standby_status = defer_until_flip ? STANDBY_STATUS_WAITING_FOR_FLIP : STANDBY_STATUS_READY;
	dev_info_status_event_register(standby_info_status_callback);
	if (!defer_until_flip)
		standby_info_status_callback(standby_info_arg1, standby_info_arg2);
}

static void standby_status_disable(void)
{
	if (standby_status != STANDBY_STATUS_INACTIVE)
	{
		bool ready = standby_status == STANDBY_STATUS_READY;
		standby_status = STANDBY_STATUS_INACTIVE;
		dev_info_status_event_register(NULL);
		if (ready)
			dev_info_status_hide();
	}
#ifdef MAILBOX_MODULE_EN
	mailbox_status_disable();
#endif
}

/* The UI event task polls after dispatching events and handling standby sleep. */
void standby_status_refresh_after_flip(void)
{
	bool waiting = standby_status == STANDBY_STATUS_WAITING_FOR_FLIP;
#if PERF_TRACE_VERBOSE
	/* Keep polling after status creation until the new pixels are submitted. */
	bool tracing = monitor_exit_trace_pending();
	if (!waiting && !tracing)
		return;
	bool presented = disp_layout_first_flip_done();
	if (tracing)
		monitor_exit_report_poll(presented);
	if (!waiting || !presented)
		return;
#else
	if (!waiting || !disp_layout_first_flip_done())
		return;
#endif

	standby_status = STANDBY_STATUS_READY;
	perf_trace_stamp perf[2];
	perf[0] = perf_trace_now();
	standby_info_status_callback(standby_info_arg1, standby_info_arg2);
	perf[1] = perf_trace_now();
	const char *names[] = {"info"};
	monitor_exit_group("standby after flip", names, perf, 1);
#if PERF_TRACE_VERBOSE
	monitor_exit_widgets_ready(perf[0], perf[1]);
#endif
}

static lv_obj_t *motion_channel_label = NULL;

static void motion_channel_label_display(void)
{

	MONITOR_CH ch = monitor_channel_get();
	if (ch == MON_CH_DOOR_1)
	{
		lv_label_set_text(motion_channel_label, text_str(STR_DOOR1));
	}
	else if (ch == MON_CH_DOOR_2)
	{
		lv_label_set_text(motion_channel_label, text_str(STR_DOOR2));
	}
	else if (ch == MON_CH_CCTV_1)
	{
		lv_label_set_text(motion_channel_label, text_str(STR_CAMERA1));
	}
	else if (ch == MON_CH_CCTV_2)
	{
		lv_label_set_text(motion_channel_label, text_str(STR_CAMERA1));
	}
}

static void motion_back_btn_up(lv_obj_t *obj)
{
	if (get_outdoor_talk_state(MON_CH_DOOR_1) || get_outdoor_talk_state(MON_CH_DOOR_2) || tuya_monitor_state_get())
	{
		return;
	}
	monitor_channel_set(MON_CH_NONE);
	goto_layout(pLAYOUT(standby));
}

static lv_task_t *motion_time_ptask = NULL;
static lv_task_t *motion_record_task_t = NULL;
static int motion_timeout_val = 60;
static void motion_record_task(lv_task_t *task_t);
extern bool get_video_data_display_state(void);

static void motion_timer_task(struct _lv_task_t *task_t)
{
	if (device_online_state_get(DEVICE_OUTDOOR_1 + monitor_channel_get() - 1) == false)
	{
		record_video_stop(0x00); // 停止录像
		if (monitor_enter_way_get() != MONITOR_ENTER_TUYA)
		{
			monitor_video_mode_close();
			monitor_channel_set(MON_CH_NONE);
			// if(motion_time_ptask != NULL)
			// {
			// 	lv_task_del(motion_time_ptask);
			// 	motion_time_ptask = NULL;
			// }
			goto_layout(pLAYOUT(standby));
		}
		return;
	}

	if (tuya_monitor_state_get())
	{
		record_video_stop(0x00); // 停止录像
		if (monitor_enter_way_get() != MONITOR_ENTER_TUYA)
		{
			monitor_video_mode_close();
			monitor_channel_set(MON_CH_NONE);
			goto_layout(pLAYOUT(standby));
		}
		return;
	}

	if (task_t->user_data != NULL)
	{
		lv_obj_t *time_label = (lv_obj_t *)task_t->user_data;
		if (monitor_enter_way_get() == MONITOR_ENTER_TUYA)
		{
			lv_label_set_text_fmt(time_label, "%s", text_str(STR_APP_PREVIEW));
			outdoor_order_set(NET_COMMON_PARAM_CAMERA_TUYA);
			lv_obj_align(time_label, LV_LABEL_PART_MAIN, LV_ALIGN_IN_RIGHT_MID, 0 - 10, 0);
			return;
		}
		else if (is_jpg_record_ing())
		{
			lv_label_set_text_fmt(time_label, "%s %02d", text_str(STR_SNAPSHOT), motion_timeout_val);
		}
		else if (is_video_recording())
		{
			lv_label_set_text_fmt(time_label, "%s %02d", text_str(STR_REC), motion_timeout_val);
		}
		else
		{
			lv_label_set_text_fmt(time_label, "%02d", motion_timeout_val);
		}
		lv_obj_align(time_label, time_label->parent, LV_ALIGN_IN_TOP_RIGHT, -40, 20);
	}

	static int time_1s_count = 2;
	;
	// int motion_timeout = monitor_channel_get() == MON_CH_DOOR_1?user_data_get()->door1.motion_duration:user_data_get()->door2.motion_duration;
	time_1s_count--;

	if (time_1s_count == 0)
	{
		time_1s_count = 2;
		if (get_video_data_display_state())
		{

			if (motion_timeout_val == 0)
			{
				record_video_stop(0x00); // 停止录像
				monitor_video_mode_close();
				monitor_channel_set(MON_CH_NONE);
				// if(motion_time_ptask != NULL)
				// {
				// 	lv_task_del(motion_time_ptask);
				// 	motion_time_ptask = NULL;
				// }
				goto_layout(pLAYOUT(standby));
			}
			else
			{
				motion_timeout_val--;
				// printf("motion_timeout_val :%d\n\r",motion_timeout_val);
			}
		}
	}
}

static void motion_timer_task_init(void *data)
{

	if (motion_time_ptask != NULL)
	{
		lv_task_del(motion_time_ptask);
	}
	monitor_enter_way_set(MONITOR_ENTER_MONTION);
	tuya_event_register(tuya_event_motion_proc);

	motion_time_ptask = lv_task_create(motion_timer_task, 500, LV_TASK_PRIO_HIGH, data);
	lv_task_ready(motion_time_ptask);

	// motion_timer_task(motion_time_ptask);
}

static void motion_2_head_create(void)
{
	lv_obj_t *cont = lv_cont_create(lv_scr_act(), NULL);
	lv_cont_set_layout(cont, LV_LAYOUT_OFF);
	lv_cont_set_fit(cont, LV_FIT_NONE);
	lv_obj_set_pos(cont, 0, 0);
	lv_obj_set_size(cont, 1024, 60);
	lv_obj_set_style_local_bg_opa(cont, LV_LINE_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_50);
	lv_obj_set_style_local_bg_color(cont, LV_LINE_PART_MAIN, LV_STATE_DEFAULT, lv_color_make(0xFF, 0xFF, 0xFF));
	lv_obj_set_auto_realign(cont, true);

	motion_channel_label = lv_label_create(cont, NULL);
	lv_obj_set_size(motion_channel_label, 120, 60);

	lv_label_set_align(motion_channel_label, LV_LABEL_ALIGN_CENTER);
	lv_obj_set_style_local_text_color(motion_channel_label, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, lv_color_hex(0xdd3d3d));
	lv_obj_set_style_local_text_font(motion_channel_label, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, FONT_SIZE(28));
	lv_obj_align(motion_channel_label, cont, LV_ALIGN_IN_LEFT_MID, 30, 0);

	motion_channel_label_display();

	lv_obj_t *head_label = lv_label_create(cont, NULL);
	lv_label_set_text(head_label, text_str(STR_MOTION_DETECTION));
	lv_label_set_long_mode(head_label, LV_LABEL_LONG_EXPAND);
	lv_obj_set_style_local_text_color(head_label, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, lv_color_hex(0xdd3d3d));
	lv_obj_set_style_local_text_font(head_label, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, FONT_SIZE(28));
	lv_obj_align(head_label, LV_LABEL_PART_MAIN, LV_ALIGN_CENTER, 0, 0);

	lv_obj_t *timer_label = lv_label_create(cont, NULL);
	lv_label_set_long_mode(timer_label, LV_LABEL_LONG_EXPAND);
	lv_obj_set_style_local_text_color(timer_label, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, lv_color_hex(0xdd3d3d));
	lv_obj_set_style_local_text_font(timer_label, LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, FONT_SIZE(28));
	lv_obj_align(timer_label, LV_LABEL_PART_MAIN, LV_ALIGN_IN_RIGHT_MID, -140, 0);

	back_btn = home_back_btn_create(motion_back_btn_up, NULL);

	motion_timer_task_init(timer_label);
}

static int motion_rec_timer = 0;
// static int motion_detect_t = 15;
// static lv_task_t * motion_record_colse_task_t = NULL;
// static void auto_record_colse_task(lv_task_t *task_t)
// {
// 	extern bool is_video_recording(void);
// 	extern bool is_jpg_record_ing(void);
// 	if(is_video_recording() == false && is_jpg_record_ing() == false){
// 		lv_task_del(motion_record_colse_task_t);
//     	motion_record_colse_task_t = NULL;
// 		return;
// 	}

// 	if(++motion_rec_timer >motion_detect_t){
// 		monitor_video_mode_close();
// 		lv_task_del(motion_record_colse_task_t);
//     	motion_record_colse_task_t = NULL;
// 	}

// }

static void motion_record_task(lv_task_t *task_t)
{
	if (media_record_local_ready())
	{
		if (motion_record_mode_temp)
		{
			// Debug("==================>>>>%d\n\n\n",get_video_data_display_state());

			int free_space = sd_free_space_insufficient();
			if (free_space < 500)
			{
				// Debug("==================>>>>\n\n\n");
				if (sdcard_insert_msg_box == NULL)
				{
					sdcard_insert_msg_box = sdcard_insert_msgbox_create(text_str(STR_SD_NO_MEMORY));
				}
			}

			if (free_space > 200 && record_video_start(REC_MODE_MOTION, true, monitor_channel_get()) == true)
			{
				// Debug("==================>>>>%d\n\n\n",get_video_data_display_state());
				motion_rec_timer = 0;
			}
			else if (free_space < 200)
			{
				extern void detect_sd_free_space(void);
				detect_sd_free_space();
			}

			// printf("%s======================>>%d\n",__func__,__LINE__);
			if (get_video_data_display_state())
			{
				Debug("==================>>>>%d\n\n\n", get_video_data_display_state());
				if (tuya_ipc_register_status_get() == E_IPC_ACTIVEATED)
				{
					send_tuya_record(REC_MODE_MOTION);
				}
				lv_task_del(motion_record_task_t);
				motion_record_task_t = NULL;
			}
		}
		else if (get_video_data_display_state())
		{
			// Debug("==================>>>>\n\n\n");

			int free_space = sd_free_space_insufficient();
			if (free_space < 500)
			{
				// Debug("==================>>>>\n\n\n");
				if (sdcard_insert_msg_box == NULL)
				{
					sdcard_insert_msg_box = sdcard_insert_msgbox_create(text_str(STR_SD_NO_MEMORY));
				}
			}
			extern void jpg_push_to_tuya(int type);
			jpg_push_to_tuya(1);
			if (free_space > 200 && record_pictrue_start(REC_MODE_MOTION, monitor_channel_get()) == true)
			{
				Debug("===========>>>record_pictrue_start\n\n");
			}
			else if (free_space < 200)
			{
				extern void detect_sd_free_space(void);
				detect_sd_free_space();
			}
			lv_task_del(motion_record_task_t);
			motion_record_task_t = NULL;
		}
	}
	else
	{

		printf("%s======================>>%d\n", __func__, __LINE__);
		if (tuya_ipc_register_status_get() == E_IPC_ACTIVEATED)
		{
			send_tuya_record(REC_MODE_MOTION);
		}

		lv_task_del(motion_record_task_t);
		motion_record_task_t = NULL;
	}

	// motion_record_colse_task_t = lv_task_create(auto_record_colse_task, 1000, LV_TASK_PRIO_HIGH, NULL);
}

static void standby_obj_disable(void)
{
#if PERF_TRACE_VERBOSE
	monitor_exit_report_cancel();
#endif
	standby_time_display_disable();
	standby_shortcuts_hide();

#if defined(MEIOU_VERSION)
	standby_weather_widgets_hidden(true);
#endif
}

static lv_task_t *motion_detect_task_t = NULL;
static void motion_detect_task(lv_task_t *task_t)
{

	// Debug("==============================>>>\n\r");
	if (motion_detect_task_t != NULL)
	{
		lv_task_del(motion_detect_task_t);
		motion_detect_task_t = NULL;
	}

	if (is_sdcard_insert() == false)
	{
		user_data_get()->door1.motion_record_mode = user_data_get()->door2.motion_record_mode = false;
#ifndef PUBLIC_VERSION
		user_data_get()->door1.motion_sensitivity = user_data_get()->door2.motion_sensitivity = 0;
#endif
	}
	motion_detect_event_register(motion_detect_func); // 启动移动侦测
}

static void standby_task(lv_task_t *task_t)
{
#if PERF_TRACE_VERBOSE
	monitor_exit_report_cancel();
#endif
	Debug("==============================>>>\n\r");

	sdcard_event_register(NULL);

	standby_shortcuts_hide();
	if (sdcard_insert_msg_box != NULL)
	{
		lv_obj_del(sdcard_insert_msg_box);
		sdcard_insert_msg_box = NULL;
	}
	// lv_obj_invalidate(lv_scr_act());

	if (standby_timer_ptask != NULL)
	{
		lv_task_del(standby_timer_ptask);
	}
	standby_timer_ptask = NULL;

	if (standby_task_t != NULL)
	{
		lv_task_del(standby_task_t);
	}
	standby_task_t = NULL;

	if (backlight_status_get() == true)
	{
		gui_raw_clear();
		system_bg_fill_color(0x00, 0, 0, 1024, 600);
		standby_black_screen(true);//backlight_open(false, false, user_data_get()->other.brightness);
	}
	else
	{
		standby_status_disable();
	}
}

static bool custom_music_power = false;
static void custom_music_play_stop(void)
{
	custom_music_power = false;
}
static void custom_music_play_finsih_callback(void)
{
	Debug("custom_music_power:%d\n", custom_music_power);
	if (custom_music_power == false)
	{
		return;
	}
	if (cur_music_index >= music_total)
	{
		cur_music_index = 0;
	}
	media_info *info = media_info_get(music_file_type, cur_music_index);
	printf("custom_music_play index :%d       name:%s\n\r", cur_music_index, info->file_name);
	custom_music_play(info->file_name, user_data_get()->scene.bg_music_vol, false, NULL, custom_music_play_finsih_callback);
	cur_music_index++;
}
static void music_play_parameter_init(void)
{
	Debug("============================\n\r");
	music_file_type = FILE_TYPE_SD_MUSIC;
	cur_music_index = 0;
	music_total = media_file_total_get(music_file_type, 0);
	if (music_total > 0)
	{
		custom_music_power = true;
		custom_music_play_finsih_callback();
	}
}

static int picture_play_parameter_init(void)
{
	picture_file_type = FILE_TYPE_SD_PICTURE;
	cur_picture_index = 0;
	picture_total = 0;
	picture_total = media_file_total_get(picture_file_type, 0);
	Debug("============================>picture_total:%d\n\r", picture_total);
	if (picture_total > 0)
	{
		if (digital_picture_ptask == NULL)
			digital_picture_ptask = lv_task_create(digital_picture_task, user_data_get()->scene.digital_photo_sw_time * 1000, LV_TASK_PRIO_MID, &clock); // 1秒任务
		lv_task_ready(digital_picture_ptask);
	}
	return picture_total;
}

USER_OBJ_INIT(STORTCAT_OBJ, SHORTCUT_TOTAL){
	[SHORTCUT_CONT] = {.area = {0, 480, 1024, 120}, .parent = NULL, USER_OBJ_CONSTRUCTOR(SHORTCUT_CONT)},
	[MONITOR_MODULE] = {.area = {0, 15, SHORTCUT_KEY_WIDTH, SHORTCUT_KEY_WIDTH}, .parent = &USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT), USER_OBJ_CONSTRUCTOR(MONITOR_MODULE)},
	[CALL_MODULE] = {.area = {0, 15, SHORTCUT_KEY_WIDTH, SHORTCUT_KEY_WIDTH}, .parent = &USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT), USER_OBJ_CONSTRUCTOR(CALL_MODULE)},
	[MESSAGE_MODULE] = {.area = {0, 15, SHORTCUT_KEY_WIDTH, SHORTCUT_KEY_WIDTH}, .parent = &USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT), USER_OBJ_CONSTRUCTOR(MESSAGE_MODULE)},
	[MOTION_MODULE] = {.area = {0, 15, SHORTCUT_KEY_WIDTH, SHORTCUT_KEY_WIDTH}, .parent = &USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT), USER_OBJ_CONSTRUCTOR(MOTION_MODULE)},
#if defined(ALARM_MODULE_ENABLE)
	[ALARM_MODULE] = {.area = {0, 15, SHORTCUT_KEY_WIDTH, SHORTCUT_KEY_WIDTH}, .parent = &USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT), USER_OBJ_CONSTRUCTOR(ALARM_MODULE)},
#endif

#ifndef PUBLIC_VERSION
	[OUTDOOR1_LOCK_MODULE] = {.area = {0, 15, SHORTCUT_KEY_WIDTH, SHORTCUT_KEY_WIDTH}, .parent = &USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT), USER_OBJ_CONSTRUCTOR(OUTDOOR1_LOCK_MODULE)},
	[OUTDOOR2_LOCK_MODULE] = {.area = {0, 15, SHORTCUT_KEY_WIDTH, SHORTCUT_KEY_WIDTH}, .parent = &USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT), USER_OBJ_CONSTRUCTOR(OUTDOOR2_LOCK_MODULE)},
#endif
};

static void standby_shortcuts_hide(void)
{
	lv_obj_t *bar = USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT).obj;
	if (bar != NULL)
		lv_obj_set_hidden(bar, true);
}

static void alarm_event_callback(unsigned long arg1, unsigned long arg2)
{
#if defined(ALARM_MODULE_ENABLE)
	Debug("%p\n", USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT).obj);
	if (USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT).obj != NULL)
	{
		lv_obj_t *btn = lv_obj_get_child_form_id(USER_OBJ_GET(STORTCAT_OBJ, SHORTCUT_CONT).obj, ALARM_MODULE);
		if (btn != NULL)
		{
			lv_obj_t *label = ((btn_data *)(btn->user_data))->user_data;
			char str[5] = {0};
			int total = media_file_total_get(FILE_TYPE_SD_ALARM, 1);
			if (total < 99)
			{
				sprintf(str, "%d", total);
			}
			else
			{
				sprintf(str, "%s", "99+");
			}
			lv_label_set_text(label, str);
		}
	}
#endif
}

void standby_sdcard_callback(unsigned long arg1, unsigned long arg2)
{
	if (standby_task_t != NULL)
		lv_task_reset(standby_task_t);
	/* Update the four badges in the same LVGL pass as the ready prompt. */
	standby_shorcut_refresh();
	setting_sdcard_callback(arg1, arg2);
}

static lv_task_t *standby_media_resume_t;
static bool standby_resume_photo;
static bool standby_resume_music;

static bool standby_photo_available(void)
{
	return is_sdcard_insert() && !user_data_get()->door1.motion_sensitivity &&
		!user_data_get()->door2.motion_sensitivity &&
		user_data_get()->scene.digital_photo_frame_sw &&
		media_file_total_get(FILE_TYPE_SD_PICTURE, 0) > 0;
}

static bool standby_music_available(void)
{
	return is_sdcard_insert() && !user_data_get()->door1.motion_sensitivity &&
		!user_data_get()->door2.motion_sensitivity &&
		user_data_get()->other.model != MUTE_PATTERN &&
		user_data_get()->scene.bg_music_sw &&
		media_file_total_get(FILE_TYPE_SD_MUSIC, 0) > 0;
}

static void standby_media_resume_cancel(void)
{
	if (standby_media_resume_t)
		lv_task_del(standby_media_resume_t);
	standby_media_resume_t = NULL;
	standby_resume_photo = false;
	standby_resume_music = false;
}

static void standby_media_resume_task(lv_task_t *task)
{
	if (!task || task != standby_media_resume_t)
		return;
	/* Leaving standby or selecting media cancels automatic restoration. */
	if (layout_media_waiting() || current_layout_get() != pLAYOUT(standby)) {
		standby_media_resume_cancel();
		return;
	}
	if (monitor_shutdown_busy())
		return;
	bool photo = standby_resume_photo && standby_photo_available();
	bool music = standby_resume_music && standby_music_available();
	standby_media_resume_cancel();
	/* Slideshow needs the existing standby GUI cleanup path. Music can resume
	 * on the current page without rebuilding the clock or issuing stop calls. */
	if (photo)
		goto_layout(pLAYOUT(standby));
	else if (music && !custom_music_power)
		music_play_parameter_init();
}

static void standby_creation_report(void)
{
	if (standby_clock_perf_valid) {
		const char *names[] = {"widgets", "fonts", "colon_text", "timer", "localtime", "date", "hhmm", "time_log", "punctuation"};
		monitor_exit_group("standby clock", names, standby_clock_perf, 9);
		standby_clock_perf_valid = false;
	}
#ifdef MAILBOX_MODULE_EN
	standby_mailbox_perf_report();
#endif
}

static void standby_clock_base_create(perf_trace_stamp *perf)
{
#if PERF_TRACE_VERBOSE
	perf[0] = perf_trace_now();
	if (widget_perf.active)
		monitor_exit_glyph_scope(&widget_perf.cost.clock);
#else
	(void)perf;
#endif
	standby_time_display_create();
#if PERF_TRACE_VERBOSE
	perf[1] = perf_trace_now();
	if (widget_perf.active)
		monitor_exit_glyph_scope(NULL);
#endif
#if defined(MEIOU_VERSION)
	standby_weather_widgets_create();
#endif
#if PERF_TRACE_VERBOSE
	perf[2] = perf_trace_now();
#endif
#ifdef MAILBOX_MODULE_EN
	mailbox_status_enable();
#endif
#if PERF_TRACE_VERBOSE
	perf[3] = perf_trace_now();
#endif

#if !MEIOU_DISABLE_WATCHDOG
	watch_dog_feed();
#endif
#if PERF_TRACE_VERBOSE
	perf[4] = MEIOU_DISABLE_WATCHDOG ? perf[3] : perf_trace_now();
	if (widget_perf.active) {
		widget_perf.shortcuts[0] = perf[4];
		monitor_exit_glyph_scope(&widget_perf.cost.shortcuts);
	}
#endif
}

static void standby_shortcuts_status_create(bool defer_status)
{
	USER_OBJ_GROUP_CREATE(STORTCAT_OBJ);
#if PERF_TRACE_VERBOSE
	if (widget_perf.active)
		monitor_exit_glyph_scope(NULL);
#endif
	standby_status_enable(defer_status);
}

static void standby_clock_widgets_create(bool defer_status, perf_trace_stamp *perf)
{
	standby_clock_base_create(perf);
	standby_shortcuts_status_create(defer_status);
#if PERF_TRACE_VERBOSE
	perf[5] = perf_trace_now();
	if (widget_perf.active)
		widget_perf.shortcuts[SHORTCUT_TOTAL + 1] = perf[5];
#endif
}

static void standby_enter(bool from_home)
{
	perf_trace_stamp perf[8];
#if PERF_TRACE_VERBOSE
	perf_trace_stamp setup_perf[7];
	perf_trace_stamp clock_perf[7];
#endif
	perf[0] = perf_trace_now();
#if PERF_TRACE_VERBOSE
	monitor_exit_enter_mark(STANDBY_BEGIN, perf[0]);
	setup_perf[0] = perf[0];
#if PERF_TRACE_EXIT_USAGE
	monitor_exit_usage_mark(MON_EXIT_ENTER_BEGIN, perf[0]);
#endif
#endif
	bool clock_page = false;
	standby_clock_perf_valid = false;
#ifdef MAILBOX_MODULE_EN
	standby_mailbox_perf_valid = false;
#endif
	extern unsigned long long os_get_ms(void);
#if PERF_TRACE_VERBOSE
	unsigned long long _perf_t0 = os_get_ms(), _perf_t1 = 0;
#endif
	/* One snapshot prevents missing restoration if the worker finishes while
	 * the standby widgets below are being created. */
	const bool shutdown_busy = monitor_shutdown_busy();
#if PERF_TRACE_VERBOSE
	setup_perf[1] = perf_trace_now();
#endif
	standby_media_resume_cancel();
	bool photo_available = standby_photo_available();
	bool music_available = standby_music_available();
	standby_resume_photo = shutdown_busy && photo_available;
	standby_resume_music = shutdown_busy && music_available;
#if PERF_TRACE_VERBOSE
	setup_perf[2] = perf_trace_now();
#endif
	sdcard_event_register(standby_sdcard_callback);
	alarm_event_register(alarm_event_callback);
#if PERF_TRACE_VERBOSE
	setup_perf[3] = perf_trace_now();
#endif

	lv_obj_set_style_local_bg_opa(lv_scr_act(), LV_LABEL_PART_MAIN, LV_STATE_DEFAULT, LV_OPA_TRANSP);
#if PERF_TRACE_VERBOSE
	setup_perf[4] = perf_trace_now();
#endif

	fb_video_mode_enable(false);
#if PERF_TRACE_VERBOSE
	setup_perf[5] = perf_trace_now();
#endif
	lv_obj_t *obj = lv_scr_act();
	static btn_data btn_data = btn_data_up_create(standby_click_up);
	obj->user_data = &btn_data;
	btn_touch_event_listen(obj);
	lv_obj_set_click(obj, true);
#if PERF_TRACE_VERBOSE
	setup_perf[6] = perf_trace_now();
#endif
	static rom_bin_info info = rom_bin_info_get(ROM_RES_BG_BG3_JPG);
	Debug("screen_saver:%d\n", user_data_get()->other.screen_saver);
	if (!shutdown_busy && photo_available && picture_play_parameter_init())
	{
		if (from_home)
			gui_raw_clear();
		standby_black_screen(false);//backlight_open(true, false, user_data_get()->other.brightness);
	}
	else if (user_data_get()->other.screen_saver == 1)
	{
#if PERF_TRACE_VERBOSE
		clock_perf[0] = setup_perf[6];
		clock_perf[1] = perf_trace_now();
#endif
		standby_task_t = lv_task_create(standby_task, 60000, LV_TASK_PRIO_HIGH, NULL);
		clock_page = true;
		perf[1] = perf_trace_now();
#if PERF_TRACE_VERBOSE
		clock_perf[2] = perf[1];
#endif

		standby_black_screen(false);//backlight_open(true, false, user_data_get()->other.brightness);
#if PERF_TRACE_VERBOSE
		clock_perf[3] = perf_trace_now();
#endif
		standby_bg_display();
#if PERF_TRACE_VERBOSE
		clock_perf[4] = perf_trace_now();
#endif
		lv_obj_invalidate(lv_scr_act());
		/* 每次进入时同步创建时钟、天气和快捷栏，首帧一起显示。 */
		standby_clock_widgets_create(false, &perf[1]);
#if PERF_TRACE_VERBOSE
		clock_perf[5] = perf[5];
		clock_perf[6] = perf_trace_now();
#endif
	}
	else
	{
		standby_black_screen(true);//backlight_open(false, false, user_data_get()->other.brightness);
#if PERF_TRACE_VERBOSE
		_perf_t1 = os_get_ms();
#endif
		/* This JPEG is immediately replaced with black. Do not open a second
		 * SDK codec while the outgoing monitoring session is still draining. */
		if (!monitor_shutdown_busy())
			system_bg_loading(&info, false);
#if PERF_TRACE_VERBOSE
		Debug("[PERF] standby system_bg_loading 耗时 %llu ms\n", os_get_ms() - _perf_t1);
#endif

		gui_raw_clear();

		system_bg_fill_color(0x00, 0, 0, 1024, 600);
	}
	// x = os_get_ms();
	if (motion_detect_task_t == NULL && user_data_get()->other.network_device == DEVICE_INDOOR_ID1 && (user_data_get()->door1.motion_sensitivity || user_data_get()->door2.motion_sensitivity))
	{
		motion_detect_task_t = lv_task_create(motion_detect_task, MOTION_DELECT_INTERVAL, LV_TASK_PRIO_HIGH, NULL);
	}
	// Debug("%s ==============================>>>%d   %lld\n\r",__func__,__LINE__,os_get_ms() - x);
	// x = os_get_ms();
	if (!shutdown_busy && standby_music_available())
	{
		music_play_parameter_init();
	}
	if (standby_resume_photo || standby_resume_music) {
		standby_media_resume_t = lv_task_create(standby_media_resume_task, 30, LV_TASK_PRIO_HIGH, NULL);
		if (!standby_media_resume_t) {
			standby_media_resume_cancel();
			Debug("standby media resume timer unavailable\n");
		}
	}
	wifi_control = false;
	perf[7] = perf_trace_now();
#if PERF_TRACE_VERBOSE
	monitor_exit_enter_mark(STANDBY_BODY_END, perf[7]);
#endif
#if PERF_TRACE_VERBOSE && PERF_TRACE_EXIT_USAGE
	monitor_exit_usage_mark(MON_EXIT_ENTER_END, perf[7]);
#endif

#if PERF_TRACE_VERBOSE
	Debug("[PERF] LAYOUT_ENETER_FUNC(standby) 总耗时 %llu ms\n", os_get_ms() - _perf_t0);
#endif
	perf_trace_stamp output[2];
	output[0] = perf_trace_now();
#if PERF_TRACE_VERBOSE
	monitor_exit_enter_mark(STANDBY_LOG_END, output[0]);
#endif
	standby_creation_report();
	if (clock_page) {
		const char *names[] = {"setup", "clock", "weather", "mailbox",
			from_home ? "watchdog" : "objects", from_home ? "widgets_status" : "info", "tail"};
		monitor_exit_group("standby enter", names, perf, 7);
	}
	output[1] = perf_trace_now();
	const char *output_names[] = {"output"};
	monitor_exit_group("standby diagnostics", output_names, output, 1);
#if PERF_TRACE_VERBOSE
	const char *setup_names[] = {"shutdown_gate", "media_probe", "event_register", "root_style", "video_mode", "root_touch"};
	monitor_exit_group("standby setup", setup_names, setup_perf, 6);
	if (clock_page) {
		const char *clock_names[] = {"screen_select", "timer_create", "backlight", "background", "invalidate",
			from_home ? "widgets_inline" : "heavy_schedule"};
		monitor_exit_group("standby clock entry", clock_names, clock_perf, 6);
	}
	monitor_exit_expect_widgets(clock_page, false);
	monitor_exit_enter_mark(STANDBY_REPORT_END, perf_trace_now());
#endif
}

static void LAYOUT_ENETER_FUNC(standby)
{
	standby_enter(false);
}

void standby_enter_from_home(void)
{
	standby_enter(true);
}

static void LAYOUT_QUIT_FUNC(standby)
{
	standby_media_resume_cancel();
	standby_status_disable();
	sdcard_event_register(setting_sdcard_callback);

	if (monitor_enter_way_get() != MONITOR_ENTER_CALL)
	{
		monitor_video_mode_close();
		audio_talk_close(true);
	}
	else
		record_video_stop(0x00);

	// standby_timer_open(-1, NULL);
	fb_background_enable(true);
	system_bg_enable_set(true);
	lv_obj_set_click(lv_scr_act(), false);
	motion_detect_event_register(NULL);
	custom_music_play_stop();
	audio_play_stop_set();
	alarm_event_register(NULL);

	back_btn = NULL;
	if (standby_task_t != NULL)
	{
		lv_task_del(standby_task_t);
		standby_task_t = NULL;
	}
	if (standby_timer_ptask != NULL)
	{
		lv_task_del(standby_timer_ptask);
		standby_timer_ptask = NULL;
	}
	memset(time_obj_group, 0, sizeof(time_obj_group));
	standby_clock_cont = NULL;
	if (motion_time_ptask != NULL)
	{
		lv_task_del(motion_time_ptask);
		motion_time_ptask = NULL;

		if (monitor_enter_way_get() == MONITOR_ENTER_MONTION)
		{
			monitor_enter_way_set(MONITOR_ENTER_NONE);
		}
		tuya_event_register(tuya_event_extern_proc);
	}
	if (motion_record_task_t != NULL)
	{
		lv_task_del(motion_record_task_t);
		motion_record_task_t = NULL;
	}
	if (motion_detect_task_t != NULL)
	{
		lv_task_del(motion_detect_task_t);
		motion_detect_task_t = NULL;
	}

	if (digital_picture_ptask != NULL)
	{
		lv_task_del(digital_picture_ptask);
		digital_picture_ptask = NULL;
	}

	if (picture_data != NULL)
	{
		ak_mem_dma_free(picture_data);
		picture_data = NULL;
		lv_disp_set_bg_image(lv_disp_get_default(), NULL);
	}

#ifndef PUBLIC_VERSION
	if (unlock_1_task_t)
	{
		lv_task_del(unlock_1_task_t);
		unlock_1_task_t = NULL;
	}
	if (unlock_2_task_t)
	{
		lv_task_del(unlock_2_task_t);
		unlock_2_task_t = NULL;
	}

	lock_1_task_lock_flag = 0;
	lock_2_task_lock_flag = 0;
#endif

	// ak_sleep_ms(1000);

	// home_bg_display();
	outdoor_order_set(NET_COMMON_CMD_NONE);
	// printf("%s ==============================>>>%d   %lld\n\r",__func__,__LINE__,os_get_ms() - x);
	// x = os_get_ms();
	if (monitor_enter_way_get() == MONITOR_ENTER_CALL)
	{
		wait_video_record_finish();
		// bool video_decode_wait_thread_quit(void);
		// video_decode_wait_thread_quit();
	}
	else
	{
		video_raw_clear();
		// void screen_force_refresh(void);
		// screen_force_refresh();
	}
	// 	printf("%s ==============================>>>%d   %lld\n\r",__func__,__LINE__,os_get_ms() - x);
	// x = os_get_ms();
	motion_timeout_val = 0;

	USER_OBJ_GROUP_DESTROY(STORTCAT_OBJ);
}

static void gui_draw_area_set_2(void)
{
	lv_area_t area[] = {{0, 0, 1024, 600}

	};
	gui_draw_area_set(area, sizeof(area) / sizeof(lv_area_t));
}
static void gui_draw_area_set_1(void)
{
	lv_area_t area[] = {
		{0, 0, 1024, 60},
		// {929, 505, 67, 67},
		{929, 505, 929 + 67, 505 + 67},
		{350, 187, 350 + 324, 187 + 226},
	};
	gui_draw_area_set(area, sizeof(area) / sizeof(lv_area_t));
}
static void monitor_video_mode_open(bool fb_video_enable)
{
	audio_talk_ctrl ctrl = {{monitor_channel_get() == MON_CH_DOOR_1 ? DEVICE_OUTDOOR_1 : DEVICE_OUTDOOR_2},
							(OPERATION_OPTION(AUDIO_SEND_EN) | OPERATION_OPTION(AUDIO_RECEIVE_EN)),
							AI_AO_C,
							true,
							false,
							monitor_channel_get() == MON_CH_DOOR_1 ? user_data_get()->door1.talk_volume * VOLUME_INTERVAL + VOLUME_MIN : user_data_get()->door2.talk_volume * VOLUME_INTERVAL + VOLUME_MIN};
	audio_talk_open(ctrl);
	Debug("==============monitor_video_mode_open====>>>>\n\n\n");

	extern void video_raw_clear(void);
	video_raw_clear();
	monitor_open(false); // 打开指定通道的监控
	// 这一段代码要放在monitor_open后面，monitor_open内部也调用fb_video_mode_enable函数，因此需要出来再次调用一次fb_video_mode_enable
	fb_video_mode_enable(fb_video_enable && get_video_decode_state());
}

static void monitor_video_mode_close(void)
{
	Debug("==============monitor_video_mode_close====>>>>\n\n\n");
	record_video_stop(0x00); // 停止录像
	fb_video_mode_enable(false);
	monitor_close_1();
	gui_draw_area_set_2();
}

void motion_detect_func(unsigned long arg1, unsigned long arg2)
{
	Debug("==============MOTION_DETECT_FUNC====>>>>\n\n\n");

	// int brightness = 4;
	if (get_outdoor_talk_state(MON_CH_DOOR_1) || get_outdoor_talk_state(MON_CH_DOOR_2) || tuya_monitor_state_get() || tuya_online_clinet_num_get() > 0) // 正在视频对讲其他机子无法操作
	{
		return;
	}

	network_device device = (network_device)arg1;
	if (!((device == DEVICE_OUTDOOR_1) && user_data_get()->door1.motion_sensitivity) && !((device == DEVICE_OUTDOOR_2) && user_data_get()->door2.motion_sensitivity))
	{
		return;
	}

	if (device == DEVICE_OUTDOOR_1)
	{
		monitor_channel_set(MON_CH_DOOR_1); // 选择通道
		// brightness = user_data_get()->door1.brightness;
		motion_record_mode_temp = user_data_get()->door1.motion_record_mode;
	}
	else if (device == DEVICE_OUTDOOR_2)
	{
		monitor_channel_set(MON_CH_DOOR_2);
		// brightness = user_data_get()->door2.brightness;
		motion_record_mode_temp = user_data_get()->door2.motion_record_mode;
	}
	else
	{
		return;
	}

	if (user_data_get()->other.screen_saver == 1 && user_data_get()->other.MD_preview)
	{
		standby_obj_disable();
	}

	// outdoor_order_set(NET_COMMON_PARAM_CAMERA_TUYA);
	// network_cmd_data data;
	// data.cmd = NET_COMMON_CMD_STREAM_STATUS;
	// data.arg1 = get_video_data_display_state() | NET_COMMON_PARAM_CAMERA_TUYA;
	// data.arg2 = 1;//移动侦测开启视频接收
	// data.device = device;
	// network_send_cmd_data(&data);

	if (motion_record_task_t == NULL /* && motion_timeout == motion_timeout_val */)
	{
		motion_record_task_t = lv_task_create(motion_record_task, 500, LV_TASK_PRIO_HIGH, NULL);
		motion_record_task(NULL);
	}

	motion_timeout_val = device == DEVICE_OUTDOOR_1 ? user_data_get()->door1.motion_duration : user_data_get()->door2.motion_duration;
	monitor_video_mode_open(user_data_get()->other.MD_preview);
	motion_detect_event_register(NULL);

	// if(!get_video_data_display_state())
	// {
	// Debug("==============MOTION_DETECT_FUNC====>>>>\n\n\n");
	// 	return;
	// }
	if (user_data_get()->other.MD_preview)
	{
		gui_draw_area_set_1();
		Debug("==================>>>>\n\n\n");
		motion_2_head_create(); // 画UI
		standby_black_screen(false);//backlight_open(true, false, brightness);
		lv_obj_set_click(lv_scr_act(), false);
		standby_bg_disable();
	}
	else
	{
		Debug("==================>>>>\n\n\n");
		motion_timer_task_init(NULL);
		// backlight_open(false,false,user_data_get()->other.brightness);
	}

	if (standby_task_t != NULL)
	{
		lv_task_del(standby_task_t);
		standby_task_t = NULL;
	}
}

CREATE_LAYOUT(standby);
