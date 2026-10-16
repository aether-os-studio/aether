    .section .text.entry,"ax"
    .globl _start
    .hidden __ehdr_start
    .type _start, @function

_start:
    /* argc, then argv with its terminator, then the environment. */
    lw t0, 0(sp)
    slli t0, t0, 2
    add t0, sp, t0
    addi t0, t0, 8

.Lenvironment:
    lw t1, 0(t0)
    addi t0, t0, 4
    bnez t1, .Lenvironment

    /* The auxiliary vector is 32-bit type and value words. */
    li t2, 0
    li t3, 0

.Lauxiliary:
    lw t1, 0(t0)
    lw t4, 4(t0)
    addi t0, t0, 8
    beqz t1, .Lenter
    li t5, 7
    bne t1, t5, 1f
    mv t2, t4
1:

    li t5, 9
    bne t1, t5, .Lauxiliary
    mv t3, t4
    j .Lauxiliary

.Lenter:
    lla t0, __ehdr_start
    bne t2, t0, .Lfail
    beqz t3, .Lfail
    lla a0, .Lfinalize
    jr t3

.Lfinalize:
    ret

.Lfail:
    unimp
    .size _start, .-_start
    .section .note.GNU-stack,"",@progbits
