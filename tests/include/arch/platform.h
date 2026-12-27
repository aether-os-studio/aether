#ifndef TEST_ARCH_PLATFORM_H
#define TEST_ARCH_PLATFORM_H

#include <kernel/base.h>
#include <stdatomic.h>

#define PAGE_SIZE UINT64_C(4096)
#define PHYSICAL_LIMIT (UINT64_C(1) << 39)
#define USER_LIMIT (UINT64_C(1) << 39)
/* The window a device's BAR may live in, which is wider than memory: the
 * firmware puts a 64-bit BAR above the top of RAM. */
#define DEVICE_LIMIT (UINT64_C(1) << 52)
#define TEST_PHYSICAL_BASE UINT64_C(0x40000000)

extern unsigned char *test_memory;
extern unsigned int riscv_pt_levels;
uint64_t arch_time_ns(void);

static inline void *phys_to_virt(uint64_t physical) {
    return test_memory + physical - TEST_PHYSICAL_BASE;
}

static inline uint64_t virt_to_phys(const void *address) {
    return (uintptr_t)address - (uintptr_t)test_memory + TEST_PHYSICAL_BASE;
}

static inline uint64_t arch_irq_save(void) { return 0; }

static inline void arch_irq_restore(uint64_t flags) { (void)flags; }

static inline void arch_relax(void) {
    atomic_signal_fence(memory_order_seq_cst);
}

#endif
