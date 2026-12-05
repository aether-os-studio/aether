#pragma once
#include <linux/types.h>

#define __iomem
/* Aether's supported targets are little-endian. Keep device accesses ordered
 * across weakly ordered CPUs as well as across the compiler. */
static inline void lcompat_io_barrier(void) {
#if defined(__aarch64__)
    __asm__ volatile("dmb osh" ::: "memory");
#elif defined(__riscv)
    __asm__ volatile("fence iorw, iorw" ::: "memory");
#else
    __atomic_thread_fence(__ATOMIC_SEQ_CST);
#endif
}
static inline u16 readw(const volatile void *address) {
    u16 value = *(const volatile u16 *)address;
    lcompat_io_barrier();
    return value;
}
static inline void writew(u16 value, volatile void *address) {
    lcompat_io_barrier();
    *(volatile u16 *)address = value;
}
static inline void writel(u32 value, volatile void *address) {
    lcompat_io_barrier();
    *(volatile u32 *)address = value;
}
void iounmap(volatile void *address);
