#include <sys/asm.h>

    .text
    .globl __aether_signal_call_stack
    .hidden __aether_signal_call_stack
    .type __aether_signal_call_stack, @function
__aether_signal_call_stack:
    .cfi_startproc
    addi sp, sp, -16
    .cfi_def_cfa_offset 16
    REG_S ra, 16 - SZREG(sp)
    REG_S s0, 0(sp)
    .cfi_offset ra, -(SZREG)
    .cfi_offset s0, -16
    mv s0, sp
    .cfi_def_cfa s0, 16
    andi sp, a0, -16
    mv a0, a2
    jalr a1
    mv sp, s0
    .cfi_def_cfa sp, 16
    REG_L s0, 0(sp)
    REG_L ra, 16 - SZREG(sp)
    .cfi_restore s0
    .cfi_restore ra
    addi sp, sp, 16
    .cfi_def_cfa_offset 0
    ret
    .cfi_endproc
    .size __aether_signal_call_stack, .-__aether_signal_call_stack
    .section .note.GNU-stack,"",@progbits
