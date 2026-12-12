#ifndef ARCH_PLATFORM_H
#define ARCH_PLATFORM_H

#include <kernel/base.h>
#include <kernel/boot_info.h>
#include <arch/physical.h>

#define PAGE_SIZE UINT64_C(4096)
#define KERNEL_DIRECT_BASE UINT64_C(0xffff800000000000)
#define PHYSICAL_LIMIT (UINT64_C(1) << X86_PHYSICAL_BITS)
#define DEVICE_LIMIT (UINT64_C(1) << 52)
#define USER_LIMIT (UINT64_C(1) << 47)
#define ARCH_IDLE_POLL_NS UINT64_C(8000)
#define ARCH_TIMER_WAIT_DEADLINE 1

struct arch_frame {
    uint64_t swapgs;
    uint64_t r15;
    uint64_t r14;
    uint64_t r13;
    uint64_t r12;
    uint64_t r11;
    uint64_t r10;
    uint64_t r9;
    uint64_t r8;
    uint64_t rbp;
    uint64_t rdi;
    uint64_t rsi;
    uint64_t rdx;
    uint64_t rcx;
    uint64_t rbx;
    uint64_t rax;
    uint64_t vector;
    uint64_t error;
    uint64_t pc;
    uint64_t code;
    uint64_t status;
    uint64_t stack;
    uint64_t segment;
};

bool arch_boot_info(const void *argument, uint64_t boot_level,
                    struct boot_info *info);

static inline void *phys_to_virt(uint64_t physical) {
    return (void *)(uintptr_t)(physical + KERNEL_DIRECT_BASE);
}

static inline uint64_t virt_to_phys(const void *virtual_address) {
    return (uint64_t)((uintptr_t)virtual_address - KERNEL_DIRECT_BASE);
}

static inline uint64_t arch_irq_save(void) {
    uint64_t flags;
    __asm__ volatile("pushfq\npopq %0\ncli" : "=r"(flags)::"memory");
    return flags;
}

static inline void arch_irq_restore(uint64_t flags) {
    /* Restore IF without restoring all flags with POPFQ. A section may have
     * enabled interrupts while waiting for an IPI, so restore either state. */
    if ((flags & UINT64_C(0x200)) != 0)
        __asm__ volatile("sti" ::: "memory");
    else
        __asm__ volatile("cli" ::: "memory");
}

static inline void arch_irq_enable(void) {
    __asm__ volatile("sti" ::: "memory");
}
static inline void arch_wait(void) {
    __asm__ volatile("sti\nhlt\ncli" ::: "memory");
}
static inline void arch_relax(void) { __asm__ volatile("pause" ::: "memory"); }
static inline void arch_barrier(void) {
    __asm__ volatile("mfence" ::: "memory");
}

bool arch_console_init(const struct boot_info *info);
void arch_console_putc(char character);
bool arch_interrupt_init(const struct boot_info *info);
bool arch_timer_init(const struct boot_info *info);
void arch_timer_rearm(void);
void arch_timer_interrupt(void);
void arch_timer_wait_deadline(uint64_t deadline);
uint32_t arch_interrupt_ack(void);
void arch_interrupt_end(uint32_t interrupt);
void arch_interrupt_disable(uint32_t interrupt);
bool arch_interrupt_is_timer(uint32_t interrupt);
uint64_t arch_time_ns(void);
bool arch_rtc_init(const struct boot_info *info);
bool arch_rtc_seconds(uint64_t *seconds);
int arch_random_read(void *buffer, size_t length);
void arch_power_init(const struct boot_info *info);
NORETURN void arch_shutdown(void);
NORETURN void arch_halt(void);
void arch_exception(struct arch_frame *frame);

#endif
