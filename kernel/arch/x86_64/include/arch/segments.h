#ifndef ARCH_SEGMENTS_H
#define ARCH_SEGMENTS_H

#define X86_KERNEL_CS 0x08
#define X86_KERNEL_DS 0x10
#define X86_USER_CS32 0x23
#define X86_USER_DS 0x2b
#define X86_USER_CS64 0x33
#define X86_TSS 0x40

/* The Linux set_thread_area ABI reserves three GDT entries per thread. */
#define X86_TLS_FIRST 12
#define X86_TLS_COUNT 3

#define X86_SYSCALL_FRAME 0x100
#define X86_COMPAT_SYSCALL 0x80

#endif
