.section .text.entry, "ax"
.global _start
.type _start, @function
_start:
    movq %rdi, %rsi
    movq %rsp, %rdi
    xorq %rbp, %rbp
    call aether_test_startup
    movslq %eax, %rdi
    call aether_thread_exit
1:
    jmp 1b
.size _start, .-_start
.section .note.GNU-stack, "", @progbits
