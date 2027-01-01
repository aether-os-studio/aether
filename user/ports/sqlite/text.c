#include <string.h>
#include <stdint.h>

int strncmp(const char *first, const char *second, size_t length) {
    const unsigned char *a = (const unsigned char *)first;
    const unsigned char *b = (const unsigned char *)second;
    while (length && *a == *b && *a) {
        ++a;
        ++b;
        --length;
    }
    return length ? (int)*a - (int)*b : 0;
}

int strcmp(const char *first, const char *second) {
    return strncmp(first, second, SIZE_MAX);
}

char *strchr(const char *text, int c) {
    do {
        if ((unsigned char)*text == (unsigned char)c)
            return (char *)text;
    } while (*text++);
    return NULL;
}

char *strrchr(const char *text, int c) {
    const char *last = NULL;
    do {
        if ((unsigned char)*text == (unsigned char)c)
            last = text;
    } while (*text++);
    return (char *)last;
}

size_t strspn(const char *text, const char *accept) {
    const char *start = text;
    while (*text && strchr(accept, (unsigned char)*text))
        ++text;
    return (size_t)(text - start);
}

size_t strcspn(const char *text, const char *reject) {
    const char *start = text;
    while (!strchr(reject, (unsigned char)*text))
        ++text;
    return (size_t)(text - start);
}

void *memchr(const void *bytes, int c, size_t length) {
    const unsigned char *p = bytes;
    for (size_t i = 0; i != length; ++i)
        if (p[i] == (unsigned char)c)
            return (void *)(p + i);
    return NULL;
}
