#include <aether/syscall.h>
#include "call-frame.h"

.macro native_call number
    movz x8, #(\number)
    movk x8, #(AETHER_NATIVE_SYSCALL_TAG >> 16), lsl #16
    svc #0
.endm

    .text
    .globl __aether_thread_clone_start
    .hidden __aether_thread_clone_start
    .type __aether_thread_clone_start, %function
__aether_thread_clone_start:
    mov x29, #0
    mov x30, #0
    /* The TLS field is the third pointer-sized slot of the call record. */
    ldr x9, [x0, #16]
    msr tpidr_el0, x9
    bl __aether_thread_clone_child
    mov x0, #127
    native_call AETHER_SYS_PROGRAM_EXIT
    udf #0
    .size __aether_thread_clone_start, .-__aether_thread_clone_start

    .globl __aether_process_clone_start
    .hidden __aether_process_clone_start
    .type __aether_process_clone_start, %function
__aether_process_clone_start:
    mov x29, #0
    mov x30, #0
    mov x1, sp
    bl __aether_process_clone_child
    udf #0
    .size __aether_process_clone_start, .-__aether_process_clone_start

    .globl __aether_arch_clone
    .hidden __aether_arch_clone
    .type __aether_arch_clone, %function
__aether_arch_clone:
    save_call_frame
    mov x2, x0
    adr x0, .Lclone_child
    mov x1, sp
    bl __aether_clone_request
    b .Lclone_restore
.Lclone_child:
    ldr x1, [sp, #CALL_FRAME_ARGUMENT]
    bl __aether_clone_child
    mov x0, #0
.Lclone_restore:
    restore_call_frame
    .size __aether_arch_clone, .-__aether_arch_clone
    .section .note.GNU-stack,"",%progbits
