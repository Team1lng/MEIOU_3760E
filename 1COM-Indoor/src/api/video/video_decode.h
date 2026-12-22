#ifndef _VIDEO_DECODE_H_
#define _VIDEO_DECODE_H_
#include "stdbool.h"
#include "video_raw.h"
#include"leo_api.h"

#define DECODE_WIDTH 1920 // 1024
#define DECODE_HIGHT 1080 // 600


void video_decode_init(void);

bool video_decode_open(char, int src_width, int src_height);

/* Request only. The shutdown worker still owns join, EOS and SDK close. */
void video_decode_request_stop(void);
bool video_decode_close(void);

bool get_video_decode_state(void);

bool video_decode_push(char, unsigned char *data, int len);

bool video_decode_queue_reset(void);

bool video_decode_resolution_contrast(int src_width, int src_height);

bool jpg_record(const char *file_path, char record_mode);

bool is_jpg_record_ing(void);

void video_record_init(void);

bool video_record_start(const char *path, bool has_audio, int width, int height, char type,char record_mode,int media_type, void (*finish_callback)(const char *path));

bool video_record_stop(void);

bool is_video_recording(void);

void wait_video_record_finish(void);

bool video_record_data_push(record_data_node *node);

void video_play_init(void);

bool send_tuya_record(char record_mode);

void jpg_push_to_tuya(int type);

bool video_decode_data_status(void);

bool frame_skip_enable_status(void);
#endif
