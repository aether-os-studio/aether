#include <aether/syscall.h>
#include "aether-linux-syscall.h"

extern void __aether_linux_gateway(void) attribute_hidden;

unsigned long __aether_linux_xsave_size attribute_hidden = 512;
unsigned long __aether_linux_xsave_mask attribute_hidden;

int __aether_linux_gateway_init(void) {
    unsigned int a, b, c, d;
    __asm__ volatile("cpuid"
                     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(1), "c"(0));
    if ((c & (1U << 27)) == 0)
        goto register_gateway;
    __asm__ volatile("xgetbv" : "=a"(a), "=d"(d) : "c"(0));
    __aether_linux_xsave_mask = ((unsigned long)d << 32) | a;
    __asm__ volatile("cpuid"
                     : "=a"(a), "=b"(b), "=c"(c), "=d"(d)
                     : "a"(0x0d), "c"(0));
    __aether_linux_xsave_size = b;
register_gateway:
    return aether_call6(AETHER_SYS_SYSCALL_GATEWAY,
                        (uintptr_t)__aether_linux_gateway, 0, 0, 0, 0, 0);
}
