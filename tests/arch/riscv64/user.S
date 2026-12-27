#include <aether/syscall.h>
.option norelax
.section .text, "ax"
.global test_vectors
test_vectors:
    li t4, 0
    li t5, 0
    j vectors_begin
.global test_interrupt_vectors
test_interrupt_vectors:
    mv t4, a0
    mv t5, a1
    li a0, 1
vectors_begin:
    addi sp, sp, -288
    sd tp, 256(sp)
    frcsr t0
    sd t0, 264(sp)
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    fsd f\n, (\n * 8)(sp)
    li t0, (\n + 1)
    fmv.d.x f\n, t0
    .endr
    mv t3, a0
    li tp, 0x1234
    li t0, 0x21
    fscsr t0
    beqz t5, 1f
    li t0, 1
    fence rw, w
    sw t0, 0(t5)
1:
    bnez t4, 2f
    li a7, (AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_YIELD)
    ecall
    j 3f
2:
    lw t0, 0(t4)
    fence r, rw
    beqz t0, 2b
3:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    fmv.x.d t0, f\n
    li t1, (\n + 1)
    bne t0, t1, 4f
    .endr
    li t0, 0x1234
    bne tp, t0, 4f
    frcsr t0
    li t1, 0x21
    bne t0, t1, 4f
    addi t3, t3, -1
    bnez t3, 1b
    li a0, 0
    j 5f
4:
    li a0, 1
5:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    fld f\n, (\n * 8)(sp)
    .endr
    ld tp, 256(sp)
    ld t0, 264(sp)
    fscsr t0
    addi sp, sp, 288
    ret
.global test_interrupt_clobber
test_interrupt_clobber:
    li tp, 0xbabe
    fscsr zero
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    fmv.d.x f\n, zero
    .endr
    ret
.global test_tls
test_tls:
    mv a0, tp
    ret
.global test_fault_readonly
test_fault_readonly:
    li a0, 0x10000
    sd zero, 0(a0)
    ret
.global test_fault_kernel
test_fault_kernel:
    li a0, 0xffffffc000000000
    ld a0, 0(a0)
    ret
.global test_payload_start, test_payload_end
test_payload_start:
    li a0, 91
    li a7, (AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_THREAD_EXIT)
    ecall
    j .
test_payload_end:
