#include <aether/string.h>

/* `aether/string.h` names the routines and the one type their signatures need,
 * which is `size_t`; the eight-byte moves below want a type with a width as
 * well, and this is where it comes from. */
#include <stdint.h>

size_t strnlen(const char *text, size_t limit) {
    size_t length = 0;
    while (length < limit && text[length] != 0)
        ++length;
    return length;
}

size_t strlen(const char *text) { return strnlen(text, (size_t)-1); }

void *memmove(void *destination, const void *source, size_t length) {
    unsigned char *out = destination;
    const unsigned char *in = source;
    if ((uintptr_t)out > (uintptr_t)in &&
        (uintptr_t)out - (uintptr_t)in < length) {
        while (length != 0) {
            --length;
            out[length] = in[length];
        }
    } else {
        while (length != 0) {
            *out++ = *in++;
            --length;
        }
    }
    return destination;
}

/* Eight bytes a move rather than one, on whatever address is given rather than
 * on an aligned one. */
void *memcpy(void *destination, const void *source, size_t length) {
    unsigned char *output = destination;
    const unsigned char *input = source;
    while (length >= 32) {
        const uint64_t *from = (const uint64_t *)(const void *)input;
        uint64_t *to = (uint64_t *)(void *)output;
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
        *(uint64_t *)(void *)output = *(const uint64_t *)(const void *)input;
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

int memcmp(const void *left, const void *right, size_t length) {
    const unsigned char *first = left;
    const unsigned char *second = right;
    for (size_t index = 0; index < length; ++index) {
        if (first[index] != second[index])
            return first[index] < second[index] ? -1 : 1;
    }
    return 0;
}

void *memset(void *destination, int value, size_t length) {
    unsigned char *output = destination;
    uint64_t pattern = UINT64_C(0x0101010101010101) * (unsigned char)value;
    while (length >= 32) {
        uint64_t *words = (uint64_t *)(void *)output;
        words[0] = pattern;
        words[1] = pattern;
        words[2] = pattern;
        words[3] = pattern;
        output += 32;
        length -= 32;
    }
    while (length >= 8) {
        *(uint64_t *)(void *)output = pattern;
        output += 8;
        length -= 8;
    }
    while (length != 0) {
        *output++ = (unsigned char)value;
        --length;
    }
    return destination;
}
