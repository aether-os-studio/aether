#include "call-frame.h"

    .text
    .globl __aether_arch_fork
    .hidden __aether_arch_fork
    .type __aether_arch_fork, %function
__aether_arch_fork:
    save_call_frame
    adr x0, .Lfork_child
    mov x1, sp
    bl __aether_fork_request
    b .Lfork_restore
.Lfork_child:
    bl __aether_fork_child
    ldr x9, [sp, #CALL_FRAME_ARGUMENT]
    str w0, [x9]
    mov x0, #0
.Lfork_restore:
    restore_call_frame
    .size __aether_arch_fork, .-__aether_arch_fork
    .section .note.GNU-stack,"",%progbits
