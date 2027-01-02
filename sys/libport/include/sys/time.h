#pragma once
#include <time.h>
struct timezone {
    int tz_minuteswest;
    int tz_dsttime;
};
struct timeval {
    time_t tv_sec;
    suseconds_t tv_usec;
};
int gettimeofday(struct timeval *, void *);
int utimes(const char *, const struct timeval[2]);
#ifndef USEC_PER_SEC
#define USEC_PER_SEC 1000000L
#endif
#define timercmp(a, b, op)                                                     \
    ((a)->tv_sec == (b)->tv_sec ? (a)->tv_usec op(b)->tv_usec                  \
                                : (a)->tv_sec op(b)->tv_sec)
