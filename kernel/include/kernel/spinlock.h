#ifndef KERNEL_SPINLOCK_H
#define KERNEL_SPINLOCK_H

#include <arch/platform.h>
#include <stdatomic.h>

struct spinlock {
    atomic_bool held;
};

static inline uint64_t spin_lock_irqsave(struct spinlock *lock) {
    uint64_t flags = arch_irq_save();
    while (UNLIKELY(
        atomic_exchange_explicit(&lock->held, true, memory_order_acquire))) {
        arch_irq_restore(flags);
        while (atomic_load_explicit(&lock->held, memory_order_relaxed))
            arch_relax();
        (void)arch_irq_save();
    }
    return flags;
}

static inline void spin_unlock_irqrestore(struct spinlock *lock,
                                          uint64_t flags) {
    atomic_store_explicit(&lock->held, false, memory_order_release);
    arch_irq_restore(flags);
}

#endif
