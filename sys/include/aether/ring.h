#ifndef AETHER_RING_H
#define AETHER_RING_H

#include <aether/cpu.h>
#include <aether/ipc.h>
#include <aether/syscall.h>
#include <stdatomic.h>
#include <stdint.h>

/* The ring of bytes a stream carries, as both ends of it see it. */

/* What the header says it is. */
#define AETHER_RING_VERSION 0x52494E34U
#define AETHER_RING_WAITERS UINT32_C(0x80000000)
#define AETHER_RING_SPINS 256U
/* The most that is written in one piece. */
#define AETHER_RING_ATOMIC_SIZE 4096U
/* Which ways of a stream are over. */
#define AETHER_RING_READERS 1U
#define AETHER_RING_WRITERS 2U
/* On a duplex socket, poll needs the shutdown state of both directions even
 * when it is watching only one of the two rings. */
#define AETHER_RING_FORWARD_SHUT 4U
#define AETHER_RING_REVERSE_SHUT 8U
/* The receiver needs authenticated ancillary data for each write. Such writes
 * go through the POSIX server, which owns the sender's credentials. */
#define AETHER_RING_METADATA 1U
/* Wake everybody waiting on a word. */
#define AETHER_RING_ALL UINT32_MAX

struct aether_ring {
    /* Fixed when the ring is made and never written again, so that an end can
     * size its own mapping and find the bytes in it without asking the server
     * anything. */
    _Atomic uint32_t version;
    _Atomic uint32_t capacity;
    _Atomic uint32_t offset;
    /* The bytes: where the oldest one is within the data area, and how many
     * there are. */
    _Atomic uint32_t begin;
    _Atomic uint32_t used;
    /* Zero when the ring is free, one when it is held, two when it is held and
     * somebody is waiting for it -- the same three states `struct ulock` keeps
     * in its word, and for the same reason: the difference between one and two
     * is what says whether giving the lock back owes anybody a wake-up. */
    _Atomic uint32_t lock;
    _Atomic uint32_t ended;
    _Atomic uint32_t messages;
    /* The two words a sleeping end waits on, and the reason the kernel's futex
     * is enough here. */
    _Atomic uint32_t waiting;
    _Atomic uint32_t space;
    /* Updated by the server when receiver socket options change. */
    _Atomic uint32_t metadata;
    _Atomic uint32_t reserved;
    /* How many bytes have ever been written here. */
    _Atomic uint64_t written;
};

/* Take the ring's lock if it is free, and say whether it was. */
static inline bool aether_ring_try_lock(struct aether_ring *ring) {
    uint32_t expected = 0;
    return atomic_compare_exchange_strong_explicit(
        &ring->lock, &expected, 1, memory_order_acquire, memory_order_relaxed);
}

/* Take the ring's lock, waiting until it is free. */
static inline void aether_ring_lock(struct aether_ring *ring) {
    uint32_t expected = 0;
    if (atomic_compare_exchange_strong_explicit(&ring->lock, &expected, 1,
                                                memory_order_acquire,
                                                memory_order_relaxed))
        return;
    if (aether_online_cpus() > 1) {
        for (unsigned int attempt = 0; attempt < AETHER_RING_SPINS; ++attempt) {
            aether_cpu_relax();
            if (atomic_load_explicit(&ring->lock, memory_order_relaxed) == 0 &&
                aether_ring_try_lock(ring))
                return;
        }
    }
    if (expected != 2)
        expected =
            atomic_exchange_explicit(&ring->lock, 2, memory_order_acquire);
    while (expected != 0) {
        (void)aether_futex_wait((const uint32_t *)&ring->lock, 2,
                                AETHER_WAIT_FOREVER);
        expected =
            atomic_exchange_explicit(&ring->lock, 2, memory_order_acquire);
    }
}

/* Give the lock back, waking the one that is waiting for it if there is one. */
static inline void aether_ring_unlock(struct aether_ring *ring) {
    if (atomic_exchange_explicit(&ring->lock, 0, memory_order_release) == 2)
        (void)aether_futex_wake((const uint32_t *)&ring->lock, 1);
}

static inline uint64_t aether_ring_stamp(const _Atomic uint32_t *word) {
    return (atomic_load_explicit(word, memory_order_acquire) &
            ~AETHER_RING_WAITERS) +
           1U;
}

static inline uint32_t aether_ring_arm(_Atomic uint32_t *word) {
    return atomic_fetch_or_explicit(word, AETHER_RING_WAITERS,
                                    memory_order_acq_rel) |
           AETHER_RING_WAITERS;
}

/* Advance the generation and claim its waiters in one operation. A waiter
 * arming the next generation must not lose its wake to this notification. */
static inline void aether_ring_notify(_Atomic uint32_t *word) {
    uint32_t seen = atomic_load_explicit(word, memory_order_relaxed);
    while (!atomic_compare_exchange_weak_explicit(
        word, &seen, (seen + 1U) & ~AETHER_RING_WAITERS, memory_order_release,
        memory_order_relaxed))
        ;
    if (seen & AETHER_RING_WAITERS)
        (void)aether_futex_wake((const uint32_t *)word, AETHER_RING_ALL);
}

/* Say what the ends of a stream have come to, without taking the lock. */
static inline void aether_ring_publish(struct aether_ring *ring,
                                       uint32_t ended) {
    /* Said once: a call that found the field already saying this has nothing to
     * tell anybody, and a wake-up that wakes nobody costs two system calls (the
     * bump and the waking) on a path that runs whenever the ends of a stream
     * move. */
    if (atomic_exchange_explicit(&ring->ended, ended, memory_order_release) ==
        ended)
        return;
    aether_ring_notify(&ring->waiting);
    aether_ring_notify(&ring->space);
}

/* Sleep until somebody says the word has moved, or until a signal asks for the
 * thread back. */
static inline int aether_ring_wait(_Atomic uint32_t *word, uint32_t seen) {
    if (aether_online_cpus() > 1) {
        for (unsigned int attempt = 0; attempt < AETHER_RING_SPINS; ++attempt) {
            aether_cpu_relax();
            if (atomic_load_explicit(word, memory_order_acquire) != seen)
                return AETHER_OK;
        }
    }
    uint32_t armed = seen | AETHER_RING_WAITERS;
    if (!atomic_compare_exchange_strong_explicit(
            word, &seen, armed, memory_order_acq_rel, memory_order_acquire))
        return AETHER_OK;
    return aether_futex_wait((const uint32_t *)word, armed,
                             AETHER_WAIT_FOREVER);
}

#endif
