#pragma once
#include <linux/types.h>
#include <asm-generic/errno.h>

#define container_of(ptr, type, member)                                        \
    ((type *)((char *)(ptr) - offsetof(type, member)))
#define BIT(n) (1UL << (n))
static inline bool test_bit(unsigned int bit, const unsigned long *words) {
    return !!(words[bit / (8 * sizeof(*words))] &
              BIT(bit % (8 * sizeof(*words))));
}
