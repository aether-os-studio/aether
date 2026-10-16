#include <stdint.h>

uint16_t aether_native_machine(void) { return 243; }

/* ELFCLASS32: an object of this port carries 32-bit addresses. */
uint8_t aether_native_class(void) { return 1; }

uint64_t aether_native_hwcap(void) {
    /* Baseline rv32imafc ELF objects. Optional extensions need runtime
     * discovery. */
    return (UINT64_C(1) << ('I' - 'A')) | (UINT64_C(1) << ('M' - 'A')) |
           (UINT64_C(1) << ('A' - 'A')) | (UINT64_C(1) << ('F' - 'A')) |
           (UINT64_C(1) << ('D' - 'A')) | (UINT64_C(1) << ('C' - 'A'));
}

uint64_t aether_native_stack_alignment(void) { return 16; }
