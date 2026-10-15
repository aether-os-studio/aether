#include <aether/syscall.h>
.option norelax
.section .text, "ax"
.global aether_call6
.type aether_call6, @function
aether_call6:
    srli a7, a0, 16
    bnez a7, invalid_native_call
    li a7, AETHER_NATIVE_SYSCALL_TAG
    or a7, a7, a0
    mv a0, a1
    mv a1, a2
    mv a2, a3
    mv a3, a4
    mv a4, a5
    mv a5, a6
    ecall
    ret
invalid_native_call:
    li a0, -13 /* AETHER_NOT_SUPPORTED */
    ret
.size aether_call6, .-aether_call6
.global aether_cpu_relax
.type aether_cpu_relax, @function
aether_cpu_relax:
    /* The baseline runtime requires RV64GC. Keep the optional Zihintpause
     * encoding as a hint (FENCE with fm=0, pred=W, succ=0) on that baseline. */
    .word 0x0100000f
    ret
.size aether_cpu_relax, .-aether_cpu_relax
.section .note.GNU-stack, "", @progbits
