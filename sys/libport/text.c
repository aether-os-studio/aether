#include "port.h"
#include <ctype.h>
#include <limits.h>

void *memchr(const void *data, int c, size_t n) {
    const unsigned char *s = data;
    for (size_t i = 0; i < n; ++i)
        if (s[i] == (unsigned char)c)
            return (void *)(s + i);
    return NULL;
}

char *strchr(const char *s, int c) {
    do {
        if (*s == (char)c)
            return (char *)s;
    } while (*s++);
    return NULL;
}

char *strrchr(const char *s, int c) {
    const char *last = NULL;
    do {
        if (*s == (char)c)
            last = s;
    } while (*s++);
    return (char *)last;
}

int strncmp(const char *a, const char *b, size_t n) {
    while (n && *a && *a == *b) {
        ++a;
        ++b;
        --n;
    }
    return n ? (unsigned char)*a - (unsigned char)*b : 0;
}

int strcmp(const char *a, const char *b) { return strncmp(a, b, SIZE_MAX); }
int strcoll(const char *a, const char *b) { return strcmp(a, b); }

int strncasecmp(const char *a, const char *b, size_t n) {
    while (n--) {
        int diff = tolower((unsigned char)*a) - tolower((unsigned char)*b);
        if (diff || !*a)
            return diff;
        ++a;
        ++b;
    }
    return 0;
}

int strcasecmp(const char *a, const char *b) {
    return strncasecmp(a, b, SIZE_MAX);
}
char *strstr(const char *s, const char *part) {
    size_t n = strlen(part);
    if (!n)
        return (char *)s;
    for (; *s; ++s)
        if (!strncmp(s, part, n))
            return (char *)s;
    return NULL;
}

char *strcpy(char *d, const char *s) { return memcpy(d, s, strlen(s) + 1); }
char *stpncpy(char *d, const char *s, size_t n) {
    size_t length = strnlen(s, n);
    memcpy(d, s, length);
    memset(d + length, 0, n - length);
    return d + length;
}
char *strncpy(char *d, const char *s, size_t n) {
    stpncpy(d, s, n);
    return d;
}
char *strndup(const char *s, size_t n) {
    size_t length = strnlen(s, n);
    char *d = malloc(length + 1);
    if (!d) {
        errno = ENOMEM;
        return NULL;
    }
    memcpy(d, s, length);
    d[length] = 0;
    return d;
}
char *strdup(const char *s) { return strndup(s, SIZE_MAX); }
char *strncat(char *d, const char *s, size_t n) {
    size_t at = strlen(d), bytes = strnlen(s, n);
    memcpy(d + at, s, bytes);
    d[at + bytes] = 0;
    return d;
}
char *strcat(char *d, const char *s) { return strncat(d, s, SIZE_MAX); }
size_t strspn(const char *s, const char *set) {
    size_t n = 0;
    while (s[n] && strchr(set, s[n]))
        ++n;
    return n;
}
size_t strcspn(const char *s, const char *set) {
    size_t n = 0;
    while (s[n] && !strchr(set, s[n]))
        ++n;
    return n;
}
char *strpbrk(const char *s, const char *set) {
    s += strcspn(s, set);
    return *s ? (char *)s : NULL;
}
char *strsep(char **cursor, const char *set) {
    char *start = *cursor;
    if (start) {
        *cursor = strpbrk(start, set);
        if (*cursor)
            *(*cursor)++ = 0;
    }
    return start;
}
char *strtok_r(char *s, const char *set, char **cursor) {
    if (s)
        *cursor = s;
    if (!*cursor)
        return NULL;
    *cursor += strspn(*cursor, set);
    return **cursor ? strsep(cursor, set) : NULL;
}
char *strtok(char *s, const char *set) {
    static char *cursor;
    return strtok_r(s, set, &cursor);
}

/* Saturate at the destination type’s bounds while consuming all digits. */
static uintmax_t number(const char *text, char **end, int base,
                        uintmax_t positive, uintmax_t negative) {
    const char *s = text;
    while (isspace(*s))
        ++s;
    bool minus = *s == '-';
    if (minus || *s == '+')
        ++s;
    if ((base == 0 || base == 16) && s[0] == '0' && tolower(s[1]) == 'x' &&
        isxdigit(s[2])) {
        base = 16;
        s += 2;
    }
    if (!base)
        base = *s == '0' ? 8 : 10;
    if (end)
        *end = (char *)text;
    if (base < 2 || base > 36) {
        errno = EINVAL;
        return 0;
    }
    const char *start = s;
    uintmax_t result = 0, limit = minus ? negative : positive;
    bool overflow = false;
    while (isalnum(*s)) {
        unsigned digit =
            (unsigned)(isdigit(*s) ? *s - '0' : tolower(*s) - 'a' + 10);
        if (digit >= (unsigned)base)
            break;
        if (result > (limit - digit) / (unsigned)base)
            overflow = true;
        result = result * (unsigned)base + digit;
        ++s;
    }
    if (end && s != start)
        *end = (char *)s;
    if (overflow) {
        errno = ERANGE;
        return minus && negative != positive ? 0 - limit : limit;
    }
    return minus ? 0 - result : result;
}

intmax_t strtoimax(const char *s, char **end, int base) {
    return (intmax_t)number(s, end, base, INTMAX_MAX,
                            (uintmax_t)INTMAX_MAX + 1);
}
uintmax_t strtoumax(const char *s, char **end, int base) {
    return number(s, end, base, UINTMAX_MAX, UINTMAX_MAX);
}
long strtol(const char *s, char **end, int base) {
    return (long)number(s, end, base, LONG_MAX, (uintmax_t)LONG_MAX + 1);
}
unsigned long strtoul(const char *s, char **end, int base) {
    return (unsigned long)number(s, end, base, ULONG_MAX, ULONG_MAX);
}
long long strtoll(const char *s, char **end, int base) {
    return strtoimax(s, end, base);
}
unsigned long long strtoull(const char *s, char **end, int base) {
    return strtoumax(s, end, base);
}
int atoi(const char *s) { return (int)strtol(s, NULL, 10); }
long atol(const char *s) { return strtol(s, NULL, 10); }
int abs(int n) { return n < 0 ? -n : n; }

double strtod(const char *text, char **end) {
    const char *s = text;
    while (isspace(*s))
        ++s;
    bool minus = *s == '-';
    if (minus || *s == '+')
        ++s;
    double value = 0, scale = 1;
    bool digits = false;
    while (isdigit(*s)) {
        digits = true;
        value = value * 10 + (*s++ - '0');
    }
    if (*s == '.') {
        ++s;
        while (isdigit(*s)) {
            digits = true;
            scale *= 0.1;
            value += (*s++ - '0') * scale;
        }
    }
    if (digits && tolower(*s) == 'e') {
        char *tail;
        long exponent = strtol(s + 1, &tail, 10);
        if (tail != s + 1) {
            s = tail;
            double power = exponent < 0 ? 0.1 : 10;
            for (unsigned long n = exponent < 0 ? 0UL - (unsigned long)exponent
                                                : (unsigned long)exponent;
                 n; n >>= 1) {
                if (n & 1)
                    value *= power;
                power *= power;
            }
        }
    }
    if (end)
        *end = (char *)(digits ? s : text);
    return minus ? -value : value;
}

void qsort(void *data, size_t count, size_t size,
           int (*compare)(const void *, const void *)) {
    uint8_t *bytes = data;
    for (size_t gap = count / 2; gap; gap /= 2)
        for (size_t i = gap; i < count; ++i)
            for (size_t j = i; j >= gap; j -= gap) {
                uint8_t *a = bytes + (j - gap) * size, *b = bytes + j * size;
                if (compare(a, b) <= 0)
                    break;
                for (size_t k = 0; k < size; ++k) {
                    uint8_t byte = a[k];
                    a[k] = b[k];
                    b[k] = byte;
                }
            }
}

void *mempcpy(void *dest, const void *src, size_t n) {
    return (uint8_t *)memcpy(dest, src, n) + n;
}
char *stpcpy(char *dest, const char *src) {
    size_t length = strlen(src);
    memcpy(dest, src, length + 1);
    return dest + length;
}
char *strchrnul(const char *s, int c) {
    while (*s && *s != (char)c)
        ++s;
    return (char *)s;
}
void *bsearch(const void *key, const void *data, size_t count, size_t size,
              int (*compare)(const void *, const void *)) {
    const unsigned char *start = data;
    while (count) {
        size_t mid = count / 2;
        const unsigned char *item = start + mid * size;
        int order = compare(key, item);
        if (!order)
            return (void *)item;
        if (order > 0) {
            start = item + size;
            count -= mid + 1;
        } else
            count = mid;
    }
    return NULL;
}
