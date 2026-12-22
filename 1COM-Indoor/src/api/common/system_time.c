#include "system_time.h"

#include <errno.h>
#include <fcntl.h>
#include <linux/rtc.h>
#include <sys/ioctl.h>
#include <sys/time.h>
#include <unistd.h>

int system_time_set_local(const struct tm *calendar)
{
    struct tm local = {0};
    if (!calendar || calendar->tm_year < 1970 || calendar->tm_year > 9999 ||
        calendar->tm_mon < 1 || calendar->tm_mon > 12) {
        errno = EINVAL;
        return -1;
    }
    local.tm_year = calendar->tm_year - 1900;
    local.tm_mon = calendar->tm_mon - 1;
    local.tm_mday = calendar->tm_mday;
    local.tm_hour = calendar->tm_hour;
    local.tm_min = calendar->tm_min;
    local.tm_sec = calendar->tm_sec;
    local.tm_isdst = -1;
    struct timeval tv = { .tv_sec = mktime(&local) };
    if (tv.tv_sec == (time_t)-1 || local.tm_mday != calendar->tm_mday ||
        local.tm_mon != calendar->tm_mon - 1 || local.tm_hour != calendar->tm_hour ||
        local.tm_min != calendar->tm_min || local.tm_sec != calendar->tm_sec) {
        errno = EINVAL;
        return -1;
    }
    return settimeofday(&tv, NULL);
}

int system_time_write_rtc(void)
{
    time_t now = time(NULL);
    struct tm local;
    if (now == (time_t)-1 || !localtime_r(&now, &local))
        return -1;
    /* This image boots with BusyBox hwclock -s and uses a local-time RTC. */
    struct rtc_time rtc = {
        .tm_sec = local.tm_sec, .tm_min = local.tm_min, .tm_hour = local.tm_hour,
        .tm_mday = local.tm_mday, .tm_mon = local.tm_mon, .tm_year = local.tm_year,
        .tm_wday = local.tm_wday, .tm_yday = local.tm_yday, .tm_isdst = local.tm_isdst
    };
    int fd = open("/dev/rtc0", O_RDONLY | O_CLOEXEC);
    if (fd < 0 && errno == ENOENT)
        fd = open("/dev/rtc", O_RDONLY | O_CLOEXEC);
    if (fd < 0)
        return -1;
    int result = ioctl(fd, RTC_SET_TIME, &rtc);
    if (result < 0) {
        int error = errno;
        close(fd);
        errno = error;
        return -1;
    }
    return close(fd);
}
