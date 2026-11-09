#ifndef AETHER_CRYPTO_STRING_H
#define AETHER_CRYPTO_STRING_H
#include <aether/string.h>

static inline int nvidia_crypto_strcmp(const char *left, const char *right) {
    while (*left != 0 && *left == *right) {
        ++left;
        ++right;
    }
    return (unsigned char)*left - (unsigned char)*right;
}

static inline int nvidia_crypto_strncmp(const char *left, const char *right,
                                        size_t size) {
    for (size_t i = 0; i < size; ++i) {
        int difference = (unsigned char)left[i] - (unsigned char)right[i];
        if (difference != 0 || left[i] == 0)
            return difference;
    }
    return 0;
}

static inline char *nvidia_crypto_strchr(const char *text, int value) {
    do {
        if ((unsigned char)*text == (unsigned char)value)
            return (char *)text;
    } while (*text++ != 0);
    return NULL;
}

static inline char *nvidia_crypto_strstr(const char *text, const char *match) {
    size_t size = strlen(match);
    do {
        if (nvidia_crypto_strncmp(text, match, size) == 0)
            return (char *)text;
    } while (*text++ != 0);
    return NULL;
}

#define strcmp nvidia_crypto_strcmp
#define strncmp nvidia_crypto_strncmp
#define strchr nvidia_crypto_strchr
#define strstr nvidia_crypto_strstr
#endif
