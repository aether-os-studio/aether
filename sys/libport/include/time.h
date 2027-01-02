#pragma once
#include <sys/types.h>
struct timespec {
    time_t tv_sec;
    long tv_nsec;
};
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday,
        tm_isdst;
};
#define CLOCK_REALTIME 0
#define CLOCK_MONOTONIC 1
#define CLOCK_PROCESS_CPUTIME_ID 2
#define CLOCK_THREAD_CPUTIME_ID 3
#define CLOCKS_PER_SEC 1000000
#define TIME_UTC 1
time_t time(time_t *);
double difftime(time_t, time_t);
char *ctime_r(const time_t *, char *);
char *ctime(const time_t *);
char *asctime(const struct tm *);
char *asctime_r(const struct tm *, char *);
int clock_gettime(int, struct timespec *);
int timespec_get(struct timespec *, int);
int nanosleep(const struct timespec *, struct timespec *);
struct tm *localtime(const time_t *);
struct tm *gmtime(const time_t *);
size_t strftime(char *, size_t, const char *, const struct tm *);
struct tm *gmtime_r(const time_t *, struct tm *);
struct tm *localtime_r(const time_t *, struct tm *);
time_t timegm(struct tm *);
time_t mktime(struct tm *);
clock_t clock(void);
typedef int clockid_t;
#define CLOCK_MONOTONIC_RAW 4
#define CLOCK_MONOTONIC_COARSE 6
struct itimerspec {
    struct timespec it_interval, it_value;
};
int clock_getres(clockid_t, struct timespec *);
void tzset(void);
int _get_timezone(long *);
