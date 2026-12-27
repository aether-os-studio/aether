#ifndef KERNEL_BASE_H
#define KERNEL_BASE_H

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <stdarg.h>

#define ARRAY_SIZE(array) (sizeof(array) / sizeof((array)[0]))
#define ALIGN_DOWN(value, alignment)                                           \
    ((value) & ~((__typeof__(value))(alignment) - 1))
#define ALIGN_UP(value, alignment)                                             \
    ALIGN_DOWN((value) + (alignment) - 1, alignment)
#define MIN(first, second) ((first) < (second) ? (first) : (second))
#define MAX(first, second) ((first) > (second) ? (first) : (second))
#define NORETURN __attribute__((noreturn))
#define ALIGNED(size) __attribute__((aligned(size)))
/* Compiler branch probabilities; each condition is evaluated once. */
#define LIKELY(condition) __builtin_expect(!!(condition), 1)
#define UNLIKELY(condition) __builtin_expect(!!(condition), 0)

void *memset(void *destination, int value, size_t length);
void *memcpy(void *restrict destination, const void *restrict source,
             size_t length);
void *memmove(void *destination, const void *source, size_t length);
int memcmp(const void *first, const void *second, size_t length);
size_t strlen(const char *string);
size_t strnlen(const char *string, size_t limit);
int strcmp(const char *first, const char *second);

static inline bool range_valid(uint64_t start, uint64_t length,
                               uint64_t limit) {
    return start <= limit && length <= limit - start;
}

#endif
