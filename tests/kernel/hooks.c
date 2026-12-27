#include "aether_test.h"
#include <arch/platform.h>
#include <kernel/cpu.h>

static atomic_bool entered[BOOT_MAX_CPUS];

extern void __real_scheduler_idle(void);
extern void __real_cpu_handle_ipi(unsigned int interrupt);

void __wrap_scheduler_idle(void) {
    size_t index = arch_cpu_current()->index;
    if (!atomic_exchange_explicit(&entered[index], true,
                                  memory_order_relaxed)) {
        /* The initial idle entry can still have boot interrupts masked. */
        uint64_t flags = arch_irq_save();
        arch_irq_enable();
        if (index == 0)
            ktest_run();
        else
            ktest_cpu();
        arch_irq_restore(flags);
    }
    ktest_poll();
    __real_scheduler_idle();
}

void __wrap_cpu_handle_ipi(unsigned int interrupt) {
    __real_cpu_handle_ipi(interrupt);
    if (interrupt == IPI_NOTIFY)
        selftest_ipi();
    else if (interrupt == IPI_RESCHEDULE)
        selftest_reschedule();
}
