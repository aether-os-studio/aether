#include "port.h"
#include <ctype.h>
#include <langinfo.h>
#include <limits.h>
#include <locale.h>
#include <stdatomic.h>
#include <wchar.h>

size_t wcslen(const wchar_t *s) {
    const wchar_t *end = s;
    while (*end)
        ++end;
    return (size_t)(end - s);
}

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

char *index(const char *s, int c) { return strchr(s, c); }
char *rindex(const char *s, int c) { return strrchr(s, c); }
int ffs(int value) { return __builtin_ffs(value); }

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

size_t strxfrm(char *output, const char *input, size_t size) {
    size_t length = strlen(input);
    if (size > length)
        memcpy(output, input, length + 1);
    return length;
}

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

int atoi(const char *s) { return (int)strtol(s, NULL, 10); }
long atol(const char *s) { return strtol(s, NULL, 10); }
int abs(int n) { return n < 0 ? -n : n; }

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

/* C and C.UTF-8 share all categories except the character encoding. */
struct port_locale {
    char *name;
    size_t max_bytes;
};
static struct port_locale ascii = {"C", 1}, utf8 = {"C.UTF-8", 4};
static _Atomic(locale_t) global_ctype = &ascii;

static locale_t lookup_locale(const char *name) {
    if (!*name) {
        name = getenv("LC_ALL");
        if (!name || !*name)
            name = getenv("LC_CTYPE");
        if (!name || !*name)
            name = getenv("LANG");
        if (!name || !*name)
            return &utf8;
    }
    if (!strcmp(name, "C") || !strcmp(name, "POSIX"))
        return &ascii;
    if (!strcasecmp(name, "C.UTF-8") || !strcasecmp(name, "C.utf8"))
        return &utf8;
    return NULL;
}

char *setlocale(int category, const char *name) {
    if (category < LC_CTYPE || category > LC_ALL)
        return NULL;
    bool ctype = category == LC_CTYPE || category == LC_ALL;
    if (name) {
        locale_t locale = lookup_locale(name);
        if (!locale)
            return NULL;
        if (ctype)
            atomic_store(&global_ctype, locale);
    }
    return ctype ? atomic_load(&global_ctype)->name : ascii.name;
}

size_t __port_mb_cur_max(void) {
    locale_t locale = uselocale(NULL);
    if (locale == LC_GLOBAL_LOCALE)
        locale = atomic_load(&global_ctype);
    return locale->max_bytes;
}

const char *nl_langinfo(int item) {
    if (item == CODESET)
        return __port_mb_cur_max() == 1 ? "US-ASCII" : "UTF-8";
    return "";
}

locale_t newlocale(int mask, const char *name, locale_t base) {
    if (!name || (mask & ~LC_ALL_MASK) || base == LC_GLOBAL_LOCALE) {
        errno = EINVAL;
        return NULL;
    }
    locale_t locale = lookup_locale(name);
    if (!locale) {
        errno = ENOENT;
        return NULL;
    }
    return mask & LC_CTYPE_MASK ? locale : (base ? base : &ascii);
}

void freelocale(locale_t locale) { (void)locale; }
