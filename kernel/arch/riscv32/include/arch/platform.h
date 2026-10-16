#ifndef ARCH_PLATFORM_H
#define ARCH_PLATFORM_H

#include <kernel/base.h>
#include <kernel/boot_info.h>

#define PAGE_SIZE UINT64_C(4096)

/* Sv32 leaves the kernel the top of the 32-bit space. A board says where its
 * RAM starts, so the direct map can put it there and end user space below. */
#define KERNEL_DIRECT_BASE AETHER_DIRECT_OFFSET
#define PHYSICAL_LIMIT AETHER_PHYSICAL_LIMIT
#define DEVICE_LIMIT PHYSICAL_LIMIT
#define USER_LIMIT ((uint64_t)AETHER_USER_LIMIT)
#define ARCH_IDLE_POLL_NS UINT64_C(0)

/* x0 is stored as zero; x1..x31 follow it in order, then the trap CSRs. */
struct arch_frame {
    uint32_t registers[32];
    uint32_t pc;
    uint32_t status;
    uint32_t cause;
    uint32_t fault_address;
};

static inline void *phys_to_virt(uint64_t physical) {
    return (void *)(uintptr_t)((uint32_t)physical +
                               (uint32_t)KERNEL_DIRECT_BASE);
}

static inline uint64_t virt_to_phys(const void *address) {
    return (uint32_t)((uintptr_t)address - (uint32_t)KERNEL_DIRECT_BASE);
}

/* Masking interrupts, and the fences the shared-memory paths need. */
static inline uint32_t arch_irq_save(void) {
    unsigned long flags;
    __asm__ volatile("csrrc %0, sstatus, %1"
                     : "=r"(flags)
                     : "r"(2UL)
                     : "memory");
    return (uint32_t)flags;
}

static inline void arch_irq_restore(uint64_t flags) {
    if ((flags & 2) != 0)
        __asm__ volatile("csrsi sstatus, 2" ::: "memory");
    else
        __asm__ volatile("csrci sstatus, 2" ::: "memory");
}

static inline void arch_irq_enable(void) {
    __asm__ volatile("csrsi sstatus, 2" ::: "memory");
}

static inline void arch_wait(void) {
    __asm__ volatile("csrsi sstatus, 2\nwfi\ncsrci sstatus, 2" ::: "memory");
}

static inline void arch_relax(void) { __asm__ volatile("nop" ::: "memory"); }

static inline void arch_barrier(void) {
    __asm__ volatile("fence iorw, iorw" ::: "memory");
}

/* Whole boot sequence, then the pieces it brings up in order. */
bool arch_boot_info(const void *argument, uint64_t hart,
                    struct boot_info *info);
bool arch_console_init(const struct boot_info *info);
void arch_console_putc(char character);

bool arch_interrupt_init(const struct boot_info *info);
bool arch_interrupt_cpu_init(void);
bool arch_timer_init(const struct boot_info *info);
void arch_timer_rearm(void);
uint32_t arch_interrupt_ack(void);
void arch_interrupt_end(uint32_t interrupt);
void arch_interrupt_disable(uint32_t interrupt);
bool arch_interrupt_is_timer(uint32_t interrupt);
uint64_t arch_time_ns(void);
/* How late each timer interrupt landed against the deadline it was
 * handed, folded together, and how many ticks went into it: the
 * entropy a board with no generator of its own has to offer. */
void arch_timer_jitter(uint32_t pool[8], uint64_t *ticks);

bool arch_rtc_init(const struct boot_info *info);
bool arch_rtc_seconds(uint64_t *seconds);
int arch_random_read(void *buffer, size_t length);
/* What a board that carries a generator keeps for itself: the
 * backend for `arch_random_read` when there is no device. */
int arch_timing_random_read(void *buffer, size_t length);
void arch_power_init(const struct boot_info *info);

NORETURN void arch_shutdown(void);
NORETURN void arch_halt(void);
void arch_exception(struct arch_frame *frame, uint64_t unused);

#endif
