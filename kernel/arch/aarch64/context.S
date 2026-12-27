#define REGISTERS_VECTORS 320
#define REGISTERS_FLOATING_CONTROL 2496

.section .text, "ax"

/* Exchange the stacks, keeping only the registers a call does not save. */
.global arch_context_switch
arch_context_switch:
    sub sp, sp, #96
    stp x19, x20, [sp]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    mov x2, sp
    str x2, [x0]
    ldr x2, [x1]
    mov sp, x2
    ldp x19, x20, [sp]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    add sp, sp, #96
    ret

/* A thread's first entry: release the thread that switched to it, then enter
   the frame it was created with. */
.global arch_thread_enter
arch_thread_enter:
    bl scheduler_release_pending
    b arch_frame_return

.global arch_fp_save
arch_fp_save:
    add x1, x0, #REGISTERS_VECTORS
    stp q0, q1, [x1]
    stp q2, q3, [x1, #32]
    stp q4, q5, [x1, #64]
    stp q6, q7, [x1, #96]
    stp q8, q9, [x1, #128]
    stp q10, q11, [x1, #160]
    stp q12, q13, [x1, #192]
    stp q14, q15, [x1, #224]
    stp q16, q17, [x1, #256]
    stp q18, q19, [x1, #288]
    stp q20, q21, [x1, #320]
    stp q22, q23, [x1, #352]
    stp q24, q25, [x1, #384]
    stp q26, q27, [x1, #416]
    stp q28, q29, [x1, #448]
    stp q30, q31, [x1, #480]
    add x1, x0, #REGISTERS_FLOATING_CONTROL
    mrs x2, fpcr
    mrs x3, fpsr
    stp w2, w3, [x1]
    ret

.global arch_fp_restore
arch_fp_restore:
    add x1, x0, #REGISTERS_VECTORS
    ldp q0, q1, [x1]
    ldp q2, q3, [x1, #32]
    ldp q4, q5, [x1, #64]
    ldp q6, q7, [x1, #96]
    ldp q8, q9, [x1, #128]
    ldp q10, q11, [x1, #160]
    ldp q12, q13, [x1, #192]
    ldp q14, q15, [x1, #224]
    ldp q16, q17, [x1, #256]
    ldp q18, q19, [x1, #288]
    ldp q20, q21, [x1, #320]
    ldp q22, q23, [x1, #352]
    ldp q24, q25, [x1, #384]
    ldp q26, q27, [x1, #416]
    ldp q28, q29, [x1, #448]
    ldp q30, q31, [x1, #480]
    add x1, x0, #REGISTERS_FLOATING_CONTROL
    ldp w2, w3, [x1]
    msr fpcr, x2
    msr fpsr, x3
    ret
