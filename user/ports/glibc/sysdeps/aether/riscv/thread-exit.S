#include <aether/syscall.h>

    .text
    .globl __aether_thread_exit
    .hidden __aether_thread_exit
    .type __aether_thread_exit, @function
__aether_thread_exit:
    mv s0, a0
    mv s1, a1
    mv s2, a2
    li a0, 0
    li a1, 0
    li a2, 0
    li a3, 0
    li a4, 0
    li a5, 0
    li a7, AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_INTERRUPT_CONFIGURE
    ecall
    beqz s1, .Lclose
    /* Joiners may reclaim stack and TLS after this release store. */
    fence rw, w
    sw zero, 0(s1)
    mv a0, s1
    li a1, 1
    li a7, AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_FUTEX_WAKE
    ecall
.Lclose:
    beqz s2, .Lexit
    mv a0, s2
    li a7, AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_DESTROY_HANDLE
    ecall
.Lexit:
    mv a0, s0
    li a7, AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_THREAD_EXIT
    ecall
    unimp
    .size __aether_thread_exit, .-__aether_thread_exit
    .section .note.GNU-stack,"",@progbits
