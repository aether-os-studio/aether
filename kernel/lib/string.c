#include <kernel/base.h>

/* Both of these move eight bytes at a time rather than one, and the eight-byte
 * moves are made on whatever address they are given rather than on an aligned
 * one. */

typedef uint64_t unaligned_word __attribute__((aligned(1), may_alias));

void *memset(void *destination, int value, size_t length) {
    unsigned char *bytes = destination;
    uint64_t pattern = UINT64_C(0x0101010101010101) * (unsigned char)value;
    while (length >= 32) {
        unaligned_word *words = (unaligned_word *)(void *)bytes;
        words[0] = pattern;
        words[1] = pattern;
        words[2] = pattern;
        words[3] = pattern;
        bytes += 32;
        length -= 32;
    }
    while (length >= 8) {
        *(unaligned_word *)(void *)bytes = pattern;
        bytes += 8;
        length -= 8;
    }
    while (length != 0) {
        *bytes++ = (unsigned char)value;
        --length;
    }
    return destination;
}

void *memcpy(void *restrict destination, const void *restrict source,
             size_t length) {
    unsigned char *output = destination;
    const unsigned char *input = source;
    while (length >= 32) {
        const unaligned_word *from =
            (const unaligned_word *)(const void *)input;
        unaligned_word *to = (unaligned_word *)(void *)output;
        uint64_t first = from[0];
        uint64_t second = from[1];
        uint64_t third = from[2];
        uint64_t fourth = from[3];
        to[0] = first;
        to[1] = second;
        to[2] = third;
        to[3] = fourth;
        input += 32;
        output += 32;
        length -= 32;
    }
    while (length >= 8) {
        *(unaligned_word *)(void *)output =
            *(const unaligned_word *)(const void *)input;
        input += 8;
        output += 8;
        length -= 8;
    }
    while (length != 0) {
        *output++ = *input++;
        --length;
    }
    return destination;
}

void *memmove(void *destination, const void *source, size_t length) {
    unsigned char *output = destination;
    const unsigned char *input = source;
    if ((uintptr_t)output <= (uintptr_t)input)
        return memcpy(destination, source, length);
    while (length != 0) {
        --length;
        output[length] = input[length];
    }
    return destination;
}

int memcmp(const void *first, const void *second, size_t length) {
    const unsigned char *left = first;
    const unsigned char *right = second;
    for (size_t index = 0; index < length; ++index) {
        if (left[index] != right[index])
            return (int)left[index] - (int)right[index];
    }
    return 0;
}

size_t strlen(const char *string) {
    size_t length = 0;
    while (string[length] != '\0')
        ++length;
    return length;
}

size_t strnlen(const char *string, size_t limit) {
    size_t length = 0;
    while (length < limit && string[length] != '\0')
        ++length;
    return length;
}

int strcmp(const char *first, const char *second) {
    while (*first != '\0' && *first == *second) {
        ++first;
        ++second;
    }
    return (unsigned char)*first - (unsigned char)*second;
}
