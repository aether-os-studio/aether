#ifndef TEST_ARCH_CPU_H
#define TEST_ARCH_CPU_H

#include <kernel/base.h>

struct cpu;
struct arch_cpu {
    uint8_t reserved;
};

struct cpu *arch_cpu_current(void);

#endif
