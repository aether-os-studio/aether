#include <aether/syscall.h>

    .text
    .globl __aether_thread_exit
    .hidden __aether_thread_exit
    .type __aether_thread_exit, @function
__aether_thread_exit:
    mv s0, a0
    mv s1, a1
    mv s2, a2
#if __riscv_xlen == 32
    /* The handle is the low half of the a2/a3 pair. */
    mv s3, a3
#endif

    /* The arguments start zeroed, because the native ABI carries six 64-bit
     * values and only RW64 keeps them all in the a-registers. */
    li a0, 0
    li a1, 0
    li a2, 0
    li a3, 0
    li a4, 0
    li a5, 0
#if __riscv_xlen == 32
    li a6, 0
    li t0, 0
    li t1, 0
    li t2, 0
    li t3, 0
    li t4, 0
#endif

    li a7, AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_INTERRUPT_CONFIGURE
    ecall

    beqz s1, .Lclose
    /* Joiners may reclaim stack and TLS after this release store. */
    fence rw, w
    sw zero, 0(s1)
    mv a0, s1
#if __riscv_xlen == 32
    li a2, 1
#else
    li a1, 1
#endif
    li a7, AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_FUTEX_WAKE
    ecall

.Lclose:
    beqz s2, .Lexit
    mv a0, s2
#if __riscv_xlen == 32
    mv a1, s3
#endif
    li a7, AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_DESTROY_HANDLE
    ecall

.Lexit:
    mv a0, s0
#if __riscv_xlen == 32
    srai a1, a0, 31
#endif
    li a7, AETHER_NATIVE_SYSCALL_TAG | AETHER_SYS_THREAD_EXIT
    ecall
    unimp
    .size __aether_thread_exit, .-__aether_thread_exit
    .section .note.GNU-stack,"",@progbits
