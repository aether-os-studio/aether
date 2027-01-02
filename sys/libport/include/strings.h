#pragma once
#include <string.h>
#ifdef __cplusplus
extern "C" {
#endif
char *index(const char *, int);
char *rindex(const char *, int);
int ffs(int);
#ifdef __cplusplus
}
#endif
#define bzero(p, n) memset(p, 0, n)
#define bcopy(src, dst, n) memmove(dst, src, n)
#define bcmp memcmp
