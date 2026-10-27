#include <aether/syscall.h>

.macro native_call number
    movz x8, #(\number)
    movk x8, #(AETHER_NATIVE_SYSCALL_TAG >> 16), lsl #16
    svc #0
.endm

    .text
    .globl __aether_thread_exit
    .hidden __aether_thread_exit
    .type __aether_thread_exit, %function
__aether_thread_exit:
    mov x19, x0
    mov x20, x1
    mov x21, x2

    mov x0, #0
    mov x1, #0
    mov x2, #0
    mov x3, #0
    mov x4, #0
    mov x5, #0
    native_call AETHER_SYS_INTERRUPT_CONFIGURE

    cbz x20, .Lclose
    /* Joiners may reclaim stack and TLS after this release store. */
    stlr wzr, [x20]
    mov x0, x20
    mov x1, #1
    native_call AETHER_SYS_FUTEX_WAKE

.Lclose:
    cbz x21, .Lexit
    mov x0, x21
    native_call AETHER_SYS_DESTROY_HANDLE

.Lexit:
    sxtw x0, w19
    native_call AETHER_SYS_THREAD_EXIT
    udf #0
    .size __aether_thread_exit, .-__aether_thread_exit
    .section .note.GNU-stack,"",%progbits
