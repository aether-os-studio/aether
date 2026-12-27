#include <stdint.h>

uint16_t aether_native_machine(void) { return 243; }

/* ELFCLASS32: an object of this port carries 32-bit addresses. */
uint8_t aether_native_class(void) { return 1; }

uint64_t aether_native_stack_alignment(void) { return 16; }
