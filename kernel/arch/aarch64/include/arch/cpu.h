#ifndef ARCH_CPU_H
#define ARCH_CPU_H
#include <kernel/base.h>
#include <arch/thread.h>
#include <stdatomic.h>
struct cpu;
struct thread;
struct arch_cpu {
    atomic_uint ipi_pending;
    /* This interface's bit in GICD_ITARGETSR, which SGIs are addressed by. */
    uint8_t gic_target;
    /* The idle flow's stack and context. */
    uintptr_t idle_stack_top;
    struct arch_context idle;
    struct thread *fp_owner;
};
/* The processor's own record, which user code cannot reach: TPIDR_EL1. */
static inline struct cpu *arch_cpu_current(void) {
    struct cpu *cpu;
    __asm__ volatile("mrs %0, tpidr_el1" : "=r"(cpu));
    return cpu;
}
static inline void arch_cpu_set_current(struct cpu *cpu) {
    __asm__ volatile("msr tpidr_el1, %0" ::"r"(cpu) : "memory");
}
uint64_t arch_cpu_id(void);
static inline void arch_cpu_secondary_init(void) {}
static inline void arch_cpu_ist_init(struct cpu *cpu) { (void)cpu; }
int64_t arch_cpu_start(uint64_t identifier, struct cpu *cpu);
NORETURN void arch_cpu_off(void);
bool arch_ipi_send(uint64_t identifier, unsigned int interrupt);
bool arch_interrupt_cpu_init(void);
#endif
