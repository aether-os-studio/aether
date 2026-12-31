#pragma once
#include <stdlib.h>
#ifdef NDEBUG
#define assert(condition) ((void)0)
#else
_Noreturn void port_assert_fail(const char *file, int line,
                                const char *expression);
#define assert(condition)                                                      \
    ((condition) ? (void)0 : port_assert_fail(__FILE__, __LINE__, #condition))
#endif

#if !defined(__cplusplus) && __STDC_VERSION__ < 202311L
#define static_assert _Static_assert
#endif
