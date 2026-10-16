/* The eight-byte atomics a 32-bit core cannot do itself: the A extension has
 * only lr.w and sc.w, so these guard 64-bit values with a word-sized lock. */
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

/* A thread suspended (blocked, paused or stopped) inside the critical section
 * never releases the lock, so nothing may spin on a widened atomic. */
static uint32_t wide_lock;

static void wide_acquire(void) {
    while (__atomic_exchange_n(&wide_lock, 1U, __ATOMIC_ACQUIRE) != 0)
        while (__atomic_load_n(&wide_lock, __ATOMIC_RELAXED) != 0)
            ;
}

static void wide_release(void) {
    __atomic_store_n(&wide_lock, 0U, __ATOMIC_RELEASE);
}

unsigned long long __atomic_load_8(const volatile void *pointer, int model) {
    (void)model;
    wide_acquire();
    unsigned long long value = *(const volatile unsigned long long *)pointer;
    wide_release();
    return value;
}

void __atomic_store_8(volatile void *pointer, unsigned long long value,
                      int model) {
    (void)model;
    wide_acquire();
    *(volatile unsigned long long *)pointer = value;
    wide_release();
}

unsigned long long __atomic_exchange_8(volatile void *pointer,
                                       unsigned long long value, int model) {
    (void)model;
    wide_acquire();
    volatile unsigned long long *slot = pointer;
    unsigned long long previous = *slot;
    *slot = value;
    wide_release();
    return previous;
}

unsigned long long __atomic_fetch_add_8(volatile void *pointer,
                                        unsigned long long value, int model) {
    (void)model;
    wide_acquire();
    volatile unsigned long long *slot = pointer;
    unsigned long long previous = *slot;
    *slot = previous + value;
    wide_release();
    return previous;
}

unsigned long long __atomic_fetch_sub_8(volatile void *pointer,
                                        unsigned long long value, int model) {
    (void)model;
    wide_acquire();
    volatile unsigned long long *slot = pointer;
    unsigned long long previous = *slot;
    *slot = previous - value;
    wide_release();
    return previous;
}

unsigned long long __atomic_fetch_or_8(volatile void *pointer,
                                       unsigned long long value, int model) {
    (void)model;
    wide_acquire();
    volatile unsigned long long *slot = pointer;
    unsigned long long previous = *slot;
    *slot = previous | value;
    wide_release();
    return previous;
}

/* A plain access to an atomic lvalue is asked for by width, and clang reserves
 * those names, so the label is how these reach their symbols. */
void wide_load(size_t size, const volatile void *memory, void *result,
               int model) __asm__("__atomic_load");
void wide_store(size_t size, volatile void *memory, const void *value,
                int model) __asm__("__atomic_store");

void wide_load(size_t size, const volatile void *memory, void *result,
               int model) {
    (void)model;
    wide_acquire();
    const volatile unsigned char *source = memory;
    unsigned char *target = result;
    for (size_t index = 0; index < size; ++index)
        target[index] = source[index];
    wide_release();
}

void wide_store(size_t size, volatile void *memory, const void *value,
                int model) {
    (void)model;
    wide_acquire();
    volatile unsigned char *target = memory;
    const unsigned char *source = value;
    for (size_t index = 0; index < size; ++index)
        target[index] = source[index];
    wide_release();
}

bool __atomic_compare_exchange_8(volatile void *pointer, void *expected,
                                 unsigned long long desired, bool weak,
                                 int success, int failure) {
    (void)weak;
    (void)success;
    (void)failure;

    wide_acquire();
    volatile unsigned long long *slot = pointer;
    unsigned long long *wanted = expected;
    bool matched = *slot == *wanted;
    if (matched)
        *slot = desired;
    else
        *wanted = *slot;
    wide_release();
    return matched;
}
