#include <assert.h>
#include <errno.h>
#include <fcntl.h>
#include <stdarg.h>
#include <stdlib.h>
#include <sys/stat.h>
#include <sys/vfs.h>
#include <linux/magic.h>
#include <unistd.h>
#include <string.h>
#include "../src/include/api/file_api.h"
#undef SD_BASE_PATH
#define SD_BASE_PATH "sd"
static int sync_calls, avi_syncs, directory_syncs;
static int test_record_fsync(int fd) {
    struct stat st;
    assert(fstat(fd,&st)==0);
    if (S_ISREG(st.st_mode)) {
        assert(st.st_size==8);
        if (!avi_syncs++) { errno=EINTR; return -1; }
    } else { assert(S_ISDIR(st.st_mode)); ++directory_syncs; }
    return fsync(fd);
}
#define fsync test_record_fsync
#include "../src/api/video/video_record.c"
#undef fsync

static int present=1, formatted, fail_alloc, fail_thread, fail_open, sleep_calls, checked_fd=-1, pretend_fat;
static thread_func worker;
static void *worker_arg;
static int opened_on_card, last_mode, closed_without_lock;
static avi_t avi;
bool is_sdcard_insert(void) {return present;}
bool format_sd_card_status(void) {return formatted;}
void alaw_pcm16_tableinit(void) {}
void alaw_to_pcm16(int n,const char *in,char *out) {(void)n;(void)in;(void)out;}
long ak_get_os_timestamp(void) {return 1;}
unsigned long long os_get_ms(void) {return 10;}
void *ak_mem_alloc_(int mod,unsigned n,const char *fn,long ts) {(void)mod;(void)fn;(void)ts;return fail_alloc?NULL:malloc(n);}
int ak_mem_free(void *p) {free(p);return 0;}
int ak_thread_mutex_init(ak_mutex_t *m,ak_mutexattr_t *a){return pthread_mutex_init(m,a);}
int ak_thread_mutex_lock(ak_mutex_t *m){return pthread_mutex_lock(m);}
int ak_thread_mutex_unlock(ak_mutex_t *m){return pthread_mutex_unlock(m);}
void ak_sleep_ms(int ms){(void)ms;assert(++sleep_calls < 4);}
int ak_thread_create(ak_pthread_t *id,thread_func f,void *arg,int size,int pri) {
    (void)size;(void)pri;if(fail_thread)return ENOMEM;
    *id=1;worker=f;worker_arg=arg;return 0;
}
int ak_thread_detach(ak_pthread_t id){(void)id;return 0;}
void ak_thread_exit(void){}
extern int __real_fstatfs(int fd,struct statfs *fs);
int __wrap_fstatfs(int fd,struct statfs *fs){
    int result=__real_fstatfs(fd,fs);
    if(!result){fs->f_type=pretend_fat?MSDOS_SUPER_MAGIC:TMPFS_MAGIC;checked_fd=fd;}
    return result;
}
void __wrap_sync(void){++sync_calls;}
avi_t *AVI_open_output_file(char *name){
    struct stat wanted,actual;
    if(fail_open) return NULL;
    int fd=open(name,O_CREAT|O_RDWR,0600);assert(fd>=0);
    assert(!fstat(fd,&actual)); assert(!stat("detached/video.AVItemp",&wanted));
    opened_on_card=(wanted.st_ino==actual.st_ino && wanted.st_dev==actual.st_dev);
    avi.fdes=fd;return &avi;
}
void AVI_set_video(avi_t *a,int w,int h,double fps,char *c){(void)a;(void)w;(void)h;(void)fps;(void)c;}
void AVI_set_audio(avi_t *a,int n,long r,int b,int fmt,long br){(void)a;(void)n;(void)r;(void)b;(void)fmt;(void)br;}
int AVI_close(avi_t *a){
    closed_without_lock=!pthread_mutex_trylock(&avi_queue_head_mutex);
    if(closed_without_lock)pthread_mutex_unlock(&avi_queue_head_mutex);
    assert(write(a->fdes,"finalAVI",8)==8);
    return close(a->fdes);
}
int AVI_write_frame(avi_t *a,char *d,long n,int k){(void)a;(void)d;(void)n;(void)k;return 0;}
int AVI_write_audio(avi_t *a,char *d,long n){(void)a;(void)d;(void)n;return 0;}
bool record_video_finnish_event_push(char mode){last_mode=mode;return true;}
void detect_sd_free_space(void) {}
static bool shutdown_gate;
bool monitor_shutdown_busy(void){return shutdown_gate;}
static int start(void){return video_record_start("sd/video.AVI",0,1920,1080,0,9,0,NULL);}
int main(void){
    assert(!mkdir("sd",0700));
    video_record_init();
    pthread_mutex_lock(&avi_queue_head_mutex);
    video_record_task_run=true;video_record_ready=true;
    assert(video_record_stop() && !video_record_task_run);
    pthread_mutex_unlock(&avi_queue_head_mutex);
    record_data_node stopped={.data=(unsigned char *)"12345678",.len=8,.is_video=true};
    assert(!video_record_data_push(&stopped));
    shutdown_gate=true; assert(!start() && !worker); shutdown_gate=false;
     assert(!video_record_data_push(NULL)); assert(!start() && !is_video_recording() && !worker);
    pretend_fat=1;fail_thread=1;assert(!start() && !is_video_recording());assert(fcntl(checked_fd,F_GETFD)<0 && errno==EBADF);
    fail_thread=0;assert(start() && is_video_recording() && !start());
    assert(!rename("sd","detached") && !mkdir("sd",0700));
    assert(video_record_stop()); worker(worker_arg);
    assert(opened_on_card && closed_without_lock && !is_video_recording() && last_mode==9);
    assert(access("sd/video.AVItemp",F_OK)<0 && access("detached/video.AVItemp",F_OK)<0);
    assert(fcntl(checked_fd,F_GETFD)<0 && errno==EBADF);
    fail_open=1;assert(start());worker(worker_arg);assert(!is_video_recording() && fcntl(checked_fd,F_GETFD)<0);
    present=0;record_info info={0};video_record_task_run=true;
    assert(!avi_write_one_frame(&avi,&info) && sleep_calls==0 && !video_record_task_run);
    unsigned char frame[12]={0};fail_alloc=1;
    assert(!avi_record_queue_node_new(0,frame,12,true,0) && avi_record_node_number==AVI_FRAME_BUFFER_MAX);
    fail_alloc=0;avi_frame *node=avi_record_queue_node_new(0,frame,12,true,0);assert(node);avi_record_queue_node_del(node);
    assert(avi_record_node_number==AVI_FRAME_BUFFER_MAX);
    assert(!avi_syncs && !sync_calls); /* Too short, no file to publish. */
    avi.fdes=open("keep",O_CREAT|O_RDWR,0600);assert(avi.fdes>=0);
    recording_close_avi(&avi,"keep",true);
    assert(avi_syncs==2 && fcntl(avi.fdes,F_GETFD)<0);
    int dir=open("sd",O_RDONLY|O_DIRECTORY);assert(dir>=0);
    recording_sync_fd(dir,"test directory");close(dir);
    assert(directory_syncs==1 && !sync_calls);
    puts("PASS recorder mount pinning, stop/unplug, lock release, failed allocation and retry");
}
int avi_update_header(avi_t *a){(void)a;return 0;}
