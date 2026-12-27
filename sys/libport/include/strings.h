#pragma once
#include <string.h>
#define index strchr
#define rindex strrchr
#define bzero(p, n) memset(p, 0, n)
#define bcopy(src, dst, n) memmove(dst, src, n)
#define bcmp memcmp
