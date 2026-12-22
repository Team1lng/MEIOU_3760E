#include "tuya_sdk.h"
#include "file_api.h"
#include "ak_thread.h"
#include <stdio.h>
#include "tuya_ipc_api.h"
#include "string.h"
#include "memory.h"
#include "ak_common.h"
#include "network_common.h"
#include "leo_tuya_key_check.h"
#include "tuya_cloud_wifi_defs.h"
#include "tuya_ipc_p2p.h"
#include "wlan.h"
#include "tuya_ipc_stream_storage.h"
#include <sys/types.h>
#include <dirent.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <unistd.h>
#include "../upgrade/upgrade_download.h"
#include "../upgrade/upgrade_process.h"
#include "../../layout/ak_drv_wdt.h"

#define IPC_APP_STORAGE_PATH TUYA_CACHE_PATH
// #define IPC_APP_STORAGE_PATH TUYA_DATA_PATH
#define IPC_APP_UPGRADE_FILE IPC_APP_STORAGE_PATH "two_wire_indoor.updatetemp"
// #define IPC_APP_SD_BASE_PATH "/mnt/tf/"

static char tuya_pid[IPC_PRODUCT_KEY_LEN + 1] = {0};
static char tuya_uuid[IPC_UUID_LEN + 1] = {0};
static char tuya_auth_key[IPC_AUTH_KEY_LEN + 1] = {0};

static bool tuya_sdk_inited = false;

BOOL_T door_lock_state = false;
BOOL_T gate1_lock_state = false;
BOOL_T absent_mod_state = false;
UINT_T system_work_mode = 0;

STATIC OPERATE_RET respone_dp_str(BYTE_T dp_id, CHAR_T *p_val_str)
{
    if (tuya_ipc_get_mqtt_status() == false)
    {
        return -1;
    }
    return tuya_ipc_dp_report(NULL, dp_id, PROP_STR, p_val_str, 1);
}
STATIC OPERATE_RET respone_dp_value(BYTE_T dp_id, INT_T val)
{
    if (tuya_ipc_get_mqtt_status() == false)
    {
        return -1;
    }
    return tuya_ipc_dp_report(NULL, dp_id, PROP_VALUE, &val, 1);
}
STATIC OPERATE_RET respone_dp_bool(BYTE_T dp_id, BOOL_T true_false)
{
    if (tuya_ipc_get_mqtt_status() == false)
    {
        return -1;
    }
    return tuya_ipc_dp_report(NULL, dp_id, PROP_BOOL, &true_false, 1);
}

static void tuya_dp_query_func(const TY_DP_QUERY_S *dp_duery)
{
    /*
     * 此函数基本上没有
     */
    printf("%s:%d %d\n", __func__, __LINE__, dp_duery->cnt);
}

// --------------- DP PROCESS ---------------

#define SWITCH_CHANNEL_CMD_HEAD "{\\\"cmd\\\":1,\\\"cc\\\":1,\\\"chs\\\":["
#define TUYA_CHANNEL_CMD_TAIL "]}\"}"

#define CHANNEL_RESULT_CMD_HEAD "{\\\"res\\\":1,\\\"err\\\":0,\\\"cc\\\":"
#define CHANNEL_RESULT_CMD_TAIL ",\\\"chs\\\":["

#define MON_CH_NONE 0
#define MON_CH_DOOR1 1
#define MON_CH_DOOR2 2
#define MON_CH_CCTV1 3
#define MON_CH_CCTV2 4
#define MON_CH_TOTAL 5
#define TUYA_LANGUAGE_TOTAL 8

static bool video_channel_state[2] = {false, false};
void set_tuya_channel_state(int channel, bool state)
{
    if (channel == MON_CH_DOOR1 || channel == MON_CH_DOOR2)
    {
        if (video_channel_state[channel - 1] != state)
        {
            video_channel_state[channel - 1] = state;
            tuya_channel_valid_report();
        }
    }
}

void set_tuya_work_mode(UINT_T mode)
{
    system_work_mode = mode;
}

static bool monitor_valid_channel_check(char channel)
{

    if (channel == MON_CH_DOOR1 && device_online_state_get(DEVICE_OUTDOOR_1) && device_enable_state_get(DEVICE_OUTDOOR_1))
    {

        return true;
    }
    else if (channel == MON_CH_DOOR2 && device_online_state_get(DEVICE_OUTDOOR_2) && device_enable_state_get(DEVICE_OUTDOOR_2))
    {
        return true;
    }
    else if (channel == MON_CH_CCTV1 && device_enable_state_get(DEVICE_CCTV_1) && device_online_state_get(DEVICE_CCTV_1))
    {
        return true;
    }
    else if (channel == MON_CH_CCTV2 && device_enable_state_get(DEVICE_CCTV_2) && device_online_state_get(DEVICE_CCTV_2))
    {
        return true;
    }
    return false;
}

static int monitor_channel_flag = MON_CH_NONE;

void tuya_current_channel_set(int channel)
{
    monitor_channel_flag = channel;
}

int tuya_current_channel_get(void)
{
    return monitor_channel_flag;
}

static int tuya_current_language = 0;
static int tuya_language_total = 0;
void tuya_set_current_language(int language)
{
    tuya_current_language = language;
}

int tuya_get_current_language(void)
{
    return tuya_current_language;
}
void tuya_language_total_get(int total)
{
    tuya_language_total = total;
}

char ***xls_tuya_str = NULL;
const char **local_tuya_str = NULL;
static bool tuya_valid_channel_get_str(int id, char *str)
{

    char door_dp_str[128] = {0};
    switch (id)
    {
    case 1:
    {
        if (monitor_valid_channel_check(MON_CH_DOOR1) == false)
        {
            return false;
        }

        if ((tuya_current_channel_get() == MON_CH_DOOR1) || (tuya_current_channel_get() == MON_CH_NONE))
        {

// char *tmp_str[TUYA_LANGUAGE_TOTAL] = {
//     "Door1 current", "当前 门口机1", "Aktuelle TÜR1", "דלת נוכחית1", "Aktualne Drzwi 1"};
#ifndef BCOM_OID_VERSION
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 1, xls_tuya_str ? xls_tuya_str[0][tuya_get_current_language()] : "Door1 current");
#else
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 1, *(local_tuya_str + 0 * tuya_language_total + tuya_get_current_language()));
#endif
        }
        else
        {

// char *tmp_str[TUYA_LANGUAGE_TOTAL] = {
//     "Door1", "门口机1", "Türstation 1", "דלת  1", "Drzwi 1"

// };
#ifndef BCOM_OID_VERSION
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 1, xls_tuya_str ? xls_tuya_str[1][tuya_get_current_language()] : "Door1");
#else
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 1, *(local_tuya_str + 1 * tuya_language_total + tuya_get_current_language()));
#endif
        }
    }
    break;
    case 2:
    {
        if (monitor_valid_channel_check(MON_CH_DOOR2) == false)
        {

            printf("\n\r ###############MON_CH_DOOR2#################### \n\r");
            return false;
        }
        if (tuya_current_channel_get() == MON_CH_DOOR2)
        {
// char *tmp_str[TUYA_LANGUAGE_TOTAL] = {
//     "Door2 current", "当前 门口机2", "Aktuelle TÜR1", "דלת נוכחית2", "Aktualne Drzwi 2"};
#ifndef BCOM_OID_VERSION
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 2, xls_tuya_str ? xls_tuya_str[2][tuya_get_current_language()] : "Door2 current");
#else
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 2, *(local_tuya_str + 2 * tuya_language_total + tuya_get_current_language()));
#endif
        }
        else
        {
// char *tmp_str[TUYA_LANGUAGE_TOTAL] = {
//     "Door2", "门口机2", "Türstation 2", "דלת  2", "Drzwi 2"

// };
#ifndef BCOM_OID_VERSION
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 2, xls_tuya_str ? xls_tuya_str[3][tuya_get_current_language()] : "Door2");
#else
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 2, *(local_tuya_str + 3 * tuya_language_total + tuya_get_current_language()));
#endif
        }
    }
    break;
    case 3:
    {
        if (monitor_valid_channel_check(MON_CH_CCTV1) == false)
        {

            printf("\n\r ###############MON_CH_CCTV1#################### \n\r");
            return false;
        }
        if (tuya_current_channel_get() == MON_CH_CCTV1)
        {
// char *tmp_str[TUYA_LANGUAGE_TOTAL] = {
//     "Current Camera1", "当前摄像机1", "Aktuelle Kamera1", "מצלמה נוכחית1", "Aktualna kamera1"};
#ifndef BCOM_OID_VERSION
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 3, xls_tuya_str ? xls_tuya_str[4][tuya_get_current_language()] : "Current Camera1");
#else
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 3, *(local_tuya_str + 4 * tuya_language_total + tuya_get_current_language()));
#endif
        }
        else
        {
// char *tmp_str[TUYA_LANGUAGE_TOTAL] = {
//     "Camera1", "摄像机1", "Kamera 1", "מצלמה1", "Kamera 1"};
#ifndef BCOM_OID_VERSION
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 3, xls_tuya_str ? xls_tuya_str[5][tuya_get_current_language()] : "Camera1");
#else
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 3, *(local_tuya_str + 5 * tuya_language_total + tuya_get_current_language()));
#endif
        }
    }
    break;
    case 4:
    {
        if (monitor_valid_channel_check(MON_CH_CCTV2) == false)
        {

            printf("\n\r ###############MON_CH_CCTV2#################### \n\r");
            return false;
        }
        if (tuya_current_channel_get() == MON_CH_CCTV2)
        {
// char *tmp_str[TUYA_LANGUAGE_TOTAL] = {
//     "Current Camera2", "当前摄像机2", "Aktuelle Kamera2", "מצלמה נוכחית2", "Aktualna kamera2"};
#ifndef BCOM_OID_VERSION
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 4, xls_tuya_str ? xls_tuya_str[6][tuya_get_current_language()] : "Current Camera2");
#else
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 4, *(local_tuya_str + 6 * tuya_language_total + tuya_get_current_language()));
#endif
        }
        else
        {
// char *tmp_str[TUYA_LANGUAGE_TOTAL] = {
//     "Camera2", "摄像机2", "Kamera 2", "מצלמה2", "Kamera 2"};
#ifndef BCOM_OID_VERSION
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 4, xls_tuya_str ? xls_tuya_str[7][tuya_get_current_language()] : "Camera2");
#else
            sprintf(door_dp_str, "{\\\"id\\\":%d,\\\"n\\\":\\\"%s\\\"},", 4, *(local_tuya_str + 7 * tuya_language_total + tuya_get_current_language()));
#endif
        }
    }
    break;
    default:
        return false;
        break;
    }
    strcpy(str, door_dp_str);
    return true;
}

static bool tuya_check_channel_valid(int channel)
{

    if ((channel < 1) || (channel > 4))
    {
        return false;
    }
    if ((channel == 1) && (monitor_valid_channel_check(MON_CH_DOOR1) == false))
    {
        return false;
    }
    if ((channel == 2) && (monitor_valid_channel_check(MON_CH_DOOR2) == false))
    {
        return false;
    }
    if ((channel == 3) && (monitor_valid_channel_check(MON_CH_CCTV1) == false))
    {
        return false;
    }
    if ((channel == 4) && (monitor_valid_channel_check(MON_CH_CCTV2) == false))
    {
        return false;
    }
    return true;
}

int tuya_switch_channel_upload_results(int channel)
{

    char dp_result_str[512] = {0};
    sprintf(dp_result_str, "%s%d%s", CHANNEL_RESULT_CMD_HEAD, channel, CHANNEL_RESULT_CMD_TAIL);

    bool is_valid_channel = false;

    char door_str[128] = {0};
    for (int i = 1; i < 5; i++)
    {

        memset(door_str, 0, sizeof(door_str));
        if (tuya_valid_channel_get_str(i, door_str) == true)
        {
            strcat(dp_result_str, door_str);
            is_valid_channel = true;
        }
    }
    if (is_valid_channel == false)
    {
        return -1;
    }

    dp_result_str[strlen(dp_result_str) - 1] = '\0';
    strcat(dp_result_str, TUYA_CHANNEL_CMD_TAIL);
    return respone_dp_str(BCOMTECH_DP_SWITCH_CHANNEL, dp_result_str);
}

/************************************************************************************************************
PULL CMD FORMAT:
{"cmd":1,"cc":1,"chs":[
 {"id":1,"n":"door1"},
 {"id":2,"n":"door2"},
 {"id":3,"n":"CCTV1"},
 {"id":4,"n":"CCTV2"}]}

PUSH CMD FORMAT:
"{\\\"res\\\":1,\\\"err\\\":0,\\\"cc\\\":1,\\\"chs\\\":[
 {\\\"id\\\":1,\\\"n\\\":\\\"door1\\\"},
 {\\\"id\\\":2,\\\"n\\\":\\\"door2\\\"},
 {\\\"id\\\":3,\\\"n\\\":\\\"CCTV1\\\"},
 {\\\"id\\\":4,\\\"n\\\":\\\"CCTV2\\\"}]}\"}"
************************************************************************************************************/

static int tuya_channel_change(TY_OBJ_DP_S *dp)
{

    char *down_head_str = {"{\"cmd\":1,\"cc\":"};
    if (strncmp(dp->value.dp_str, down_head_str, strlen(down_head_str)) != 0)
    {
        printf("String error \n\r");
        return -1;
    }
    int channel_id = dp->value.dp_str[strlen(down_head_str)] - 48;
    printf("%s===================+>%d=%d\n", __func__, __LINE__, channel_id);
    if (tuya_check_channel_valid(channel_id) == false)
    {
        return -1;
    }
    printf("%s===================+>%d\n", __func__, __LINE__);
    extern bool tuya_monitor_swap_event(int ch);
    tuya_monitor_swap_event(channel_id);
    return 0;
}

int tuya_channel_valid_report(void)
{

    if (tuya_sdk_inited == false)
    {
        return -1;
    }

    char dp_str[512] = {0};
    char door_str[128] = {0};
    bool is_valid_channel = false;
    char cmd_head[128] = {0};
    int curr_ch = 0;
    for (int i = MON_CH_DOOR1; i < MON_CH_TOTAL; i++)
    {
        memset(door_str, 0, sizeof(door_str));
        if (tuya_valid_channel_get_str(i, door_str) == true)
        {
            curr_ch++;
            if (tuya_current_channel_get() == i)
                break;
        }
    }
    sprintf(cmd_head, "{\\\"cmd\\\":1,\\\"cc\\\":%d,\\\"chs\\\":[", curr_ch);
    strcpy(dp_str, cmd_head);
    for (int i = MON_CH_DOOR1; i < MON_CH_TOTAL; i++)
    {

        memset(door_str, 0, sizeof(door_str));
        if (tuya_valid_channel_get_str(i, door_str) == true)
        {
            strcat(dp_str, door_str);
            is_valid_channel = true;
        }
    }
    if (is_valid_channel == false)
    {
        return -1;
    }
    dp_str[strlen(dp_str) - 1] = '\0';
    strcat(dp_str, TUYA_CHANNEL_CMD_TAIL);
    printf("BCOMTECH_DP_SWITCH_CHANNEL  => :%s\n\r", dp_str);
    return respone_dp_str(BCOMTECH_DP_SWITCH_CHANNEL, dp_str);
}

VOID IPC_APP_report_sd_format_status(INT_T status)
{
    printf("IPC_APP_report_sd_format_status :%d%%\n", status);
    respone_dp_value(TUYA_DP_SD_FORMAT_STATUS_ONLY_GET, status);
}

INT_T IPC_APP_get_sd_status(VOID)
{
    /* SD card status, VALUE type, 1-normal, 2-anomaly, 3-insufficient space, 4-formatting, 5-no SD card */
    /* Developer needs to return local SD card status */
    // TODO
    //  printf("curr g_demo_sd_status:%d \r\n", g_demo_sd_status);
    extern E_SD_STATUS tuya_ipc_sd_get_status(VOID);
    return (INT_T)tuya_ipc_sd_get_status();
}

/*************************************************************************
 * @brief  涂鸦获取SD卡格式化进度
 * @date   2022-12-7 17:31
 * @author WQS
 **************************************************************************/
STATIC VOID handle_DP_SD_FORMAT_STATUS_ONLY_GET(IN TY_OBJ_DP_S *p_obj_dp)
{
    extern INT_T IPC_APP_get_sd_format_status(VOID);
    INT_T progress = IPC_APP_get_sd_format_status();
    respone_dp_value(TUYA_DP_SD_FORMAT_STATUS_ONLY_GET, progress);
}

VOID handle_DP_SD_STORAGE_ONLY_GET(IN TY_OBJ_DP_S *p_obj_dp)
{
    CHAR_T tmp_str[100] = {0};

    UINT_T total;
    UINT_T used;
    UINT_T empty;
    extern VOID tuya_ipc_sd_get_capacity(UINT_T * p_total, UINT_T * p_used, UINT_T * p_free);
    tuya_ipc_sd_get_capacity(&total, &used, &empty);

    extern void get_SD_space(unsigned long *bavail, unsigned long *disk_all_space);
    unsigned long bavail, disk_all_space;
    get_SD_space(&bavail, &disk_all_space);
    UINT_T tuya_all, tuya_free;
    tuya_all = disk_all_space * 1024;
    tuya_free = bavail * 1024;
    printf("p_total:%u,p_free:%u\n", tuya_all, tuya_free);
    // total *= 1024;
    // used *= 1024;
    // empty *= 1024;
    //"total capacity|Current usage|remaining capacity"
    snprintf(tmp_str, 100, "%u|%u|%u", total + tuya_all, used + (tuya_all - tuya_free), empty + tuya_free);
    printf("handle_DP_SD_STORAGE_ONLY_GET id:109 : %d | %d | %d\n", total + tuya_all, used + (tuya_all - tuya_free), empty + tuya_free);
    respone_dp_str(TUYA_DP_SD_STORAGE_ONLY_GET, tmp_str);
}

STATIC VOID handle_DP_SD_FORMAT(IN TY_OBJ_DP_S *p_obj_dp)
{
    extern VOID IPC_APP_format_sd_card(VOID);
    IPC_APP_format_sd_card();
    respone_dp_bool(TUYA_DP_SD_FORMAT, TRUE);
}

int tuya_dp_138_response_light_switch(BOOL_T state)
{

    if (tuya_sdk_inited == false)
    {
        return -1;
    }
    BOOL_T param = state;
    return respone_dp_bool(BCOMTECH_DP_LIGHT, param);
}

static int tuya_dp_138_accessory_light(TY_OBJ_DP_S *dp)
{

    if (dp == NULL || (dp->type != PROP_BOOL))
    {
        printf("Error! type invalid %d \n\r", dp->type);
        return -1;
    }
    extern bool tuya_monitor_light_event(bool state);
    tuya_monitor_light_event(dp->value.dp_bool);
    return 0;
}

static int tuya_dp_148_accessory_lock(TY_OBJ_DP_S *dp)
{
    if (dp == NULL || (dp->type != PROP_BOOL))
    {
        printf("Error! type invalid %d \n\r", dp->type);
        return -1;
    }
    // printf("%s,%d\n", __func__, __LINE__);
    bool tuya_unlock_event(bool state, tuya_event event);
    tuya_unlock_event(dp->value.dp_bool, TUYA_EVENT_OPEN_LOCK);
    return 0;
}

int tuya_dp_148_response_accessory_lock(BOOL_T state)
{
    printf("tuya_dp_148_response_accessory_lock:%d\n\n", state);
    door_lock_state = state;
    if (tuya_sdk_inited == false)
    {
        return -1;
    }
    BOOL_T param = state;
    return respone_dp_bool(BCOMTECH_DP_OUTDOOR_LOCK, param);
}

static int tuya_dp_189_work_mode(TY_OBJ_DP_S *dp)
{

    if (dp == NULL || (dp->type != PROP_ENUM))
    {
        printf("Error! type invalid %d \n\r", dp->type);
        return -1;
    }
    extern bool tuya_work_mode_switch_event(UINT_T mode);
    tuya_work_mode_switch_event(dp->value.dp_enum);
    return 0;
}

int tuya_dp_189_response_work_mode(UINT_T mode)
{
    system_work_mode = mode;
    if (tuya_sdk_inited == false)
    {
        return -1;
    }
    const char *param[3] = {"0", "1", "2"};
    printf("tuya_dp_189_response_work_mode:%s\n\r", param[mode]);
    return tuya_ipc_dp_report(NULL, BCOMTECH_DP_WORK_MODE, PROP_ENUM, (void *)param[mode], 1);
}

int tuya_dp_232_response_outdoor_gate1(BOOL_T state)
{
    printf("tuya_dp_232_response_outdoor_gate1:%d\n\n", state);
    gate1_lock_state = state;
    if (tuya_sdk_inited == false)
    {
        return -1;
    }
    BOOL_T param = state;
    return respone_dp_bool(BCOMTECH_DP_OUTDOOR_GATE1, param);
}

static int tuya_dp_232_outdoor_gate1(TY_OBJ_DP_S *dp)
{

    if (dp == NULL || (dp->type != PROP_BOOL))
    {
        printf("Error! type invalid %d \n\r", dp->type);
        return -1;
    }
    bool tuya_unlock_event(bool state, tuya_event event);
    tuya_unlock_event(dp->value.dp_bool, TUYA_EVENT_OPEN_GATE1);
    return 0;
}

int tuya_dp_233_response_gate2(BOOL_T state)
{

    if (tuya_sdk_inited == false)
    {
        return -1;
    }
    BOOL_T param = state;
    return respone_dp_bool(BCOMTECH_DP_INDORR_GATE2, param);
}

static int tuya_dp_233_open_gate2(TY_OBJ_DP_S *dp)
{

    if (dp == NULL || (dp->type != PROP_BOOL))
    {
        printf("Error! type invalid %d \n\r", dp->type);
        return -1;
    }
    extern bool tuya_monitor_gate2_event(bool state);
    tuya_monitor_gate2_event(dp->value.dp_bool);
    return 0;
}

static int tuya_dp_234_lock_support(TY_OBJ_DP_S *dp)
{

    if (dp == NULL || (dp->type != PROP_BOOL))
    {
        printf("Error! type invalid %d \n\r", dp->type);
        return -1;
    }

    //   tuya_monitor_absent_mode_event(dp->value.dp_bool);
    return 0;
}

int tuya_dp_234_response_lock_support(void)
{
    // bool get_p2p_online_status(void);
    // if(get_p2p_online_status() == false)
    // {
    //     printf(" mqtt is off-line now\n");
    //     return false;
    // }

    char *str = "148,232";
    int ret = 0;

    printf(" tuya_dp_234_response_lock_support %s\n", str);
    if ((ret = respone_dp_str(BCOMTECH_DP_LOCK_SUPPORT, str)) != OPRT_OK)
    {
        printf(" dp BCOMTECH_DP_ACCESS_LOCK_SUPPORT report %s failed\n", str);
        usleep(1000 * 1000);
    }
    return true;
}

static int tuya_dp_235_atmosphere(TY_OBJ_DP_S *dp)
{

    if (dp == NULL || (dp->type != PROP_BOOL))
    {
        printf("Error! type invalid %d \n\r", dp->type);
        return -1;
    }
    printf("%s ==========>%d\n", __func__, dp->value.dp_bool);
    extern bool tuya_event_atmosphere(bool);
    tuya_event_atmosphere(dp->value.dp_bool);
    return 0;
}

int tuya_dp_235_response_atmosphere(BOOL_T state)
{
    printf("tuya_dp_235_response_atmosphere:%d\n\n", state);
    if (tuya_sdk_inited == false)
    {
        return -1;
    }
    BOOL_T param = state;
    return respone_dp_bool(BCOMTECH_DP_ATMOSPHERE, param);
}

static int tuya_dp_236_screenshot(TY_OBJ_DP_S *dp)
{

    if (dp == NULL || (dp->type != PROP_BOOL))
    {
        printf("Error! type invalid %d \n\r", dp->type);
        return -1;
    }
    printf("%s ==========>%d\n", __func__, dp->value.dp_bool);
    extern bool tuya_screenshot_event(void);
    tuya_screenshot_event();
    return 0;
}

int tuya_dp_236_response_screenshot(BOOL_T state)
{

    if (tuya_sdk_inited == false)
    {
        return -1;
    }
    BOOL_T param = state;
    return respone_dp_bool(BCOMTECH_DP_DEVICE_SCREENSHOT, param);
}

int tuya_dp_237_response_doorbell(BOOL_T state)
{
    printf("tuya_dp_237_response_doorbell:%d\n\n", state);
    if (tuya_sdk_inited == false)
    {
        return -1;
    }
    BOOL_T param = state;
    return respone_dp_bool(BCOMTECH_DP_DOORBELL, param);
}

int tuya_dp_uploads_security_msg(char id, char *data, int size)
{

    NOTIFICATION_NAME_E name;
    if (id == 1)
    {
        name = NOTIFICATION_NAME_IO_ALARM;
    }
    if (id == 2)
    {
        name = NOTIFICATION_NAME_USER_IO;
    }
    tuya_ipc_notify_with_event(data, size, NOTIFICATION_CONTENT_JPEG, name);
    return 1;
}

static void tuya_dp_handle_func(const TY_RECV_OBJ_DP_S *dp_rev)
{
    TY_OBJ_DP_S *dp_data = (TY_OBJ_DP_S *)(dp_rev->dps);
    printf("\n\r \033[33m TUYA: dpid:%d type:%d time:%d  ",
           dp_data->dpid,
           dp_data->type,
           dp_data->time_stamp);
    if (dp_data->type == PROP_BOOL)
    {
        printf("\033[33m  value:%d \033[37m \r\n", dp_data->value.dp_bool);
    }
    else if (dp_data->type == PROP_VALUE)
    {
        printf("\033[33m  value:%d \033[37m \r\n", dp_data->value.dp_value);
    }
    else if (dp_data->type == PROP_STR)
    {
        printf("\033[33m  value:%s \033[37m \r\n", dp_data->value.dp_str);
    }
    else if (dp_data->type == PROP_ENUM)
    {
        printf("\033[33m  value:%d \033[37m \r\n", dp_data->value.dp_enum);
    }
    switch (dp_data->dpid)
    {
    case TUYA_DP_SD_STORAGE_ONLY_GET: ///
        printf("TUYA_DP_SD_STORAGE_ONLY_GET =================+++>\n");
        handle_DP_SD_STORAGE_ONLY_GET(NULL);
        break;
    case TUYA_DP_SD_STATUS_ONLY_GET: ///
        printf("TUYA_DP_SD_STATUS_ONLY_GET =================+++>\n");
        respone_dp_value(TUYA_DP_SD_STATUS_ONLY_GET, IPC_APP_get_sd_status());
        handle_DP_SD_STORAGE_ONLY_GET(NULL);
        break;
    case TUYA_DP_SD_FORMAT:
        printf("TUYA_DP_SD_FORMAT =================+++>\n");
        handle_DP_SD_FORMAT(NULL);
        break;
    case TUYA_DP_SD_FORMAT_STATUS_ONLY_GET:
        printf("TUYA_DP_SD_FORMAT_STATUS_ONLY_GET =================+++>\n");
        handle_DP_SD_FORMAT_STATUS_ONLY_GET(NULL);
        break;
    case BCOMTECH_DP_REBOOT_SYSTEM:
    {
        
        printf("BCOMTECH_DP_REBOOT_SYSTEM =================+++>\n");
        extern void backlight_open(bool enable, bool is_monitor, int brightness);
        backlight_open(false, false, 0);
        extern int lcd_reset_pin_higt(void);
        lcd_reset_pin_higt(); /* 防止上电复位失败 */
        ak_sleep_ms(100);
        system("reboot");
    }
        break;
    case BCOMTECH_DP_LIGHT: ///
        printf("BCOMTECH_DP_LIGHT =================+++>\n");
        tuya_dp_138_accessory_light(dp_data);
        break;

    case BCOMTECH_DP_DOORBELL: /// UPLOAD
        // tuya_ipc_door_bell_press(DOORBELL_AC, NULL, NULL, NOTIFICATION_CONTENT_JPEG);
        break;
    case BCOMTECH_DP_OUTDOOR_LOCK:
        printf("BCOMTECH_DP_OUTDOOR_LOCK =================+++>\n");
        tuya_dp_148_accessory_lock(dp_data);
        break;
    case BCOMTECH_DP_INDORR_GATE2:
        tuya_dp_233_open_gate2(dp_data);
        printf("BCOMTECH_DP_INDORR_GATE2 =================+++>\n");
        break;
    case BCOMTECH_DP_OUTDOOR_GATE1:
        tuya_dp_232_outdoor_gate1(dp_data);
        printf("BCOMTECH_DP_OUTDOOR_GATE1 =================+++>\n");
        break;
    case BCOMTECH_DP_PICTURE: /// UPLOAD
        break;
    case BCOMTECH_DP_WORK_MODE:
        printf("BCOMTECH_DP_WORK_MODE =================+++>\n");
        tuya_dp_189_work_mode(dp_data);
        break;
    case BCOMTECH_DP_ALARM_MSG: /// UPLOAD
        break;
    case BCOMTECH_DP_SWITCH_CHANNEL:
        printf("BCOMTECH_DP_SWITCH_CHANNEL =================+++>\n");
        extern void tuya_ipc_ring_buffer_video_release_data(void);
        bool get_p2p_online_status(void);
        // if(get_p2p_online_status())
        // {
        //     ipc_app_sync_utc_time();
        //     tuya_ipc_ring_buffer_video_release_data();
        // }
        tuya_channel_change(dp_data);
        break;
    case BCOMTECH_DP_LOCK_SUPPORT:
        printf("BCOMTECH_DP_LOCK_SUPPORT =================+++>\n");
        tuya_dp_234_lock_support(dp_data);
        break;
    case BCOMTECH_DP_ATMOSPHERE:
        printf("BCOMTECH_DP_ATMOSPHERE =================+++>\n");
        tuya_dp_235_atmosphere(dp_data);
        break;
    case BCOMTECH_DP_DEVICE_SCREENSHOT:
        printf("BCOMTECH_DP_DEVICE_SCREENSHOT =================+++>\n");
        tuya_dp_236_screenshot(dp_data);
        break;
    default:
        break;
    }
}

static bool p2p_online = false;
bool get_p2p_online_status(void)
{
    return p2p_online;
}

static OPERATE_RET TUYA_APP_Init_Stream_Storage(void);
static bool tuya_app_enable_p2p_func(void)
{
    if (p2p_online == true)
    {
        return true;
    }
    OPERATE_RET ret = TUYA_APP_Init_Stream_Storage();
    if (ret != OPRT_OK)
    {
        printf("Init Main Video Stream_Storage Fail. %d", ret);
        // return OPRT_COM_ERROR;
    }
    extern OPERATE_RET TUYA_APP_Enable_P2PTransfer(IN UINT_T max_users);
    TUYA_APP_Enable_P2PTransfer(4);
    tuya_ipc_upload_skills();
    // tuya_channel_valid_report();
    tuya_dp_148_response_accessory_lock(door_lock_state);
#if defined(MEIOU_VERSION)
    tuya_dp_232_response_outdoor_gate1(gate1_lock_state);
    tuya_dp_234_response_lock_support();
#endif
    // tuya_dp_189_response_work_mode(system_work_mode);
    // tuya_dp_234_response_lock_support(absent_mod_state);
    return true;
}

bool is_tuya_sdk_inited(void)
{
    return tuya_sdk_inited;
}

bool is_online_tuya_cloud(void)
{
    if (tuya_sdk_inited == false)
    {
        return false;
    }
    return tuya_ipc_get_mqtt_status() ? true : false;
}

int is_tuya_cloud_connected_num(void)
{
    if (is_online_tuya_cloud() == false)
    {
        return -1;
    }

    return tuya_ipc_get_client_online_num();
}

#include "tuya_ipc_stream_storage.h"
#include "tuya_stream_storage.h"
static OPERATE_RET TUYA_APP_Init_Stream_Storage(void)
{
    IPC_MEDIA_INFO_S info;
    memset(&info, 0, sizeof(IPC_MEDIA_INFO_S));
    info.channel_enable[E_CHANNEL_VIDEO_MAIN] = TRUE;                 /* Whether to enable local HD video streaming */
    info.video_fps[E_CHANNEL_VIDEO_MAIN] = 25;                        /* FPS */
    info.video_gop[E_CHANNEL_VIDEO_MAIN] = 25 * 2;                    /* GOP */
    info.video_bitrate[E_CHANNEL_VIDEO_MAIN] = TUYA_VIDEO_BITRATE_2M; /* Rate limit */
    info.video_width[E_CHANNEL_VIDEO_MAIN] = 1920;                    /* Single frame resolution of width*/
    info.video_height[E_CHANNEL_VIDEO_MAIN] = 1080;                   /* Single frame resolution of height */
    info.video_freq[E_CHANNEL_VIDEO_MAIN] = 90000;                    /* Clock frequency */
    info.video_codec[E_CHANNEL_VIDEO_MAIN] = TUYA_CODEC_VIDEO_H264;   /* Encoding format */

    /* Audio stream configuration.
    Note: The internal P2P preview, cloud storage, and local storage of the SDK are all use E_CHANNEL_AUDIO data. */
    info.channel_enable[E_CHANNEL_AUDIO] = TRUE;                   /* Whether to enable local sound collection */
    info.audio_codec[E_CHANNEL_AUDIO] = TUYA_CODEC_AUDIO_PCM;      // TUYA_CODEC_AUDIO_PCM; //TUYA_CODEC_AUDIO_PCM /* Encoding format */
    info.audio_sample[E_CHANNEL_AUDIO] = TUYA_AUDIO_SAMPLE_16K;    // TUYA_AUDIO_SAMPLE_8K /* Sampling Rate */
    info.audio_databits[E_CHANNEL_AUDIO] = TUYA_AUDIO_DATABITS_16; /* Bit width */
    info.audio_channel[E_CHANNEL_AUDIO] = TUYA_AUDIO_CHANNEL_MONO; // TUYA_AUDIO_CHANNEL_MONO;/* channel */
    info.audio_fps[E_CHANNEL_AUDIO] = 32;                          /* Fragments per second */
    int ret = tuya_ipc_ss_init(TUYA_SD_PATH "/", &info, 1400, NULL);
    if (ret == OPRT_OK)
        tuya_ipc_ss_set_write_mode(tuya_ipc_sd_get_mode_config());
    tuya_stream_storage_init();
    return ret;
}

extern OPERATE_RET ipc_app_sync_utc_time(VOID);

static void tuya_status_change_func(const BYTE_T stat)
{
    printf("%s:%d status change:%d \n", __func__, __LINE__, stat);
    switch (stat)
    {
    case STAT_UNPROVISION:
        // tuya_dp_235_response_atmosphere(BOOL_T state);
        break;
    case STAT_CLOUD_CONN:
    case STAT_MQTT_ONLINE:
        //	case GB_STAT_CLOUD_CONN:
        ipc_app_sync_utc_time();
        tuya_app_enable_p2p_func();
        p2p_online = true;

        printf("\n\r============= mqtt is online =================\r\n");

        break;
    case WF_START_AP_ONLY:
    case STAT_MQTT_OFFLINE:
    {
        bool was_online = p2p_online;
        p2p_online = false;
        if (stat == STAT_MQTT_OFFLINE && was_online && Wlan0UsesRtl8188())
        {
            extern bool tuya_mqtt_offline_event(void);
            tuya_mqtt_offline_event();
        }
        printf("\n\r============= mqtt is off =================\r\n");
        break;
    }
    default:
        printf("get status change stat %d\n", stat);
        break;
    }
}

static void tuya_reboot_func(void)
{
    printf("%s:%d status reboot\n", __func__, __LINE__);
}

static void tuya_rest_system_func(GW_RESET_TYPE_E type)
{
    printf("reset ipc success. please restart the ipc %d\n", type);

    system("rm -rf " IPC_APP_STORAGE_PATH "*");

    extern void backlight_open(bool enable, bool is_monitor, int brightness);
    backlight_open(false, false, 0);
    extern int lcd_reset_pin_higt(void);
    lcd_reset_pin_higt(); /* 防止上电复位失败 */
    ak_sleep_ms(100);
    system("reboot");
}

/* OTA: only the bounded APP package is accepted without SD storage. */
static pthread_mutex_t ota_mutex = PTHREAD_MUTEX_INITIALIZER;
static meiou_download *ota_download;
static uintptr_t ota_generation;
static bool ota_busy;
static bool ota_cleanup_pending;

/* Called with ota_mutex held. Claim the same cross-process lock used by the
 * launcher before removing this generation's complete temporary package. */
static bool ota_discard_completed(void)
{
    bool removed;
    if (!ota_cleanup_pending)
        return true;
    if (mkdir("/tmp/meiou-upgrade.lock", 0700) != 0)
        return false;
    removed = unlink(MEIOU_OTA_PATH) == 0 || errno == ENOENT;
    if (rmdir("/tmp/meiou-upgrade.lock") != 0)
        return false;
    if (removed)
        ota_cleanup_pending = false;
    return removed;
}

static int run_upgrade_program(const char *program, const char *option,
                               const char *mode, const char *path)
{
    char *with_option[] = {(char *)program, (char *)option, (char *)mode, (char *)path, NULL};
    char *plain[] = {(char *)program, (char *)mode, (char *)path, NULL};
    return meiou_upgrade_run(program, option ? with_option : plain);
}

VOID IPC_APP_upgrade_notify_cb(IN CONST FW_UG_S *fw,
                               IN CONST INT_T download_result,
                               IN PVOID_T pri_data)
{
    meiou_download *download;
    int completed;
    (void)fw;
    pthread_mutex_lock(&ota_mutex);
    if ((uintptr_t)pri_data != ota_generation || !ota_download)
    {
        pthread_mutex_unlock(&ota_mutex);
        return;
    }
    download = ota_download;
    ota_download = NULL;
    pthread_mutex_unlock(&ota_mutex);

    completed = meiou_download_finish(download, download_result == OPRT_OK) == 0;
    if (completed &&
        run_upgrade_program(MEIOU_UPGRADE_ENGINE, "--check", "app", MEIOU_OTA_PATH) == 0)
    {
        /* Only hand off a watchdog that the app was built to start. */
#if !MEIOU_DISABLE_WATCHDOG
        if (ak_drv_wdt_close() == 0)
#endif
        {
            /* The launcher only returns on a failure before quiescing the system.
             * Once flashing starts it retains its independent recovery runtime. */
            run_upgrade_program(MEIOU_UPGRADE_LAUNCH, NULL, "app", MEIOU_OTA_PATH);
#if !MEIOU_DISABLE_WATCHDOG
            ak_drv_wdt_open(10); /* Restore the UI watchdog on launcher failure. */
#endif
        }
    }
    pthread_mutex_lock(&ota_mutex);
    ota_cleanup_pending = completed;
    ota_busy = !ota_discard_completed();
    pthread_mutex_unlock(&ota_mutex);
    printf("OTA not applied; application remains active\n");
}

OPERATE_RET IPC_APP_get_file_data_cb(IN CONST FW_UG_S *fw,
                                     IN CONST UINT_T total_len,
                                     IN CONST UINT_T offset,
                                     IN CONST BYTE_T *data,
                                     IN CONST UINT_T len,
                                     OUT UINT_T *remain_len,
                                     IN PVOID_T pri_data)
{
    int result = -1;
    (void)fw;
    if (!remain_len)
        return OPRT_INVALID_PARM;
    *remain_len = len;
    pthread_mutex_lock(&ota_mutex);
    if ((uintptr_t)pri_data == ota_generation && ota_download)
        result = meiou_download_write(ota_download, total_len, offset, data, len);
    pthread_mutex_unlock(&ota_mutex);
    if (result != 0)
        return OPRT_WRITE_FILE_FAILED;
    *remain_len = 0;
    /* Completion is reported by rebooting into the new firmware, not by download. */
    if (total_len)
        tuya_ipc_upgrade_progress_report((UINT_T)(((uint64_t)offset + len) * 90 / total_len));
    return OPRT_OK;
}

static void tuya_upgrade_info_func(const FW_UG_S *fw)
{
    uintptr_t generation;
    OPERATE_RET result;
    if (!fw)
        return;
    pthread_mutex_lock(&ota_mutex);
    /* An unrelated launcher may have held the lock when cleanup was requested.
     * Retry cleanup when it releases the lock instead of wedging OTA until reboot. */
    if (ota_busy && !ota_download && ota_cleanup_pending && ota_discard_completed())
        ota_busy = false;
    if (ota_busy || access("/tmp/meiou-upgrade.lock", F_OK) == 0)
    {
        pthread_mutex_unlock(&ota_mutex);
        printf("OTA already active\n");
        return;
    }
    ota_download = meiou_download_begin(MEIOU_OTA_PATH, fw->file_size);
    if (!ota_download)
    {
        pthread_mutex_unlock(&ota_mutex);
        printf("OTA rejected: invalid size, insufficient space, or partial download exists\n");
        return;
    }
    ota_busy = true;
    if (++ota_generation == 0)
        ++ota_generation;
    generation = ota_generation;
    pthread_mutex_unlock(&ota_mutex);
    result = tuya_ipc_upgrade_sdk(fw, IPC_APP_get_file_data_cb,
                                 IPC_APP_upgrade_notify_cb, (PVOID_T)generation);
    if (result != OPRT_OK)
    {
        pthread_mutex_lock(&ota_mutex);
        if (generation == ota_generation && ota_download)
        {
            meiou_download_finish(ota_download, 0);
            ota_download = NULL;
            ota_busy = false;
        }
        pthread_mutex_unlock(&ota_mutex);
    }
}

static bool tuya_sdk_start(void)
{
    TUYA_IPC_ENV_VAR_S env;

    memset(&env, 0, sizeof(TUYA_IPC_ENV_VAR_S));

    if(access(IPC_APP_STORAGE_PATH, F_OK))
    {
        mkdir(IPC_APP_STORAGE_PATH, 0777);
    }

    strcpy(env.storage_path, IPC_APP_STORAGE_PATH);
    strcpy(env.product_key, tuya_pid);
    strcpy(env.uuid, tuya_uuid);
    strcpy(env.auth_key, tuya_auth_key);
    strcpy(env.dev_sw_version, IPC_APP_VERSION);
    strcpy(env.dev_serial_num, "tuya_ipc");

    env.dev_obj_dp_cb = tuya_dp_handle_func;
    env.dev_dp_query_cb = tuya_dp_query_func;

    env.status_changed_cb = tuya_status_change_func;

    env.gw_ug_cb = tuya_upgrade_info_func;

    env.gw_restart_cb = tuya_reboot_func;
    env.gw_rst_cb = tuya_rest_system_func;

    // extern void p2p_ringbuffer_init(void);
    // p2p_ringbuffer_init();

    env.mem_save_mode = false; /* true;//false; */
    tuya_ipc_init_sdk(&env);

    tuya_ipc_start_sdk(WIFI_INIT_NULL, NULL);

    printf("%s\n", tuya_ipc_get_sdk_info());
    // tuya_ipc_set_log_attr(4,NULL);  // 设置涂鸦打印等级
    return true;
}

bool wifi_work_restart(void)
{
    // create_check_wlan_task();
    return true;
}
#if 0
OPERATE_RET http_gw_ipc_custom_msg(IN CONST CHAR_T *api_name, IN CONST CHAR_T *api_version, IN CONST CHAR_T *message, OUT cJSON **result);
static tuya_api_weather tuya_api_werather_const = {0};
tuya_api_weather *tuya_weather_get(void)
{

	return &tuya_api_werather_const;
}
static bool _tuya_api_weather_get(tuya_api_weather *nm)
{
	cJSON *result = NULL;
    cJSON *result1 = NULL;
	if (http_gw_ipc_custom_msg("tuya.device.public.data.get", "1.0", "{\"codes\":[\"w.conditionNum\", \"w.temp\", \"w.humidity\", \"w.pressure\", \"w.pm10\", \"w.pm25\", \"w.thigh\", \"w.tlow\"]}", &result))
	{
        printf("http_gw_ipc_custom_msg======================>fail\n");
		return false;
	}
	if (http_gw_ipc_custom_msg("tuya.device.public.data.get", "1.0", "{\"codes\":[ \"c.city\"]}", &result1))
	{
        printf("http_gw_ipc_custom_msg======================>fail\n");
		return false;
	}
	cJSON *data_json = cJSON_GetArrayItem(result, 0);
    printf("%s  \n", cJSON_Print(cJSON_Parse(cJSON_Print(data_json))));
    
	cJSON *condition_json = cJSON_GetArrayItem(data_json, 0);
	cJSON *temp_json = cJSON_GetArrayItem(data_json, 1);
	cJSON *humidity_json = cJSON_GetArrayItem(data_json, 2);
	cJSON *pressure_json = cJSON_GetArrayItem(data_json, 3);
	cJSON *pm10_json = cJSON_GetArrayItem(data_json, 4);
	cJSON *pm25_json = cJSON_GetArrayItem(data_json, 5);
	cJSON *thigh_json = cJSON_GetArrayItem(data_json, 6);
	cJSON *tlow_json = cJSON_GetArrayItem(data_json, 7);

    if(temp_json != NULL)
    {
        sscanf(cJSON_Print(temp_json), "%d", &(nm->temp));
        printf("_tuya_api_weather_get======================>temp:%d\n",nm->temp);

    }

    if(condition_json != NULL)
    {
        sscanf(cJSON_Print(condition_json), "\"%d\"", &(nm->condition));
        printf("_tuya_api_weather_get======================>condition:%d\n",nm->condition);
    }

    if(humidity_json)
    {
        sscanf(cJSON_Print(humidity_json), "%d", &(nm->humidity));
        printf("_tuya_api_weather_get======================>humidity:%d\n",nm->humidity);
    }

    if(pressure_json)
    {
        sscanf(cJSON_Print(pressure_json), "%d", &(nm->pressure));
        printf("_tuya_api_weather_get======================>pressure:%d\n",nm->pressure);
    }

    if(pm10_json)
    {
        sscanf(cJSON_Print(pm10_json), "%d", &(nm->pm10));
        printf("_tuya_api_weather_get======================>pm10:%d\n",nm->pm10);
    }

    if(pm25_json)
    {
        sscanf(cJSON_Print(pm25_json), "%d", &(nm->pm25));
        printf("_tuya_api_weather_get======================>pm25:%d\n",nm->pm25);
    }

    if(thigh_json)
    {
        sscanf(cJSON_Print(thigh_json), "%d", &(nm->thigh));
        printf("_tuya_api_weather_get======================>thigh:%d\n",nm->thigh);
    }

    if(tlow_json)
    {
        sscanf(cJSON_Print(tlow_json), "%d", &(nm->tlow));
        printf("_tuya_api_weather_get======================>tlow:%d\n",nm->tlow);
    }

    data_json = cJSON_GetArrayItem(result1, 0);
    cJSON *city_json = cJSON_GetArrayItem(data_json, 0);

    if(city_json)
    {
        sscanf(cJSON_Print(city_json), "%s", nm->city);
    }

	cJSON_Delete(result);
	return true;
}

bool tuya_api_weather_get_1(void)
{

	cJSON *result = NULL;
	if(http_gw_ipc_custom_msg("tuya.device.public.data.get", "1.0", "{\"codes\":[\"w.conditionNum\", \"w.temp\"]}", &result))
	{
		return false;
	}

	cJSON* data_json =  cJSON_GetArrayItem(result,0);
	cJSON* condition_json =  cJSON_GetArrayItem(data_json,0);
	cJSON* temp_json =  cJSON_GetArrayItem(data_json,1);

    printf("%s=============================>%d\n",cJSON_Print(condition_json),__LINE__);
    printf("%s=============================>%d\n",cJSON_Print(temp_json),__LINE__);

   	 cJSON_Delete(result);
	return true;
}
#else
OPERATE_RET http_gw_ipc_custom_msg(IN CONST CHAR_T *api_name, IN CONST CHAR_T *api_version, IN CONST CHAR_T *message, OUT cJSON **result);
static tuya_api_weather tuya_api_werather_const = {0};
tuya_api_weather *tuya_weather_get(void)
{

    return &tuya_api_werather_const;
}
bool _tuya_api_weather_get(tuya_api_weather *nm)
{
    if (p2p_online == false)
    {
        printf("mqtt is not off-line \n");
        return false;
    }

    const char *weather_choose[] = {
        "{                              \
            \"codes\":[                 \
                \"w.humidity\",     \
                \"w.date.1\",           \
                \"w.pressure\"          \
                \"w.pm10\",         \
                \"w.pm25\",        \
                \"w.currdate\",         \
                \"w.temp\",             \
                \"w.conditionNum\",     \
                \"w.thigh\",            \
                \"w.tlow\",             \
                \"c.city\",             \
                ]                       \
        }"

    };

    cJSON *forecast = NULL;
    OPERATE_RET ret = http_gw_ipc_custom_msg("tuya.device.public.data.get", "1.0", *weather_choose, &forecast);
    if (ret)
    {
        printf("get weather fail\n");
        return false;
    }

    cJSON *data_json = cJSON_GetArrayItem(forecast, 0);
    // printf("%s  \n", cJSON_Print(cJSON_Parse(cJSON_Print(data_json))));

    /* 用字符串来解析json， 防止返回的数据发生变化时， 解析错误 */
    cJSON *wHumidity = cJSON_GetObjectItem(data_json, "w.humidity");
    cJSON *wPressure = cJSON_GetObjectItem(data_json, "w.pressure");
    cJSON *wPm10 = cJSON_GetObjectItem(data_json, "w.pm10");
    cJSON *wPm25 = cJSON_GetObjectItem(data_json, "w.pm25");
    cJSON *wTemp = cJSON_GetObjectItem(data_json, "w.temp");
    cJSON *wCond = cJSON_GetObjectItem(data_json, "w.conditionNum");
    cJSON *wThigh = cJSON_GetObjectItem(data_json, "w.thigh.0");
    cJSON *wTlow = cJSON_GetObjectItem(data_json, "w.tlow.0");

    /* 数据不为空时， 才能使用 */
    if (wHumidity != NULL)
        sscanf(cJSON_Print(wHumidity), "%d", &(nm->humidity));

    if (wPressure != NULL)
        sscanf(cJSON_Print(wPressure), "%d", &(nm->pressure));

    if (wPm10 != NULL)
        sscanf(cJSON_Print(wPm10), "%d", &(nm->pm10));

    if (wPm25 != NULL)
        sscanf(cJSON_Print(wPm25), "%d", &(nm->pm25));

    if (wTemp != NULL)
        sscanf(cJSON_Print(wTemp), "%d", &(nm->temp));

    if (wCond != NULL)
        sscanf(cJSON_Print(wCond), "\"%d\"", &(nm->condition));

    if (wThigh != NULL)
        sscanf(cJSON_Print(wThigh), "%d", &(nm->thigh));

    if (wTlow != NULL)
        sscanf(cJSON_Print(wTlow), "%d", &(nm->tlow));

    cJSON_Delete(forecast);
    return true;
}
#endif

static char tuya_qrcode_str[64] = {0};

char *tuya_qrcode_str_get(void)
{
    if (tuya_qrcode_str[0] == 0)
    {
        return NULL;
    }

    return tuya_qrcode_str;
}
static IPC_REGISTER_STATUS status = E_IPC_UNREGISTERED;
IPC_REGISTER_STATUS tuya_ipc_register_status_get(void)
{
    return status;
}
static void *tuya_wifi_sdk_init_task(void *arg)
{

    printf("tuya sdk init start... \n");
    /* TUYA_API_WEATHER */ tuya_api_weather tmp_weather = {0};
    extern char tuya_network_online_check(void);
    struct ak_timeval tv1, tv2;

    while (tuya_network_online_check() != 0x02)
    {
        usleep(1000 * 1000);
    }

    ak_get_ostime(&tv1);

    ak_get_ostime(&tv2);

    wifi_work_restart();

    tuya_sdk_start();

    tuya_sdk_inited = true;
    // int get_weather_count = 0;

    tuya_ipc_set_region(REGION_CN);
    extern IPC_REGISTER_STATUS tuya_get_app_register_status(void);
    while (1)
    {
        if (p2p_online)
        {
            ak_get_ostime(&tv1);
            if (((tv1.sec - tv2.sec > 60) || (tuya_weather_get()->condition == 0)) && (_tuya_api_weather_get(&tmp_weather) == true))
            {
                tv2 = tv1;
                tuya_api_werather_const = tmp_weather;
                // printf("=================================\n");
                // printf("condition:%d\n", tmp_weather.condition);
                // printf("humidity:%d\n", tmp_weather.humidity);
                // printf("pressure:%d\n", tmp_weather.pressure);
                // printf("pm10:%d\n", tmp_weather.pm10);
                // printf("pm25:%d\n", tmp_weather.pm25);
                // printf("temp:%d\n", tmp_weather.temp);
                // printf("thigh:%d\n", tmp_weather.thigh);
                // printf("tlow:%d\n", tmp_weather.tlow);
                // printf("=================================\n\n");
                // extern void get_network_time(void);
                extern void get_network_time(void);
                get_network_time(); // 80ms
            }
        }

        if (status != E_IPC_ACTIVEATED && p2p_online)
        {
            if (tuya_get_app_register_status() == E_IPC_ACTIVEATED)
            {
                printf("tuya sdk register E_IPC_ACTIVEATED \n");
                extern bool dev_info_status_event_push(unsigned long arg1, unsigned long arg2);
                dev_info_status_event_push(1, 0);
                status = E_IPC_ACTIVEATED;
            }
            else
            {
                // printf("tuya sdk register E_IPC_UNREGISTERED \n");
            }
        }

        int num = tuya_ipc_get_client_online_num();
        if (num == 0 && tuya_online_clinet_num_get() != num)
        {
            tuya_online_clinet_num_reset();
            tuya_event_state_set(TRANS_LIVE_VIDEO_STOP);
            extern bool tuya_monitor_quit_event(void);
            tuya_monitor_quit_event();
        }

        if (tuya_qrcode_str[0] == 0)
        {
            tuya_ipc_get_qrcode(NULL, tuya_qrcode_str, 64);
        }

        //  if(tuya_ipc_register_status_get() == E_IPC_ACTIVEATED)
        //  {
        //     get_weather_count++;
        //     if (get_weather_count > 100)
        //     {
        //         get_weather_count = 0;
        //         _tuya_api_weather_get(&tuya_api_werather_const);
        //         // tuya_api_weather_get_1();
        //     }
        //  }

        usleep(1000 * 1000);
    }

    ak_thread_exit();
    return NULL;
}

bool tuya_wifi_sdk_init(const char *pid, char *uuid, char *key)
{

    if (tuya_sdk_inited)
    {
        return false;
    }

    //     if (tuya_uuid_and_key_get(tuya_uuid, tuya_auth_key) == false) {
    //        printf("uuid and key get fail \n");
    //        return false;
    //    }
    strcpy(tuya_pid, pid);
    strcpy(tuya_uuid, uuid);
    strcpy(tuya_auth_key, key);

    ak_pthread_t pthread_id;
    ak_thread_create(&pthread_id, tuya_wifi_sdk_init_task, NULL, ANYKA_THREAD_NORMAL_STACK_SIZE, -1);
    ak_thread_detach(pthread_id);
    return true;
}

/*
 *涂鸦语言初始化
 *first_row_str:涂鸦语言第一行的地址（二级指针的首地址）
 */
void tuya_language_init(char ***first_row_str)
{
    xls_tuya_str = first_row_str;
    for (int i = 0; i < 8; i++)
    {
        printf("================>>> %s\n", xls_tuya_str[i][tuya_get_current_language()]);
    }
}
