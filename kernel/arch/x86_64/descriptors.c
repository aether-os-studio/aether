#include <arch/platform.h>
#include <aether/thread.h>
#include <kernel/cpu.h>
#include <kernel/page.h>
#include <stdatomic.h>

/* How much of a stack the three vectors that name one get. */
#define CPU_IST_ORDER 1

#define IA32_EFER UINT32_C(0xc0000080)
#define IA32_STAR UINT32_C(0xc0000081)
#define IA32_LSTAR UINT32_C(0xc0000082)
#define IA32_FMASK UINT32_C(0xc0000084)

struct table_pointer {
    uint16_t limit;
    uint64_t base;
} __attribute__((packed));

struct idt_entry {
    uint16_t offset_low;
    uint16_t selector;
    uint8_t ist;
    uint8_t attributes;
    uint16_t offset_middle;
    uint32_t offset_high;
    uint32_t reserved;
} __attribute__((packed));

static struct idt_entry idt[256];
static atomic_bool idt_ready;
extern const uintptr_t x86_vector_table[256];
extern void x86_syscall_entry(void);

static uint64_t msr_read(uint32_t msr) {
    uint32_t low, high;
    __asm__ volatile("rdmsr" : "=a"(low), "=d"(high) : "c"(msr));
    return (uint64_t)high << 32 | low;
}

static void msr_write(uint32_t msr, uint64_t value) {
    __asm__ volatile("wrmsr"
                     :
                     : "c"(msr), "a"((uint32_t)value),
                       "d"((uint32_t)(value >> 32))
                     : "memory");
}

static void idt_initialize(void) {
    bool expected = false;
    if (!atomic_compare_exchange_strong_explicit(&idt_ready, &expected, true,
                                                 memory_order_acq_rel,
                                                 memory_order_acquire))
        return;
    for (size_t vector = 0; vector < ARRAY_SIZE(idt); ++vector) {
        uintptr_t handler = x86_vector_table[vector];
        /* Three of the gates name a stack of their own, which is what the IST
         * field is for. */
        uint8_t ist = vector == 2 || vector == 8 || vector == 18 ? 1 : 0;
        uint8_t attributes =
            vector == 3 || vector == X86_COMPAT_SYSCALL ? 0xee : 0x8e;
        idt[vector] =
            (struct idt_entry){.offset_low = (uint16_t)handler,
                               .selector = X86_KERNEL_CS,
                               .ist = ist,
                               .attributes = attributes,
                               .offset_middle = (uint16_t)(handler >> 16),
                               .offset_high = (uint32_t)(handler >> 32)};
    }
}

static void tss_initialize(struct cpu *cpu) {
    memset(cpu->arch.tss, 0, X86_TSS_FIXED_SIZE);
    memset(cpu->arch.tss + X86_TSS_FIXED_SIZE, 0xff, X86_IO_BITMAP_BYTES + 1);
    memcpy(cpu->arch.tss + 4, &cpu->stack_top, sizeof(cpu->stack_top));
    /* IST1, which is the stack the three gates that name one are pointed at. */
    memcpy(cpu->arch.tss + 36, &cpu->arch.ist_top, sizeof(cpu->arch.ist_top));
    uint16_t iomap = X86_TSS_FIXED_SIZE;
    memcpy(cpu->arch.tss + 102, &iomap, sizeof(iomap));

    cpu->arch.gdt[0] = 0;
    cpu->arch.gdt[1] = UINT64_C(0x00af9a000000ffff);
    cpu->arch.gdt[2] = UINT64_C(0x00cf92000000ffff);
    cpu->arch.gdt[X86_USER_CS32 >> 3] = UINT64_C(0x00cffa000000ffff);
    cpu->arch.gdt[X86_USER_DS >> 3] = UINT64_C(0x00cff2000000ffff);
    cpu->arch.gdt[X86_USER_CS64 >> 3] = UINT64_C(0x00affa000000ffff);
    uintptr_t base = (uintptr_t)cpu->arch.tss;
    uint64_t limit = sizeof(cpu->arch.tss) - 1;
    cpu->arch.gdt[X86_TSS >> 3] = limit | ((base & UINT64_C(0xffffff)) << 16) |
                                  (UINT64_C(0x89) << 40) |
                                  (((base >> 24) & UINT64_C(0xff)) << 56);
    cpu->arch.gdt[(X86_TSS >> 3) + 1] = base >> 32;
    struct table_pointer pointer = {.limit =
                                        (uint16_t)(sizeof(cpu->arch.gdt) - 1),
                                    .base = (uintptr_t)cpu->arch.gdt};
    __asm__ volatile("lgdt %0" : : "m"(pointer) : "memory");
    __asm__ volatile("pushq $0x08\n"
                     "leaq 1f(%%rip), %%rax\n"
                     "pushq %%rax\n"
                     "lretq\n"
                     "1:"
                     :
                     :
                     : "rax", "memory");
    uint16_t data = X86_KERNEL_DS;
    __asm__ volatile("movw %0, %%ds\nmovw %0, %%es\nmovw %0, %%ss"
                     :
                     : "r"(data)
                     : "memory");
    __asm__ volatile("ltr %0" : : "r"((uint16_t)X86_TSS) : "memory");
}

/* Turn on the segment-base instructions, if this processor has them. */
bool x86_fsgsbase;

bool x86_cpu_enable_fsgsbase(void) {
    uint32_t maximum = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "+a"(maximum), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if (maximum < 7)
        return false;
    uint32_t leaf = 7, subleaf = 0;
    __asm__ volatile("cpuid" : "+a"(leaf), "=b"(ebx), "+c"(subleaf), "=d"(edx));
    if ((ebx & UINT32_C(1)) == 0)
        return false;
    uint64_t control;
    __asm__ volatile("movq %%cr4, %0" : "=r"(control));
    control |= UINT64_C(1) << 16;
    __asm__ volatile("movq %0, %%cr4" : : "r"(control) : "memory");
    x86_fsgsbase = true;
    return true;
}

/* Turn on the vector states this processor has, and learn how long they are. */
#define X86_XCR0_X87 (UINT64_C(1) << 0)
#define X86_XCR0_SSE (UINT64_C(1) << 1)
#define X86_XCR0_AVX (UINT64_C(1) << 2)
/* The mask registers, ZMM's upper halves, and ZMM16 to ZMM31: XCR0 bits 5, 6
 * and 7, which one instruction enables or refuses as a group. */
#define X86_XCR0_AVX512 (UINT64_C(0x7) << 5)
#define X86_CR4_OSXSAVE (UINT64_C(1) << 18)
#define X86_CPUID_FEATURES UINT32_C(1)
#define X86_CPUID_STATE UINT32_C(0x0d)
/* XSAVEOPT is CPUID(D,1).EAX bit 0. */
#define X86_XSTATE_OPTIMISED UINT32_C(1)

uint32_t x86_vector_state_bytes;
uint64_t x86_vector_state_mask;
bool x86_xsaveopt;

static uint64_t x86_xcr0_read(void) {
    uint32_t low, high;
    __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
    return (uint64_t)high << 32 | low;
}

static void x86_xcr0_write(uint64_t value) {
    __asm__ volatile("xsetbv"
                     :
                     : "c"(0), "a"((uint32_t)value),
                       "d"((uint32_t)(value >> 32))
                     : "memory");
}

/* Subleaf 0 describes states; subleaf 1 describes save instructions. */
static uint32_t x86_state_attributes(uint32_t subleaf) {
    uint32_t leaf = X86_CPUID_STATE, size = 0, edx = 0;
    __asm__ volatile("cpuid"
                     : "+a"(leaf), "=b"(size), "+c"(subleaf), "=d"(edx));
    return leaf;
}

/* The length of the area the states in XCR0 need, which is EBX of the same
 * leaf -- and reads differently before and after they are enabled. */
static uint32_t x86_state_area_size(void) {
    uint32_t leaf = X86_CPUID_STATE, size = 0, subleaf = 0, edx = 0;
    __asm__ volatile("cpuid"
                     : "+a"(leaf), "=b"(size), "+c"(subleaf), "=d"(edx));
    return size;
}

bool x86_cpu_enable_vector_state(void) {
    uint32_t maximum = 0, ebx = 0, ecx = 0, edx = 0;
    __asm__ volatile("cpuid" : "+a"(maximum), "=b"(ebx), "+c"(ecx), "=d"(edx));
    if (maximum < X86_CPUID_STATE)
        return false;
    uint32_t leaf = X86_CPUID_FEATURES;
    ecx = 0;
    __asm__ volatile("cpuid" : "+a"(leaf), "=b"(ebx), "+c"(ecx), "=d"(edx));
    /* OSXSAVE reflects CR4, which we enable below. */
    uint32_t required = (UINT32_C(1) << 26) | (UINT32_C(1) << 28);
    if ((ecx & required) != required)
        return false;

    uint64_t control;
    __asm__ volatile("movq %%cr4, %0" : "=r"(control));
    control |= X86_CR4_OSXSAVE;
    __asm__ volatile("movq %0, %%cr4" : : "r"(control) : "memory");

    uint64_t mask = X86_XCR0_X87 | X86_XCR0_SSE | X86_XCR0_AVX;
    x86_xcr0_write(mask);
    if ((x86_xcr0_read() & mask) != mask)
        return false;
    uint32_t states = x86_state_attributes(0);
    uint32_t size = x86_state_area_size();

    if ((states & X86_XCR0_AVX512) == X86_XCR0_AVX512) {
        uint64_t wide = mask | X86_XCR0_AVX512;
        x86_xcr0_write(wide);
        uint32_t wide_size = x86_state_area_size();
        if ((x86_xcr0_read() & wide) == wide &&
            wide_size <= AETHER_VECTOR_STATE_BYTES) {
            mask = wide;
            size = wide_size;
        } else {
            x86_xcr0_write(mask);
        }
    }
    if (size == 0 || size > AETHER_VECTOR_STATE_BYTES) {
        /* Nowhere to save the wider states, so leave the kernel saving x87 and
         * SSE with FXSAVE rather than writing past the end of a thread. */
        x86_xcr0_write(X86_XCR0_X87 | X86_XCR0_SSE);
        return false;
    }

    uint32_t attributes = x86_state_attributes(1);
    x86_xsaveopt = (attributes & X86_XSTATE_OPTIMISED) != 0;
    x86_vector_state_mask = mask;
    x86_vector_state_bytes = size;
    return true;
}

void arch_cpu_ist_init(struct cpu *cpu) {
    cpu->arch.ist_allocation = page_alloc(CPU_IST_ORDER);
    if (cpu->arch.ist_allocation != NULL) {
        /* Keep a trusted CPU pointer above the IST frame. FSGSBASE lets user
         * code choose any canonical GS base, including a high address. */
        cpu->arch.ist_top = (uintptr_t)cpu->arch.ist_allocation +
                            (PAGE_SIZE << CPU_IST_ORDER) - 16;
        *(struct cpu **)cpu->arch.ist_top = cpu;
    }
}

void arch_descriptor_cpu_init(void) {
    (void)x86_cpu_enable_fsgsbase();
    (void)x86_cpu_enable_vector_state();
    struct cpu *cpu = arch_cpu_current();
    idt_initialize();
    tss_initialize(cpu);
    struct table_pointer pointer = {.limit = (uint16_t)(sizeof(idt) - 1),
                                    .base = (uintptr_t)idt};
    __asm__ volatile("lidt %0" : : "m"(pointer) : "memory");

    uint64_t control;
    __asm__ volatile("movq %%cr0, %0" : "=r"(control));
    control = (control & ~(UINT64_C(1) << 2)) | (UINT64_C(1) << 1);
    __asm__ volatile("movq %0, %%cr0" : : "r"(control) : "memory");
    __asm__ volatile("movq %%cr4, %0" : "=r"(control));
    control |= (UINT64_C(1) << 9) | (UINT64_C(1) << 10);
    __asm__ volatile("movq %0, %%cr4" : : "r"(control) : "memory");
    __asm__ volatile("fninit" ::: "memory");
    uint32_t mxcsr = 0x1f80;
    __asm__ volatile("ldmxcsr %0" : : "m"(mxcsr) : "memory");

    uint64_t efer = msr_read(IA32_EFER) | 1;
    msr_write(IA32_EFER, efer);
    msr_write(IA32_STAR, ((uint64_t)X86_USER_CS32 << 48) |
                             ((uint64_t)X86_KERNEL_CS << 32));
    msr_write(IA32_LSTAR, (uintptr_t)x86_syscall_entry);
    msr_write(IA32_FMASK, (UINT64_C(1) << 9) | (UINT64_C(1) << 10));
}
