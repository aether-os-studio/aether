#include <aether/syscall.h>
.option norelax
.section .text, "ax"
.global aether_call6
.type aether_call6, @function
aether_call6:
    /* The number arrives as a 64-bit value, so it spans the a0/a1 pair and
     * only its low half can name a syscall. */
    srli t6, a0, 16
    or t6, t6, a1
    bnez t6, invalid_native_call
    mv t6, a0

    /* Six 64-bit arguments need twelve registers, so the last pairs live in
     * the temporaries the trap frame also saves. */
    mv a0, a2
    mv a1, a3
    mv a2, a4
    mv a3, a5
    mv a4, a6
    mv a5, a7
    lw a6, 0(sp)
    lw t0, 4(sp)
    lw t1, 8(sp)
    lw t2, 12(sp)
    lw t3, 16(sp)
    lw t4, 20(sp)

    li t5, AETHER_NATIVE_SYSCALL_TAG
    or a7, t6, t5
    ecall
    ret
invalid_native_call:
    li a0, -13 /* AETHER_NOT_SUPPORTED */
    srai a1, a0, 31
    ret
.size aether_call6, .-aether_call6

.global aether_cpu_relax
.type aether_cpu_relax, @function
aether_cpu_relax:
    /* The platform baseline is RV32IMAFC. Keep the optional Zihintpause
     * encoding as a hint (FENCE with fm=0, pred=W, succ=0) on that baseline. */
    .word 0x0100000f
    ret
.size aether_cpu_relax, .-aether_cpu_relax
.section .note.GNU-stack, "", @progbits
