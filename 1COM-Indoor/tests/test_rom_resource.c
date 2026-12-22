/* Run the production accessors with real files/mappings and fault injection. */
#include <errno.h>
#include <fcntl.h>
#include <limits.h>
#include <pthread.h>
#include <signal.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

static int tracked_open(const char *path, int flags, ...);
static int tracked_close(int fd);
static int tracked_fstat(int fd, struct stat *info);
static void *tracked_malloc(size_t size) __attribute__((unused));
static void *tracked_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset);
static int tracked_madvise(void *addr, size_t length, int advice);

#define ROM_BIN_PATH "primary.bin"
#define ROM_BIN_TEMP_PATH "fallback.bin"
#define open tracked_open
#define close tracked_close
#define fstat tracked_fstat
#define malloc tracked_malloc
#define mmap tracked_mmap
#define madvise tracked_madvise
#include "../src/lvgl/src/lv_core/lv_obj.c"
#undef open
#undef close
#undef fstat
#undef malloc
#undef mmap
#undef madvise

#define CHECK(test) do { if (!(test)) { fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #test); exit(1); } } while (0)

static int opens, successful_opens, closes, heap_allocations, mappings;
static int last_open_flags, last_protection, last_map_flags;
static int fail_open, fail_stat, fail_map, fail_advice;
enum { RESOURCE_SIZE = 4097, THREAD_COUNT = 8 };

void _lv_log_add(lv_log_level_t level, const char *file, int line,
                 const char *function, const char *format, ...)
{
    (void)level; (void)file; (void)line; (void)function; (void)format;
}

static int tracked_open(const char *path, int flags, ...)
{
    __sync_fetch_and_add(&opens, 1);
    last_open_flags = flags;
    if (fail_open) { errno = EMFILE; return -1; }
    int fd = open(path, flags, 0600);
    if (fd >= 0) __sync_fetch_and_add(&successful_opens, 1);
    return fd;
}

static int tracked_close(int fd)
{
    __sync_fetch_and_add(&closes, 1);
    return close(fd);
}

static int tracked_fstat(int fd, struct stat *info)
{
    if (fail_stat) { errno = EIO; return -1; }
    return fstat(fd, info);
}

static void *tracked_malloc(size_t size)
{
    __sync_fetch_and_add(&heap_allocations, 1);
    return malloc(size);
}

static void *tracked_mmap(void *addr, size_t length, int prot, int flags, int fd, off_t offset)
{
    __sync_fetch_and_add(&mappings, 1);
    last_protection = prot;
    last_map_flags = flags;
    if (fail_map) { errno = ENOMEM; return MAP_FAILED; }
    return mmap(addr, length, prot, flags, fd, offset);
}

static int tracked_madvise(void *addr, size_t length, int advice)
{
    if (fail_advice) { errno = EINVAL; return -1; }
    return madvise(addr, length, advice);
}

static void write_resource(const char *path, unsigned char value)
{
    unsigned char data[RESOURCE_SIZE];
    memset(data, value, sizeof(data));
    int fd = open(path, O_WRONLY | O_CREAT | O_TRUNC, 0600);
    CHECK(fd >= 0);
    CHECK(write(fd, data, sizeof(data)) == (ssize_t)sizeof(data));
    CHECK(close(fd) == 0);
}

static void check_resource(const unsigned char *data, unsigned char value)
{
    CHECK(data != NULL);
    CHECK(get_rom_bin_size() == RESOURCE_SIZE);
    for (unsigned i = 0; i < RESOURCE_SIZE; ++i) CHECK(data[i] == value);
    CHECK(heap_allocations == 0);
    CHECK(successful_opens == closes);
    CHECK((last_open_flags & O_ACCMODE) == O_RDONLY);
    CHECK((last_open_flags & O_CREAT) == 0);
    CHECK(last_protection == PROT_READ);
    CHECK((last_map_flags & MAP_PRIVATE) != 0);
}

static pthread_barrier_t start_barrier;
static const unsigned char *thread_result[THREAD_COUNT];
static unsigned int thread_size[THREAD_COUNT];

static void fifo_timeout(int signal_number)
{
    (void)signal_number;
    const char message[] = "FAIL ROM FIFO accessor blocked\n";
    ssize_t written = write(STDERR_FILENO, message, sizeof(message) - 1);
    (void)written;
    _exit(1);
}

static void *load_concurrently(void *opaque)
{
    size_t index = (size_t)opaque;
    pthread_barrier_wait(&start_barrier);
    if (index & 1U) thread_size[index] = get_rom_bin_size();
    thread_result[index] = get_rom_bin_base();
    if (!(index & 1U)) thread_size[index] = get_rom_bin_size();
    return NULL;
}

int main(int argc, char **argv)
{
    CHECK(argc == 2);
    const char *scenario = argv[1];
    if (strcmp(scenario, "size-first") == 0) {
        write_resource(ROM_BIN_PATH, 0x12);
        CHECK(get_rom_bin_size() == RESOURCE_SIZE);
        check_resource(get_rom_bin_base(), 0x12);
        CHECK(mappings == 1);
    } else if (strcmp(scenario, "primary") == 0) {
        write_resource(ROM_BIN_PATH, 0x23);
        write_resource(ROM_BIN_TEMP_PATH, 0x99);
        const unsigned char *data = get_rom_bin_base();
        check_resource(data, 0x23);
        for (int i = 0; i < 20; ++i) CHECK(get_rom_bin_base() == data);
        CHECK(mappings == 1 && successful_opens == 1);
    } else if (strcmp(scenario, "fallback") == 0) {
        write_resource(ROM_BIN_TEMP_PATH, 0x34);
        check_resource(get_rom_bin_base(), 0x34);
        CHECK(mappings == 1);
    } else if (strcmp(scenario, "missing-retry") == 0) {
        CHECK(get_rom_bin_base() == NULL && get_rom_bin_size() == 0);
        CHECK(access(ROM_BIN_PATH, F_OK) != 0 && access(ROM_BIN_TEMP_PATH, F_OK) != 0);
        CHECK(mappings == 0 && successful_opens == closes);
        write_resource(ROM_BIN_PATH, 0x45);
        check_resource(get_rom_bin_base(), 0x45);
    } else if (strcmp(scenario, "empty-retry") == 0) {
        int fd = open(ROM_BIN_PATH, O_WRONLY | O_CREAT, 0600);
        CHECK(fd >= 0 && close(fd) == 0);
        CHECK(get_rom_bin_base() == NULL && get_rom_bin_size() == 0);
        CHECK(mappings == 0 && successful_opens == closes);
        write_resource(ROM_BIN_PATH, 0x56);
        check_resource(get_rom_bin_base(), 0x56);
    } else if (strcmp(scenario, "directory") == 0) {
        CHECK(mkdir(ROM_BIN_PATH, 0700) == 0);
        CHECK(get_rom_bin_base() == NULL && get_rom_bin_size() == 0);
        CHECK(mappings == 0 && successful_opens == closes);
    } else if (strcmp(scenario, "fifo-retry") == 0) {
        CHECK(mkfifo(ROM_BIN_PATH, 0600) == 0);
        CHECK(signal(SIGALRM, fifo_timeout) != SIG_ERR);
        alarm(2);
        CHECK(get_rom_bin_base() == NULL && get_rom_bin_size() == 0);
        alarm(0);
        CHECK(mappings == 0 && successful_opens == closes);
        CHECK(unlink(ROM_BIN_PATH) == 0);
        write_resource(ROM_BIN_PATH, 0xe5);
        check_resource(get_rom_bin_base(), 0xe5);
    } else if (strcmp(scenario, "too-large") == 0) {
        int fd = open(ROM_BIN_PATH, O_WRONLY | O_CREAT, 0600);
        CHECK(fd >= 0);
        CHECK(ftruncate(fd, (off_t)UINT_MAX + 1) == 0);
        CHECK(close(fd) == 0);
        CHECK(get_rom_bin_base() == NULL && get_rom_bin_size() == 0);
        CHECK(mappings == 0 && successful_opens == closes);
    } else if (strcmp(scenario, "open-failure") == 0) {
        write_resource(ROM_BIN_PATH, 0x67);
        fail_open = 1;
        CHECK(get_rom_bin_base() == NULL && get_rom_bin_size() == 0);
        CHECK(successful_opens == closes && mappings == 0);
        fail_open = 0;
        check_resource(get_rom_bin_base(), 0x67);
    } else if (strcmp(scenario, "stat-failure") == 0) {
        write_resource(ROM_BIN_PATH, 0x78);
        fail_stat = 1;
        CHECK(get_rom_bin_base() == NULL && get_rom_bin_size() == 0);
        CHECK(successful_opens == closes && mappings == 0);
        fail_stat = 0;
        check_resource(get_rom_bin_base(), 0x78);
    } else if (strcmp(scenario, "map-failure") == 0) {
        write_resource(ROM_BIN_PATH, 0x89);
        fail_map = 1;
        CHECK(get_rom_bin_base() == NULL && get_rom_bin_size() == 0);
        CHECK(successful_opens == closes && mappings > 0);
        fail_map = 0;
        check_resource(get_rom_bin_base(), 0x89);
    } else if (strcmp(scenario, "advice-failure") == 0) {
        write_resource(ROM_BIN_PATH, 0x9a);
        fail_advice = 1;
        check_resource(get_rom_bin_base(), 0x9a);
        CHECK(mappings == 1);
    } else if (strcmp(scenario, "replace") == 0) {
        write_resource(ROM_BIN_PATH, 0xab);
        const unsigned char *data = get_rom_bin_base();
        check_resource(data, 0xab);
        CHECK(unlink(ROM_BIN_PATH) == 0);
        write_resource(ROM_BIN_PATH, 0xcd);
        CHECK(get_rom_bin_base() == data);
        check_resource(data, 0xab);
        CHECK(mappings == 1);
    } else if (strcmp(scenario, "concurrent") == 0) {
        write_resource(ROM_BIN_PATH, 0xde);
        pthread_t threads[THREAD_COUNT];
        CHECK(pthread_barrier_init(&start_barrier, NULL, THREAD_COUNT) == 0);
        for (size_t i = 0; i < THREAD_COUNT; ++i)
            CHECK(pthread_create(&threads[i], NULL, load_concurrently, (void *)i) == 0);
        for (size_t i = 0; i < THREAD_COUNT; ++i) CHECK(pthread_join(threads[i], NULL) == 0);
        for (size_t i = 0; i < THREAD_COUNT; ++i) {
            CHECK(thread_result[i] == thread_result[0]);
            CHECK(thread_size[i] == RESOURCE_SIZE);
        }
        check_resource(thread_result[0], 0xde);
        CHECK(mappings == 1 && successful_opens == 1);
        pthread_barrier_destroy(&start_barrier);
    } else {
        CHECK(!"unknown scenario");
    }
    printf("PASS ROM resource %s\n", scenario);
    return 0;
}
