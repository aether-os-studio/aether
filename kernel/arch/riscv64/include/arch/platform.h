#ifndef ARCH_PLATFORM_H
#define ARCH_PLATFORM_H

#include <kernel/base.h>
#include <kernel/boot_info.h>

#define PAGE_SIZE UINT64_C(4096)
#define KERNEL_DIRECT_BASE UINT64_C(0xffffffc000000000)
#define PHYSICAL_LIMIT (UINT64_C(1) << 38)
#define DEVICE_LIMIT PHYSICAL_LIMIT
#define USER_LIMIT riscv_user_limit
#define ARCH_IDLE_POLL_NS UINT64_C(0)

extern uint64_t riscv_user_limit;
extern uint64_t riscv_satp_mode;
extern unsigned int riscv_pt_levels;

struct arch_frame {
    uint64_t registers[32];
    uint64_t pc;
    uint64_t status;
    uint64_t cause;
    uint64_t fault_address;
};

static inline void *phys_to_virt(uint64_t physical) {
    return (void *)(uintptr_t)(physical + KERNEL_DIRECT_BASE);
}
static inline uint64_t virt_to_phys(const void *address) {
    return (uintptr_t)address - KERNEL_DIRECT_BASE;
}
static inline uint64_t arch_irq_save(void) {
    uint64_t flags;
    __asm__ volatile("csrrc %0, sstatus, %1"
                     : "=r"(flags)
                     : "r"(2UL)
                     : "memory");
    return flags;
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
void arch_timer_jitter(uint32_t pool[8], uint64_t *ticks);
bool arch_rtc_init(const struct boot_info *info);
bool arch_rtc_seconds(uint64_t *seconds);
int arch_random_read(void *buffer, size_t length);
int arch_timing_random_read(void *buffer, size_t length);
void arch_power_init(const struct boot_info *info);
NORETURN void arch_shutdown(void);
NORETURN void arch_halt(void);
void arch_exception(struct arch_frame *frame, uint64_t unused);
#endif
