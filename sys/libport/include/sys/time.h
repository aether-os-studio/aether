#pragma once
#include <time.h>
struct timeval {
    time_t tv_sec;
    suseconds_t tv_usec;
};
int gettimeofday(struct timeval *, void *);
#define USEC_PER_SEC 1000000L
