#ifndef ARCH_CPU_H
#define ARCH_CPU_H

#include <kernel/base.h>
#include <stdatomic.h>

struct cpu;

struct arch_cpu {
    atomic_uint ipi_pending;
};

static inline struct cpu *arch_cpu_current(void) {
    struct cpu *cpu;
    __asm__ volatile("mv %0, tp" : "=r"(cpu));
    return cpu;
}

static inline void arch_cpu_set_current(struct cpu *cpu) {
    __asm__ volatile("mv tp, %0" ::"r"(cpu) : "memory");
}

uint64_t arch_cpu_id(void);

static inline void arch_cpu_secondary_init(void) {}

static inline void arch_cpu_ist_init(struct cpu *cpu) { (void)cpu; }

int64_t arch_cpu_start(uint64_t identifier, struct cpu *cpu);
NORETURN void arch_cpu_off(void);
bool arch_ipi_send(uint64_t identifier, unsigned int interrupt);
bool arch_interrupt_cpu_init(void);

#endif
