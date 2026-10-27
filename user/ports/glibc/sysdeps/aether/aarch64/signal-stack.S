    .text
    .globl __aether_signal_call_stack
    .hidden __aether_signal_call_stack
    .type __aether_signal_call_stack, %function
__aether_signal_call_stack:
    .cfi_startproc
    stp x29, x30, [sp, #-16]!
    .cfi_def_cfa_offset 16
    .cfi_offset x29, -16
    .cfi_offset x30, -8
    mov x29, sp
    .cfi_def_cfa x29, 16
    and x9, x0, #~15
    mov sp, x9
    mov x0, x2
    blr x1
    mov sp, x29
    .cfi_def_cfa sp, 16
    ldp x29, x30, [sp], #16
    .cfi_restore x29
    .cfi_restore x30
    .cfi_def_cfa_offset 0
    ret
    .cfi_endproc
    .size __aether_signal_call_stack, .-__aether_signal_call_stack
    .section .note.GNU-stack,"",%progbits
