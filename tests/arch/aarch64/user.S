#include <aether/syscall.h>

.macro native_call register, number
    movz \register, #(\number)
    movk \register, #(AETHER_NATIVE_SYSCALL_TAG >> 16), lsl #16
.endm

/* FZ and round-towards-plus-infinity: bits a switch must carry. */
#define TEST_FPCR 0x01400000

.section .text, "ax"
.global test_vectors
test_vectors:
    mov x13, #0
    mov x14, #0
    b vectors_begin
.global test_interrupt_vectors
test_interrupt_vectors:
    mov x13, x0
    mov x14, x1
    mov x0, #1
vectors_begin:
    stp d8, d9, [sp, #-80]!
    stp d10, d11, [sp, #16]
    stp d12, d13, [sp, #32]
    stp d14, d15, [sp, #48]
    mrs x9, tpidr_el0
    mrs x10, fpcr
    stp x9, x10, [sp, #64]
    mov x12, x0
1:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    mov x9, #(\n + 1)
    dup v\n\().2d, x9
    .endr
    mov x9, #0x1234
    msr tpidr_el0, x9
    movz x9, #(TEST_FPCR >> 16), lsl #16
    msr fpcr, x9
    cbz x14, 2f
    mov w9, #1
    stlr w9, [x14]
2:
    cbnz x13, 3f
    native_call x8, AETHER_SYS_YIELD
    svc #0
    b 4f
3:
    ldar w9, [x13]
    cbz w9, 3b
4:
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    umov x9, v\n\().d[0]
    cmp x9, #(\n + 1)
    b.ne 5f
    umov x9, v\n\().d[1]
    cmp x9, #(\n + 1)
    b.ne 5f
    .endr
    mrs x9, tpidr_el0
    mov x10, #0x1234
    cmp x9, x10
    b.ne 5f
    mrs x9, fpcr
    movz x10, #(TEST_FPCR >> 16), lsl #16
    cmp x9, x10
    b.ne 5f
    subs x12, x12, #1
    b.ne 1b
    mov x0, #0
    b 6f
5:
    mov x0, #1
6:
    ldp x9, x10, [sp, #64]
    msr tpidr_el0, x9
    msr fpcr, x10
    ldp d14, d15, [sp, #48]
    ldp d12, d13, [sp, #32]
    ldp d10, d11, [sp, #16]
    ldp d8, d9, [sp], #80
    ret
.global test_interrupt_clobber
test_interrupt_clobber:
    mov x9, #0xbabe
    msr tpidr_el0, x9
    msr fpcr, xzr
    .irp n,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    movi v\n\().2d, #0
    .endr
    ret
.global test_tls
test_tls:
    mrs x0, tpidr_el0
    ret
.global test_fault_readonly
test_fault_readonly:
    mov x0, #0x10000
    str xzr, [x0]
    ret
.global test_fault_kernel
test_fault_kernel:
    movz x0, #0xffff, lsl #48
    ldr x0, [x0]
    ret
.global test_payload_start, test_payload_end
test_payload_start:
    mov x0, #91
    native_call x8, AETHER_SYS_THREAD_EXIT
    svc #0
    b .
test_payload_end:
