.section .text, "ax"
.global aether_call6
.type aether_call6, @function
aether_call6:
    movq %rdi, %rax
    movq %rsi, %rdi
    movq %rdx, %rsi
    movq %rcx, %rdx
    movq %r8, %r10
    movq %r9, %r8
    movq 8(%rsp), %r9
    syscall
    ret
.size aether_call6, .-aether_call6
.section .note.GNU-stack, "", @progbits
