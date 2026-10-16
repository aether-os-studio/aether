#include <aether/syscall.h>
#include "call-frame.h"

    .text
    .globl __aether_thread_clone_start
    .hidden __aether_thread_clone_start
    .type __aether_thread_clone_start, @function
__aether_thread_clone_start:
    mv s0, a0
    /* The TLS field is the third pointer-sized slot of the call record; see
     * the assertion on `struct aether_clone_call`. */
    REG_L a0, (2 * SZREG)(s0)
#if __riscv_xlen == 32
    REG_L a1, (3 * SZREG)(s0)
#endif
    li a7, AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_THREAD_SET_TLS
    ecall
    bltz a0, .Ltls_failed
    mv a0, s0
    call __aether_thread_clone_child
.Ltls_failed:
    li a0, 127
    li a7, AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_PROGRAM_EXIT
    ecall
    unimp
    .size __aether_thread_clone_start, .-__aether_thread_clone_start

    .globl __aether_process_clone_start
    .hidden __aether_process_clone_start
    .type __aether_process_clone_start, @function
__aether_process_clone_start:
    mv a1, sp
    call __aether_process_clone_child
    unimp
    .size __aether_process_clone_start, .-__aether_process_clone_start

    .globl __aether_arch_clone
    .hidden __aether_arch_clone
    .type __aether_arch_clone, @function
__aether_arch_clone:
    save_call_frame
    mv a2, a0
    lla a0, .Lclone_child
    mv a1, sp
    call __aether_clone_request
    j .Lclone_restore
.Lclone_child:
    REG_L a1, CALL_FRAME_ARGUMENT(sp)
    call __aether_clone_child
    li a0, 0
.Lclone_restore:
    restore_call_frame
    .size __aether_arch_clone, .-__aether_arch_clone
    .section .note.GNU-stack,"",@progbits
