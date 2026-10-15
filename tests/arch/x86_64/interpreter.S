.section .text.entry, "ax"
.global _start
.hidden __ehdr_start
.type _start, @function
_start:
    movq %rsp, %rsi
    movq (%rsi), %rcx
    leaq 16(%rsi,%rcx,8), %rsi
.Lenvironment:
    movq (%rsi), %rcx
    addq $8, %rsi
    testq %rcx, %rcx
    jne .Lenvironment
    xorq %rax, %rax
    xorq %rdx, %rdx
.Lauxiliary:
    movq (%rsi), %rcx
    movq 8(%rsi), %r8
    addq $16, %rsi
    testq %rcx, %rcx
    je .Lenter
    cmpq $7, %rcx
    cmoveq %r8, %rax
    cmpq $9, %rcx
    cmoveq %r8, %rdx
    jmp .Lauxiliary
.Lenter:
    leaq __ehdr_start(%rip), %rcx
    cmpq %rcx, %rax
    jne .Lfail
    testq %rdx, %rdx
    je .Lfail
    leaq .Lfinalize(%rip), %rdi
    jmp *%rdx
.Lfinalize:
    ret
.Lfail:
    ud2
.size _start, .-_start
.section .note.GNU-stack, "", @progbits
