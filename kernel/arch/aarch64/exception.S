#define FRAME_SIZE 304
#define FRAME_SP 248
#define FRAME_PC 256
#define FRAME_SYNDROME 272
#define FRAME_TLS 288

/* The kinds `arch_exception` is told, one per vector that is not a fault. */
#define KIND_KERNEL_SYNC 0
#define KIND_KERNEL_IRQ 1
#define KIND_USER_SYNC 2
#define KIND_USER_IRQ 3
#define KIND_UNEXPECTED 4

.macro vector kind
.balign 0x80
    sub sp, sp, #FRAME_SIZE
    stp x0, x1, [sp]
    mov x1, #\kind
    b exception_common
.endm

.section .text, "ax"
.balign 2048
.global exception_vectors
exception_vectors:
    vector KIND_UNEXPECTED
    vector KIND_UNEXPECTED
    vector KIND_UNEXPECTED
    vector KIND_UNEXPECTED
    vector KIND_KERNEL_SYNC
    vector KIND_KERNEL_IRQ
    vector KIND_UNEXPECTED
    vector KIND_UNEXPECTED
    vector KIND_USER_SYNC
    vector KIND_USER_IRQ
    vector KIND_UNEXPECTED
    vector KIND_UNEXPECTED
    vector KIND_UNEXPECTED
    vector KIND_UNEXPECTED
    vector KIND_UNEXPECTED
    vector KIND_UNEXPECTED

exception_common:
    stp x2, x3, [sp, #16]
    stp x4, x5, [sp, #32]
    stp x6, x7, [sp, #48]
    stp x8, x9, [sp, #64]
    stp x10, x11, [sp, #80]
    stp x12, x13, [sp, #96]
    stp x14, x15, [sp, #112]
    stp x16, x17, [sp, #128]
    stp x18, x19, [sp, #144]
    stp x20, x21, [sp, #160]
    stp x22, x23, [sp, #176]
    stp x24, x25, [sp, #192]
    stp x26, x27, [sp, #208]
    stp x28, x29, [sp, #224]
    str x30, [sp, #240]
    mrs x2, elr_el1
    mrs x3, spsr_el1
    stp x2, x3, [sp, #FRAME_PC]
    mrs x4, esr_el1
    mrs x5, far_el1
    stp x4, x5, [sp, #FRAME_SYNDROME]
    tst x3, #0xf
    b.ne 1f
    mrs x6, sp_el0
    mrs x7, tpidr_el0
    b 2f
1:
    add x6, sp, #FRAME_SIZE
    mov x7, #0
2:
    str x6, [sp, #FRAME_SP]
    str x7, [sp, #FRAME_TLS]
    mov x29, #0
    mov x0, sp
    bl arch_exception
.global arch_frame_return
arch_frame_return:
    ldp x2, x3, [sp, #FRAME_PC]
    msr elr_el1, x2
    msr spsr_el1, x3
    tst x3, #0xf
    b.ne 3f
    ldr x6, [sp, #FRAME_SP]
    msr sp_el0, x6
    ldr x7, [sp, #FRAME_TLS]
    msr tpidr_el0, x7
3:
    ldp x0, x1, [sp]
    ldp x2, x3, [sp, #16]
    ldp x4, x5, [sp, #32]
    ldp x6, x7, [sp, #48]
    ldp x8, x9, [sp, #64]
    ldp x10, x11, [sp, #80]
    ldp x12, x13, [sp, #96]
    ldp x14, x15, [sp, #112]
    ldp x16, x17, [sp, #128]
    ldp x18, x19, [sp, #144]
    ldp x20, x21, [sp, #160]
    ldp x22, x23, [sp, #176]
    ldp x24, x25, [sp, #192]
    ldp x26, x27, [sp, #208]
    ldp x28, x29, [sp, #224]
    ldr x30, [sp, #240]
    add sp, sp, #FRAME_SIZE
    eret
