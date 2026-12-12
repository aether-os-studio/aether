#include <aether/syscall.h>
#include "aether-linux-syscall.h"

extern void __aether_linux_gateway(void) attribute_hidden;

int __aether_linux_gateway_init(void) {
    return aether_call6(AETHER_SYS_SYSCALL_GATEWAY,
                        (uintptr_t)__aether_linux_gateway, 0, 0, 0, 0, 0);
}
