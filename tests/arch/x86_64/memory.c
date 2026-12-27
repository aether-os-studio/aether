#include "aether_test.h"
#include <kernel/cpu.h>
#include <kernel/page.h>
#include <kernel/log.h>
#include <arch/thread.h>
#include <aether/thread.h>

uint64_t arch_test_entry_stack(uint64_t top) {
    return (top & ~UINT64_C(15)) - 8;
}

static bool cpu_features_valid(void) {
    uint32_t leaf = 0, ebx, ecx = 0, edx;
    __asm__ volatile("cpuid" : "+a"(leaf), "=b"(ebx), "+c"(ecx), "=d"(edx));
    uint32_t maximum = leaf;
    uint64_t control;
    __asm__ volatile("movq %%cr4, %0" : "=r"(control));
    bool segment_bases = false;
    if (maximum >= 7) {
        leaf = 7;
        ecx = 0;
        __asm__ volatile("cpuid" : "+a"(leaf), "=b"(ebx), "+c"(ecx), "=d"(edx));
        segment_bases = (ebx & 1U) != 0;
    }
    if (x86_fsgsbase != segment_bases ||
        ((control & (UINT64_C(1) << 16)) != 0) != segment_bases)
        return false;
    leaf = 1;
    ecx = 0;
    __asm__ volatile("cpuid" : "+a"(leaf), "=b"(ebx), "+c"(ecx), "=d"(edx));
    const uint32_t required = (1U << 26) | (1U << 28);
    if (maximum >= 0x0d && (ecx & required) == required) {
        if ((control & (UINT64_C(1) << 18)) == 0)
            return false;
        uint32_t low, high;
        __asm__ volatile("xgetbv" : "=a"(low), "=d"(high) : "c"(0));
        uint64_t enabled = ((uint64_t)high << 32) | low;
        leaf = 0x0d;
        ecx = 0;
        __asm__ volatile("cpuid" : "+a"(leaf), "=b"(ebx), "+c"(ecx), "=d"(edx));
        if ((enabled & 7U) != 7U || enabled != x86_vector_state_mask ||
            ebx != x86_vector_state_bytes || ebx > AETHER_VECTOR_STATE_BYTES)
            return false;
        leaf = 0x0d;
        ecx = 1;
        __asm__ volatile("cpuid" : "+a"(leaf), "=b"(ebx), "+c"(ecx), "=d"(edx));
        if (x86_xsaveopt != ((leaf & 1U) != 0))
            return false;
    } else if (x86_vector_state_bytes != 0) {
        return false;
    }
    uint32_t mxcsr;
    __asm__ volatile("stmxcsr %0" : "=m"(mxcsr));
    return mxcsr == 0x1f80;
}

static bool register_images_valid(void) {
    struct aether_registers registers = {0};
    const struct aether_thread_options options = {.entry = PAGE_SIZE,
                                                  .stack = 3 * PAGE_SIZE};
    arch_thread_initialize(&registers, &options);
    if (!arch_registers_valid(&registers))
        return false;
    uint32_t mxcsr = UINT32_MAX;
    memcpy(registers.vectors + 24, &mxcsr, sizeof(mxcsr));
    if (arch_registers_valid(&registers))
        return false;
    if (x86_vector_state_bytes != 0) {
        const size_t offsets[] = {512, 520, 528, 568};
        for (size_t index = 0; index < ARRAY_SIZE(offsets); ++index) {
            arch_thread_initialize(&registers, &options);
            uint64_t invalid = UINT64_MAX;
            memcpy(registers.vectors + offsets[index], &invalid,
                   sizeof(invalid));
            if (arch_registers_valid(&registers))
                return false;
        }
    }
    return true;
}

static bool high_memory_valid(void) {
    /* On a large guest, retain low allocations until the allocator reaches a
     * bank above the PCI hole. Exercise the direct map as well as the count. */
    if (arch_cpu_current()->index != 0 ||
        page_total() <= (UINT64_C(1) << 32) / PAGE_SIZE)
        return true;
    uint64_t *held[4] = {0};
    bool found = false;
    for (size_t i = 0; i < ARRAY_SIZE(held); ++i) {
        held[i] = page_alloc(18);
        if (held[i] == NULL)
            break;
        log_printf(LOG_INFO, "memory: allocation at %llx",
                   (unsigned long long)virt_to_phys(held[i]));
        if (virt_to_phys(held[i]) >= (UINT64_C(1) << 32)) {
            size_t last = (PAGE_SIZE << 18) / sizeof(uint64_t) - 1;
            volatile uint64_t *mapped = held[i];
            if (mapped[0] != 0 || mapped[last] != 0)
                break;
            mapped[0] = UINT64_C(0x123456789abcdef0);
            mapped[last] = ~mapped[0];
            found = mapped[0] == UINT64_C(0x123456789abcdef0) &&
                    mapped[last] == UINT64_C(0xedcba9876543210f);
            break;
        }
    }
    for (size_t i = 0; i < ARRAY_SIZE(held); ++i)
        if (held[i] != NULL && !page_free(held[i]))
            found = false;
    return found;
}

bool arch_memory_test(void) {
    if (!cpu_features_valid() || !register_images_valid() ||
        !high_memory_valid())
        return false;
    extern char _text_start[], _rodata_start[], _boot_stack_guard[];
    uint8_t value;
    if (arch_probe_read8(NULL, &value) == 0 ||
        arch_probe_read8(_boot_stack_guard, &value) == 0 ||
        arch_probe_write8(_text_start, 0) == 0 ||
        arch_probe_write8(_rodata_start, 0) == 0)
        return false;
    struct cpu *cpu = arch_cpu_current();
    if (cpu->stack_allocation != NULL &&
        arch_probe_read8(cpu->stack_allocation, &value) == 0)
        return false;
    uint8_t writable = 0;
    return arch_probe_write8(&writable, 0x5a) == 0 && writable == 0x5a &&
           arch_probe_read8(_text_start, &value) == 0;
}
