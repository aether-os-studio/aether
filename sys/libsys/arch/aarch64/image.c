#include <stdint.h>

uint16_t aether_native_machine(void) { return 183; }

/* ELFCLASS64: an object of this port carries 64-bit addresses. */
uint8_t aether_native_class(void) { return 2; }

uint64_t aether_native_stack_alignment(void) { return 16; }
