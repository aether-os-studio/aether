#include <aether/lock.h>

#include <aether/syscall.h>
#include <aether/cpu.h>

_Static_assert(sizeof(atomic_uint) == sizeof(unsigned int) &&
                   _Alignof(atomic_uint) == _Alignof(unsigned int),
               "ulock uses the same storage in C and C++");

/* A deadline that has not arrived and will not: the kernel reads the same
 * value as "no deadline at all" when it is asked to wait. */
#define ULOCK_FOREVER UINT64_MAX

/* The word, as the kernel is given it. */
static const uint32_t *word_of(const struct ulock *lock) {
    return (const uint32_t *)&lock->word;
}

void ulock_init(struct ulock *lock) {
    atomic_store_explicit(&lock->word, 0, memory_order_relaxed);
}

bool ulock_try(struct ulock *lock) {
    /* The lock is free exactly when the word is zero, and taking it is
     * replacing that zero with a one -- which either happens or does not, and
     * the word that was there says which. */
    unsigned int expected = 0;
    bool taken = atomic_compare_exchange_strong_explicit(
        &lock->word, &expected, 1, memory_order_acquire, memory_order_relaxed);
    return taken;
}

int ulock_lock_until(struct ulock *lock, uint64_t deadline) {
    unsigned int expected = 0;
    if (atomic_compare_exchange_strong_explicit(&lock->word, &expected, 1,
                                                memory_order_acquire,
                                                memory_order_relaxed)) {
        return AETHER_OK;
    }
    /* Let short critical sections on another CPU finish before parking. */
    if (aether_online_cpus() > 1) {
        for (unsigned int attempt = 0; attempt < 64; ++attempt) {
            aether_cpu_relax();
            if (atomic_load_explicit(&lock->word, memory_order_relaxed) == 0 &&
                ulock_try(lock))
                return AETHER_OK;
        }
    }
    /* Held. */
    if (expected != 2)
        expected =
            atomic_exchange_explicit(&lock->word, 2, memory_order_acquire);
    while (expected != 0) {
        int status = aether_futex_wait(word_of(lock), 2, deadline);
        if (status != AETHER_OK && status != AETHER_BUSY &&
            status != AETHER_INTERRUPTED)
            return status;
        expected =
            atomic_exchange_explicit(&lock->word, 2, memory_order_acquire);
    }
    return AETHER_OK;
}

void ulock_lock(struct ulock *lock) {
    (void)ulock_lock_until(lock, ULOCK_FOREVER);
}

void ulock_unlock(struct ulock *lock) {
    /* Giving the lock back is dropping the word to zero, and whether anyone has
     * to be told is what the word was before that: one means nobody was
     * waiting, two means somebody was. */
    if (atomic_exchange_explicit(&lock->word, 0, memory_order_release) == 2)
        (void)aether_futex_wake(word_of(lock), 1);
}
