#ifndef ARCH_PLATFORM_H
#define ARCH_PLATFORM_H

#include <kernel/base.h>
#include <kernel/boot_info.h>

#define PAGE_SIZE UINT64_C(4096)
/* TTBR1 is the direct map; the kernel runs from the alias of its load address.
 */
#define KERNEL_DIRECT_BASE UINT64_C(0xffff000000000000)
#define PHYSICAL_LIMIT (UINT64_C(1) << 44)
#define DEVICE_LIMIT (UINT64_C(1) << 48)
/* TTBR0 is the user half, as wide as the kernel's. */
#define USER_LIMIT (UINT64_C(1) << 48)
#define ARCH_IDLE_POLL_NS UINT64_C(0)

/* An exception frame: general registers, return state and the user TLS. */
struct arch_frame {
    uint64_t registers[31];
    uint64_t sp;
    uint64_t pc;
    uint64_t status;
    uint64_t syndrome;
    uint64_t fault_address;
    uint64_t tls;
    uint64_t reserved;
};

static inline void *phys_to_virt(uint64_t physical) {
    return (void *)(uintptr_t)(physical + KERNEL_DIRECT_BASE);
}
static inline uint64_t virt_to_phys(const void *address) {
    return (uintptr_t)address - KERNEL_DIRECT_BASE;
}
static inline uint64_t arch_irq_save(void) {
    uint64_t flags;
    __asm__ volatile("mrs %0, daif\nmsr daifset, #2" : "=r"(flags)::"memory");
    return flags;
}
static inline void arch_irq_restore(uint64_t flags) {
    __asm__ volatile("msr daif, %0" ::"r"(flags) : "memory");
}
static inline void arch_irq_enable(void) {
    __asm__ volatile("msr daifclr, #2" ::: "memory");
}
/* A masked interrupt still ends WFI, and is taken once it is unmasked. */
static inline void arch_wait(void) {
    __asm__ volatile("dsb sy\nwfi\nmsr daifclr, #2\nisb\nmsr daifset, #2" ::
                         : "memory");
}
static inline void arch_relax(void) { __asm__ volatile("yield" ::: "memory"); }
static inline void arch_barrier(void) {
    __asm__ volatile("dmb sy" ::: "memory");
}

bool arch_boot_info(const void *argument, uint64_t boot_level,
                    struct boot_info *info);
bool arch_console_init(const struct boot_info *info);
void arch_console_putc(char character);
bool arch_interrupt_init(const struct boot_info *info);
bool arch_interrupt_cpu_init(void);
bool arch_timer_init(const struct boot_info *info);
void arch_timer_rearm(void);
uint64_t arch_time_ns(void);
void arch_timer_jitter(uint32_t pool[8], uint64_t *ticks);
bool arch_rtc_init(const struct boot_info *info);
bool arch_rtc_seconds(uint64_t *seconds);
int arch_random_read(void *buffer, size_t length);
int arch_timing_random_read(void *buffer, size_t length);
void arch_power_init(const struct boot_info *info);
NORETURN void arch_shutdown(void);
NORETURN void arch_halt(void);
void arch_exception(struct arch_frame *frame, uint64_t kind);

#endif
