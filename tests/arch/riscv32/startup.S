    .section .text.entry,"ax"
    .globl _start
    .type _start, @function

_start:
    mv a1, a0
    mv a0, sp
    li s0, 0
    call aether_test_startup
    call aether_thread_exit
1:  j 1b

    .size _start, .-_start
    .section .note.GNU-stack,"",@progbits
