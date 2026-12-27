#include "aether_test.h"
#include <kernel/cpu.h>

uint64_t arch_test_entry_stack(uint64_t top) { return top & ~UINT64_C(15); }

bool arch_memory_test(void) {
    uint32_t satp;
    __asm__ volatile("csrr %0, satp" : "=r"(satp));
    /* Sv32 is the only mode there is, and its one-bit selector sits at the
     * top of satp. The direct map starts where user space has to end. */
    if ((satp >> 31) != 1 || USER_LIMIT > KERNEL_DIRECT_BASE)
        return false;

    extern char _text_start[], _rodata_start[], _boot_stack_guard[];
    uint8_t value;
    if (arch_probe_read8(NULL, &value) == 0 ||
        arch_probe_read8(phys_to_virt(0), &value) == 0 ||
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
