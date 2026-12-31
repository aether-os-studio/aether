#ifndef KERNEL_WAIT_H
#define KERNEL_WAIT_H

#include <kernel/resource.h>

struct thread;
struct wait_link;
struct aether_futex_wait;

struct wait_source {
    struct wait_link *first;
    atomic_uint listeners;
    /* Optional user-visible count, updated with the link lifetime. */
    atomic_uint *registered;
    atomic_uint notifier_cpu; /* CPU index + 1; zero is unknown. */
    const _Atomic uint64_t *sequence;
    const _Atomic uint32_t *closed;
};

struct wait_target {
    struct resource *resource;
    struct wait_source *source;
    uint64_t sequence;
};

uint64_t wait_lock(void);
void wait_unlock(uint64_t flags);
/* Release this CPU's unused cached wait groups. Active waits are untouched. */
void wait_cache_release(void);
bool wait_cancel_locked(struct thread *thread);
void wait_interrupt_locked(struct thread *thread);
void wait_notify(struct wait_source *source);
void wait_expire(uint64_t now);
uint64_t wait_next_deadline(void);
int wait_current(const struct wait_target *targets, size_t count,
                 uint64_t deadline);
int wait_current_preserving(const struct wait_target *targets, size_t count,
                            uint64_t deadline);
/* Whether the current thread still has a registered wait. */
bool wait_current_installed(void);
int futex_wait(uint64_t address, uint32_t expected, uint64_t deadline);
int wait_sources(const struct wait_target *targets, size_t count,
                 const struct aether_futex_wait *words, size_t n_words,
                 uint64_t deadline);
struct resource *futex_guard_create(uint64_t address, int *error);
int64_t futex_wake(uint64_t address, uint32_t count);

#endif
