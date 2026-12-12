#ifndef ARCH_CPU_H
#define ARCH_CPU_H

#include <kernel/base.h>
#include <arch/segments.h>
#include <arch/thread.h>

struct cpu;
struct thread;

#define X86_IO_BITMAP_BYTES 8192
#define X86_TSS_FIXED_SIZE 104

#define X86_MSR_GS_BASE UINT32_C(0xc0000101)
#define X86_MSR_FS_BASE UINT32_C(0xc0000100)
#define X86_MSR_KERNEL_GS_BASE UINT32_C(0xc0000102)

/* FSGSBASE avoids MSR accesses on switches and syscalls. MSR interception
 * depends on the hypervisor. False until CR4.FSGSBASE is enabled. */
extern bool x86_fsgsbase;

/* While in the kernel, SWAPGS parks the user base in this MSR. The parked
 * base is reached by flipping to it; no interrupt may land in between, which
 * the flags held for the flip keep true. */
static inline uint64_t x86_user_gs_base(void) {
    if (LIKELY(x86_fsgsbase)) {
        uint64_t value;
        __asm__ volatile(
            "pushfq\n\tcli\n\tswapgs\n\trdgsbase %0\n\tswapgs\n\tpopfq"
            : "=r"(value)
            :
            : "memory");
        return value;
    }
    uint32_t low, high;
    __asm__ volatile("rdmsr"
                     : "=a"(low), "=d"(high)
                     : "c"(X86_MSR_KERNEL_GS_BASE));
    return (uint64_t)high << 32 | low;
}

static inline void x86_user_gs_base_write(uint64_t value) {
    if (LIKELY(x86_fsgsbase)) {
        __asm__ volatile(
            "pushfq\n\tcli\n\tswapgs\n\twrgsbase %0\n\tswapgs\n\tpopfq"
            :
            : "r"(value)
            : "memory");
        return;
    }
    __asm__ volatile("wrmsr"
                     :
                     : "c"(X86_MSR_KERNEL_GS_BASE), "a"((uint32_t)value),
                       "d"((uint32_t)(value >> 32))
                     : "memory");
}

static inline uint64_t x86_gs_base(void) {
    if (LIKELY(x86_fsgsbase)) {
        uint64_t value;
        __asm__ volatile("rdgsbase %0" : "=r"(value));
        return value;
    }
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(X86_MSR_GS_BASE));
    return (uint64_t)high << 32 | low;
}

static inline uint64_t x86_fs_base(void) {
    if (LIKELY(x86_fsgsbase)) {
        uint64_t value;
        __asm__ volatile("rdfsbase %0" : "=r"(value));
        return value;
    }
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(X86_MSR_FS_BASE));
    return (uint64_t)high << 32 | low;
}

static inline void x86_fs_base_write(uint64_t value) {
    if (LIKELY(x86_fsgsbase)) {
        __asm__ volatile("wrfsbase %0" : : "r"(value) : "memory");
        return;
    }
    __asm__ volatile("wrmsr"
                     :
                     : "c"(X86_MSR_FS_BASE), "a"((uint32_t)value),
                       "d"((uint32_t)(value >> 32))
                     : "memory");
}

bool x86_cpu_enable_fsgsbase(void);

/* What this processor's vector unit holds, and how much of it a thread's
 * register block is keeping. */
extern uint32_t x86_vector_state_bytes;
extern uint64_t x86_vector_state_mask;
extern bool x86_xsaveopt;

bool x86_cpu_enable_vector_state(void);

static inline void x86_cpu_set_ts(void) {
    uint64_t control;
    __asm__ volatile("movq %%cr0, %0" : "=r"(control));
    control |= UINT64_C(1) << 3;
    __asm__ volatile("movq %0, %%cr0" : : "r"(control) : "memory");
}

static inline void x86_cpu_clear_ts(void) {
    __asm__ volatile("clts" ::: "memory");
}

/* What a processor has to arrange for itself before any of the kernel's own
 * code runs on it: on this architecture, permission to read the segment bases
 * with the instructions that do not leave the guest, and the vector states the
 * kernel intends to save. */
static inline void arch_cpu_secondary_init(void) {
    (void)x86_cpu_enable_fsgsbase();
    (void)x86_cpu_enable_vector_state();
}

struct arch_cpu {
    uintptr_t syscall_stack;
    void *ist_allocation;
    uintptr_t ist_top;
    /* Where this processor runs when no thread does, and the context of that
       flow: its own stack, which an idle thread is not. */
    uintptr_t idle_stack_top;
    struct arch_context idle;
    uint32_t apic_id;
    uint64_t timer_tick, timer_deadline;
    uint64_t gdt[X86_TLS_FIRST + X86_TLS_COUNT];
    uint8_t tss[X86_TSS_FIXED_SIZE + X86_IO_BITMAP_BYTES + 1];
    /* Whose vector state is live in the processor, if any. */
    struct thread *fp_owner;
    struct {
        uint32_t base;
        uint32_t length;
    } active_io[8];
    size_t active_io_count;
};

static inline struct cpu *arch_cpu_current(void) {
    return (struct cpu *)(uintptr_t)x86_gs_base();
}

/* Kept on the MSR path on purpose. */
static inline void arch_cpu_set_current(struct cpu *cpu) {
    uint64_t value = (uintptr_t)cpu;
    uint32_t low = (uint32_t)value;
    uint32_t high = (uint32_t)(value >> 32);
    __asm__ volatile("wrmsr"
                     :
                     : "c"(X86_MSR_GS_BASE), "a"(low), "d"(high)
                     : "memory");
    x86_user_gs_base_write(0);
}

static inline uint64_t arch_cpu_id(void) {
    uint32_t eax = 0, ebx, ecx = 0, edx;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    uint32_t maximum = eax;
    if (maximum >= 0x0b) {
        eax = 0x0b;
        ecx = 0;
        __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
        if (ebx != 0)
            return edx;
    }
    eax = 1;
    __asm__ volatile("cpuid" : "+a"(eax), "=b"(ebx), "+c"(ecx), "=d"(edx));
    return ebx >> 24;
}

int64_t arch_cpu_start(uint64_t identifier, struct cpu *cpu);
NORETURN void arch_cpu_off(void);
bool arch_ipi_send(uint64_t identifier, unsigned int interrupt);
bool arch_interrupt_cpu_init(void);

/* Give a processor the stack its own gates run on. */
void arch_cpu_ist_init(struct cpu *cpu);

#endif
