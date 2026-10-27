#include <aether/syscall.h>
.section .text, "ax"
.global aether_call6
.type aether_call6, %function
aether_call6:
    lsr x8, x0, #16
    cbnz x8, invalid_native_call
    orr x8, x0, #AETHER_NATIVE_SYSCALL_TAG
    mov x0, x1
    mov x1, x2
    mov x2, x3
    mov x3, x4
    mov x4, x5
    mov x5, x6
    svc #0
    ret
invalid_native_call:
    mov x0, #-13 /* AETHER_NOT_SUPPORTED */
    ret
.size aether_call6, .-aether_call6
.global aether_cpu_relax
.type aether_cpu_relax, %function
aether_cpu_relax:
    yield
    ret
.size aether_cpu_relax, .-aether_cpu_relax
.section .note.GNU-stack, "", %progbits
