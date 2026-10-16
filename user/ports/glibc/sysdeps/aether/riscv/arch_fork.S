#include "call-frame.h"

    .text
    .globl __aether_arch_fork
    .hidden __aether_arch_fork
    .type __aether_arch_fork, @function
__aether_arch_fork:
    save_call_frame
    lla a0, .Lfork_child
    mv a1, sp
    call __aether_fork_request
    j .Lfork_restore
.Lfork_child:
    call __aether_fork_child
    REG_L t0, CALL_FRAME_ARGUMENT(sp)
    sw a0, 0(t0)
    li a0, 0
.Lfork_restore:
    restore_call_frame
    .size __aether_arch_fork, .-__aether_arch_fork
    .section .note.GNU-stack,"",@progbits
