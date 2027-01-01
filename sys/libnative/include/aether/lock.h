#ifndef AETHER_LOCK_H
#define AETHER_LOCK_H

#include <stdbool.h>
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#else
#include <stdatomic.h>
#endif

/* A lock two threads of the same program can share. */

/* A lock that is free. */
struct ulock {
    /* Zero when the lock is free, one when it is held and nobody is waiting,
     * two when it is held and somebody is -- the difference between one and two
     * is what tells an unlocking thread whether the system call that wakes a
     * waiter is worth making. */
#ifdef __cplusplus
    unsigned int word;
#else
    atomic_uint word;
#endif
};

#define ULOCK_INITIALIZER {.word = 0}

void ulock_init(struct ulock *lock);

/* Take the lock, waiting until it is free. */
void ulock_lock(struct ulock *lock);
int ulock_lock_until(struct ulock *lock, uint64_t deadline);

/* Take the lock if it is free, and say whether it was. */
bool ulock_try(struct ulock *lock);

/* Give the lock back. The lock must be held, by this thread. */
void ulock_unlock(struct ulock *lock);

#ifdef __cplusplus
}
#endif

#endif
