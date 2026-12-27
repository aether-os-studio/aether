/* What a 32-bit core cannot do itself: 64-bit division and atomics clang emits
 * calls for, which a soft-float kernel cannot link from a cross lib. */
#include <kernel/base.h>
#include <kernel/spinlock.h>

/* Restoring division, scaled so the loop runs once per significant bit. */
unsigned long long __udivdi3(unsigned long long numerator,
                             unsigned long long denominator) {
    if (denominator == 0)
        return 0;
    unsigned int shift = 0;
    while ((denominator & (UINT64_C(1) << 63)) == 0 &&
           denominator <= (numerator >> 1)) {
        denominator <<= 1;
        ++shift;
    }

    unsigned long long quotient = 0;
    for (;;) {
        if (numerator >= denominator) {
            numerator -= denominator;
            quotient |= UINT64_C(1) << shift;
        }
        if (shift == 0)
            break;
        denominator >>= 1;
        --shift;
    }
    return quotient;
}

/* The eight-byte counters live behind a lock of their own. Interrupts stay
 * masked while it is held, so nothing can re-enter these on the same core. */
static struct spinlock wide_lock;

unsigned long long __atomic_load_8(const volatile void *pointer, int model) {
    (void)model;
    uint64_t flags = spin_lock_irqsave(&wide_lock);
    unsigned long long value = *(const volatile unsigned long long *)pointer;
    spin_unlock_irqrestore(&wide_lock, flags);
    return value;
}

void __atomic_store_8(volatile void *pointer, unsigned long long value,
                      int model) {
    (void)model;
    uint64_t flags = spin_lock_irqsave(&wide_lock);
    *(volatile unsigned long long *)pointer = value;
    spin_unlock_irqrestore(&wide_lock, flags);
}

unsigned long long __atomic_exchange_8(volatile void *pointer,
                                       unsigned long long value, int model) {
    (void)model;
    uint64_t flags = spin_lock_irqsave(&wide_lock);
    volatile unsigned long long *slot = pointer;
    unsigned long long previous = *slot;
    *slot = value;
    spin_unlock_irqrestore(&wide_lock, flags);
    return previous;
}

unsigned long long __atomic_fetch_add_8(volatile void *pointer,
                                        unsigned long long value, int model) {
    (void)model;
    uint64_t flags = spin_lock_irqsave(&wide_lock);
    volatile unsigned long long *slot = pointer;
    unsigned long long previous = *slot;
    *slot = previous + value;
    spin_unlock_irqrestore(&wide_lock, flags);
    return previous;
}

unsigned long long __atomic_fetch_sub_8(volatile void *pointer,
                                        unsigned long long value, int model) {
    (void)model;
    uint64_t flags = spin_lock_irqsave(&wide_lock);
    volatile unsigned long long *slot = pointer;
    unsigned long long previous = *slot;
    *slot = previous - value;
    spin_unlock_irqrestore(&wide_lock, flags);
    return previous;
}

bool __atomic_compare_exchange_8(volatile void *pointer, void *expected,
                                 unsigned long long desired, bool weak,
                                 int success, int failure) {
    (void)weak;
    (void)success;
    (void)failure;
    uint64_t flags = spin_lock_irqsave(&wide_lock);
    volatile unsigned long long *slot = pointer;
    unsigned long long *wanted = expected;
    bool matched = *slot == *wanted;
    if (matched)
        *slot = desired;
    else
        *wanted = *slot;
    spin_unlock_irqrestore(&wide_lock, flags);
    return matched;
}
