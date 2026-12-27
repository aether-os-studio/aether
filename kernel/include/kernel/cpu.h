#ifndef KERNEL_CPU_H
#define KERNEL_CPU_H

#include <arch/cpu.h>
#include <kernel/boot_info.h>
#include <stdatomic.h>
#include <kernel/scheduler.h>

enum cpu_state { CPU_OFFLINE, CPU_STARTING, CPU_ONLINE, CPU_FAILED };
enum ipi_kind { IPI_RESCHEDULE, IPI_NOTIFY, IPI_TLB, IPI_STOP };

struct wait_group;
struct thread;

struct wait_cache {
    struct wait_group *first;
    unsigned int count;
};

struct cpu {
    uintptr_t stack_top;
    void *stack_allocation;
    uint64_t hardware_id;
    size_t index;
    uint32_t signature;
    atomic_uint state;
    atomic_uint_fast64_t timer_ticks;
    atomic_uint_fast64_t notifications;
    atomic_bool need_reschedule;
    atomic_bool wake_preempt;
    atomic_bool yielded;
    struct arch_cpu arch;
    struct address_space *address_space;
    struct run_queue run_queue;
    /* The thread this processor has switched away from, whose stack stays
       pinned until the switch has left it. */
    struct thread *releasing;
    struct wait_cache waits[2];
    atomic_bool idle_polling;
    uint64_t idle_poll_until;
} ALIGNED(64);

bool cpu_init(const struct boot_info *info);
size_t cpu_start_all(void);
size_t cpu_count(void);
struct cpu *cpu_get(size_t index);
void cpu_handle_ipi(unsigned int interrupt);
NORETURN void cpu_secondary_main(struct cpu *cpu);
NORETURN void cpu_idle(void);

#endif
