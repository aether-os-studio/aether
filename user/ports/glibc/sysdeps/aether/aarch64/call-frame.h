/* Save the AAPCS64 preserved state around a call that returns in two
   processes: x19-x30, d8-d15, FPCR, and the caller's argument. */
/* clang-format off */
#define CALL_FRAME_ARGUMENT 96
#define CALL_FRAME_FLOATS 112
#define CALL_FRAME_CONTROL 176
#define CALL_FRAME_SIZE 192

.macro save_call_frame
    sub sp, sp, #CALL_FRAME_SIZE
    stp x19, x20, [sp, #0]
    stp x21, x22, [sp, #16]
    stp x23, x24, [sp, #32]
    stp x25, x26, [sp, #48]
    stp x27, x28, [sp, #64]
    stp x29, x30, [sp, #80]
    str x0, [sp, #CALL_FRAME_ARGUMENT]
    stp d8, d9, [sp, #CALL_FRAME_FLOATS]
    stp d10, d11, [sp, #CALL_FRAME_FLOATS + 16]
    stp d12, d13, [sp, #CALL_FRAME_FLOATS + 32]
    stp d14, d15, [sp, #CALL_FRAME_FLOATS + 48]
    mrs x9, fpcr
    str x9, [sp, #CALL_FRAME_CONTROL]
.endm

.macro restore_call_frame
    ldp x19, x20, [sp, #0]
    ldp x21, x22, [sp, #16]
    ldp x23, x24, [sp, #32]
    ldp x25, x26, [sp, #48]
    ldp x27, x28, [sp, #64]
    ldp x29, x30, [sp, #80]
    ldp d8, d9, [sp, #CALL_FRAME_FLOATS]
    ldp d10, d11, [sp, #CALL_FRAME_FLOATS + 16]
    ldp d12, d13, [sp, #CALL_FRAME_FLOATS + 32]
    ldp d14, d15, [sp, #CALL_FRAME_FLOATS + 48]
    ldr x9, [sp, #CALL_FRAME_CONTROL]
    msr fpcr, x9
    add sp, sp, #CALL_FRAME_SIZE
    ret
.endm
    /* clang-format on */
