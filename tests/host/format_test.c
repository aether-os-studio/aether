#include <aether/format.h>
#include <assert.h>
#include <inttypes.h>
#include <float.h>
#include <limits.h>
#include <stdarg.h>
#include <stdio.h>
#include <string.h>

static void compare(const char *format, ...) {
    va_list arguments;
    va_start(arguments, format);
    for (size_t size = 0; size <= 96; ++size) {
        char expected[100], actual[100];
        memset(expected, 0x55, sizeof(expected));
        memset(actual, 0x55, sizeof(actual));
        va_list copy;
        va_copy(copy, arguments);
        int want = vsnprintf(expected, size, format, copy);
        va_end(copy);
        int got = uvsnprintf(actual, size, format, arguments);
        if (want != got || memcmp(expected, actual, sizeof(actual)) != 0) {
            fprintf(stderr, "format %s, size %zu: expected %d, got %d\n",
                    format, size, want, got);
            assert(0);
        }
    }
    va_end(arguments);
}

int main(void) {
    const char *signed_formats[] = {"%d",    "%i",      "%+012d", "% 12.9d",
                                    "%-12d", "%012.3d", "%+.0d",  "% .0d"};
    const int signed_values[] = {INT_MIN, -1000, -1, 0, 1, 999, INT_MAX};
    for (size_t f = 0; f < sizeof(signed_formats) / sizeof(*signed_formats);
         ++f)
        for (size_t v = 0; v < sizeof(signed_values) / sizeof(*signed_values);
             ++v)
            compare(signed_formats[f], signed_values[v]);
    const char *unsigned_formats[] = {
        "%u",    "%o",     "%x",     "%X",      "%#x",     "%#X",   "%#.0o",
        "%#.0x", "%#012o", "%#012x", "%#12.9o", "%#12.9x", "%-#12o"};
    const unsigned int unsigned_values[] = {0, 1, 7, 8, 15, 16, UINT_MAX};
    for (size_t f = 0; f < sizeof(unsigned_formats) / sizeof(*unsigned_formats);
         ++f)
        for (size_t v = 0;
             v < sizeof(unsigned_values) / sizeof(*unsigned_values); ++v)
            compare(unsigned_formats[f], unsigned_values[v]);
    compare("%hhd/%hhu/%hd/%hu", SCHAR_MIN, UCHAR_MAX, SHRT_MIN, USHRT_MAX);
    compare("%ld/%lu/%lld/%llu", LONG_MIN, ULONG_MAX, LLONG_MIN, ULLONG_MAX);
    compare("%jd/%ju/%zd/%zu/%td/%tu", INTMAX_MIN, UINTMAX_MAX,
            (intptr_t)INTPTR_MIN, SIZE_MAX, PTRDIFF_MIN,
            (uintptr_t)UINTPTR_MAX);
    compare("%*.*d/%*.*u", -16, 9, -23, 14, -1, 17U);
    compare("%*.*s/%c/%%/%-6c", -10, 3, "abcdef", 0, 'a');
    compare("%20p/%020p/%-20p", (void *)0x1234, (void *)0x1234, (void *)0x1234);
    const double reals[] = {0,
                            -0.0,
                            0.5,
                            -1.5,
                            9.995,
                            0.9999999999,
                            9.999999e-5,
                            2.5,
                            3.5,
                            DBL_MAX,
                            DBL_MIN,
                            DBL_TRUE_MIN,
                            __builtin_inf(),
                            -__builtin_inf(),
                            __builtin_nan("")};
    for (size_t i = 0; i < sizeof(reals) / sizeof(*reals); ++i) {
        double d = reals[i];
        compare("%.0f %+.2f %#022.9E %a", d, d, d, d);
        compare("%g %#.4g %#-11.1G %020.3A", d, d, d, d);
        compare("%lf % .9e %.1a %.0a", d, d, d, d);
    }
    uint64_t sample = 1;
    for (unsigned i = 0; i < 3000; ++i) {
        sample = sample * UINT64_C(6364136223846793005) + 1;
        double d;
        memcpy(&d, &sample, sizeof(d));
        char a[2048], b[2048];
        int places = (int)(i % 20);
        const char *format = "%+.*f %.17g %#.*e %.*a";
        int n =
            snprintf(a, sizeof(a), format, places, d, d, places, d, places, d);
        int m =
            usnprintf(b, sizeof(b), format, places, d, d, places, d, places, d);
        if (n != m || strcmp(a, b)) {
            fprintf(stderr, "%a expected %s, got %s\n", d, a, b);
            assert(0);
        }
    }
    char buffer[8];
    assert(usnprintf(buffer, sizeof(buffer), "%.2147483647f", 1.0) == -1);
    assert(usnprintf(buffer, sizeof(buffer), "%2147483647d", 1) == INT_MAX);
    assert(usnprintf(buffer, sizeof(buffer), "%.2147483647d", 1) == INT_MAX);
    assert(usnprintf(NULL, 0, "%s=%d", "key", 42) == 6);
    assert(usnprintf(buffer, sizeof(buffer), "%p", (void *)0) == 3);
    assert(strcmp(buffer, "0x0") == 0);
    assert(usnprintf(buffer, sizeof(buffer), "%s", (const char *)0) == 6);
    assert(strcmp(buffer, "(null)") == 0);
    const char *invalid[] = {"%",
                             "%n",
                             "%hf",
                             "%ls",
                             "%2147483648d",
                             "%.2147483648s",
                             "x%2147483647s"};
    for (size_t i = 0; i < sizeof(invalid) / sizeof(*invalid); ++i)
        assert(usnprintf(buffer, sizeof(buffer), invalid[i], "", 1) == -1);
    assert(usnprintf(buffer, sizeof(buffer), "%*s", INT_MIN, "") == -1);
    assert(usnprintf(buffer, sizeof(buffer), "%+.2147483647d", 1) == -1);
    assert(usnprintf(NULL, 1, "") == -1);
    assert(usnprintf(buffer, sizeof(buffer), NULL) == -1);
    puts("native integer and floating point formatting passed");
    return 0;
}
