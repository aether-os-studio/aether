#include <arch/platform.h>
#include <arch/mmu.h>
#include <arch/pagetable.h>
#include <arch/thread.h>
#include <kernel/cpu.h>
#include <kernel/log.h>
#include <kernel/page.h>
#include <kernel/resource.h>

#define CPU_STACK_ORDER 3
#define CPU_START_TIMEOUT_NS UINT64_C(2000000000)

static struct cpu *processors;
static size_t processor_count;

_Static_assert(offsetof(struct cpu, stack_top) == 0,
               "secondary boot stack ABI mismatch");

bool cpu_init(const struct boot_info *info) {
    if (info->cpu_count == 0 || info->cpu_count > BOOT_MAX_CPUS)
        return false;
    size_t bytes = info->cpu_count * sizeof(struct cpu);
    unsigned int order = 0;
    while (((size_t)PAGE_SIZE << order) < bytes)
        ++order;
    processors = page_alloc(order);
    if (processors == NULL)
        return false;
    uint64_t boot_id = arch_cpu_id();
    bool found = false;
    processor_count = info->cpu_count;
    for (size_t index = 0; index < processor_count; ++index) {
        struct cpu *cpu = &processors[index];
        cpu->index = index;
        cpu->hardware_id = info->cpu_ids[index];
        cpu->signature = 0;
        atomic_init(&cpu->state, CPU_OFFLINE);
        atomic_init(&cpu->timer_ticks, 0);
        atomic_init(&cpu->notifications, 0);
        atomic_init(&cpu->need_reschedule, false);
        atomic_init(&cpu->wake_preempt, false);
        atomic_init(&cpu->yielded, false);
        atomic_init(&cpu->idle_polling, false);
        cpu->idle_poll_until = 0;
        atomic_init(&cpu->run_queue.load, 0);
        arch_cpu_ist_init(cpu);
        if (cpu->hardware_id == boot_id) {
            arch_cpu_set_current(cpu);
            cpu->stack_top = arch_boot_stack_top();
            atomic_store_explicit(&cpu->state, CPU_ONLINE,
                                  memory_order_relaxed);
            found = true;
        } else {
            cpu->stack_allocation = page_alloc(CPU_STACK_ORDER);
            if (cpu->stack_allocation != NULL)
                cpu->stack_top = (uintptr_t)cpu->stack_allocation +
                                 (PAGE_SIZE << CPU_STACK_ORDER);
        }
    }
    return found;
}

size_t cpu_count(void) { return processor_count; }

struct cpu *cpu_get(size_t index) {
    return index < processor_count ? &processors[index] : NULL;
}

size_t cpu_start_all(void) {
    size_t online = 1;
    for (size_t index = 0; index < processor_count; ++index) {
        struct cpu *cpu = &processors[index];
        if (cpu == arch_cpu_current())
            continue;
        if (cpu->stack_allocation == NULL) {
            log_printf(LOG_WARN, "CPU %zu: no memory for kernel stack", index);
            continue;
        }
        atomic_store_explicit(&cpu->state, CPU_STARTING, memory_order_release);
        int64_t result = arch_cpu_start(cpu->hardware_id, cpu);
        if (result != 0) {
            log_printf(LOG_WARN, "CPU %zu: start operation returned %lld",
                       index, (long long)result);
            atomic_store_explicit(&cpu->state, CPU_FAILED,
                                  memory_order_release);
            continue;
        }
        uint64_t start = arch_time_ns();
        while (atomic_load_explicit(&cpu->state, memory_order_acquire) ==
                   CPU_STARTING &&
               arch_time_ns() - start < CPU_START_TIMEOUT_NS)
            arch_relax();
        if (atomic_load_explicit(&cpu->state, memory_order_acquire) ==
            CPU_ONLINE) {
            ++online;
        } else {
            unsigned int expected = CPU_STARTING;
            (void)atomic_compare_exchange_strong_explicit(
                &cpu->state, &expected, CPU_FAILED, memory_order_acq_rel,
                memory_order_acquire);
            if (expected == CPU_ONLINE)
                ++online;
            else
                log_printf(LOG_WARN, "CPU %zu: startup failed or timed out",
                           index);
        }
    }
    return online;
}

void cpu_handle_ipi(unsigned int interrupt) {
    struct cpu *cpu = arch_cpu_current();
    /* Reschedule requests are published before sending the IPI. */
    if (interrupt == IPI_NOTIFY) {
        atomic_fetch_add_explicit(&cpu->notifications, 1, memory_order_relaxed);
    } else if (interrupt == IPI_TLB)
        arch_user_invalidate_cpu();
    else if (interrupt == IPI_STOP)
        arch_halt();
}

NORETURN void cpu_secondary_main(struct cpu *cpu) {
    /* Before anything reads a segment base, and before the base a parked
     * user would leave there is written through the FSGSBASE instructions,
     * which this processor has not permitted yet. */
    arch_cpu_secondary_init();
    arch_cpu_set_current(cpu);
    arch_kernel_memory_activate();
    arch_thread_cpu_init();
    if (cpu->hardware_id != arch_cpu_id() || !arch_interrupt_cpu_init()) {
        atomic_store_explicit(&cpu->state, CPU_FAILED, memory_order_release);
        arch_cpu_off();
    }
    arch_timer_rearm();
    unsigned int expected = CPU_STARTING;
    if (!atomic_compare_exchange_strong_explicit(
            &cpu->state, &expected, CPU_ONLINE, memory_order_release,
            memory_order_relaxed))
        arch_cpu_off();
    arch_irq_enable();
    cpu_idle();
}

NORETURN void cpu_idle(void) {
    for (;;) {
        (void)resource_reap(64);
        scheduler_idle();
    }
}
