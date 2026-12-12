#include <aether/syscall.h>

.section .text, "ax"
.global aether_call6
.type aether_call6, @function
aether_call6:
    movq %rdi, %rax
    orq $AETHER_NATIVE_SYSCALL_TAG, %rax
    movq %rsi, %rdi
    movq %rdx, %rsi
    movq %rcx, %rdx
    movq %r8, %r10
    movq %r9, %r8
    movq 8(%rsp), %r9
    syscall
    ret
.size aether_call6, .-aether_call6
.global aether_cpu_relax
.type aether_cpu_relax, @function
aether_cpu_relax:
    pause
    ret
.size aether_cpu_relax, .-aether_cpu_relax
.section .note.GNU-stack, "", @progbits
