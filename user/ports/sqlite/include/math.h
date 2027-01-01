#ifndef AETHER_SQLITE_MATH_H
#define AETHER_SQLITE_MATH_H
#define isnan(x) __builtin_isnan(x)
#define isinf(x) __builtin_isinf(x)
#define isfinite(x) __builtin_isfinite(x)
#define signbit(x) __builtin_signbit(x)
#define fabs(x) __builtin_fabs(x)
#define INFINITY (__builtin_inff())
#define NAN (__builtin_nanf(""))
#endif
