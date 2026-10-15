#ifndef ARCH_PHYSICAL_H
#define ARCH_PHYSICAL_H

/* The bootstrap direct map must cover every RAM bank the allocator accepts. */
#define X86_PHYSICAL_BITS 36
#define X86_BOOT_PD_COUNT (1 << (X86_PHYSICAL_BITS - 30))

#endif
