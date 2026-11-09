#ifndef AETHER_CRYPTO_TIME_H
#define AETHER_CRYPTO_TIME_H
#include <stdint.h>
struct tm {
    int tm_sec, tm_min, tm_hour, tm_mday, tm_mon, tm_year, tm_wday, tm_yday,
        tm_isdst;
};
#endif
