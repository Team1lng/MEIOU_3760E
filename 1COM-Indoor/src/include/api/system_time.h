#ifndef MEIOU_SYSTEM_TIME_H
#define MEIOU_SYSTEM_TIME_H

#include <time.h>

/* The UI and Tuya pass calendar years and months numbered 1 through 12. */
int system_time_set_local(const struct tm *calendar);
int system_time_write_rtc(void);

#endif
