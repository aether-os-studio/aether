/* Linux instruction entry, not a C calling frame. Keep the 128-byte red zone
 * and all registers except RAX/RCX/R11, which SYSCALL itself clobbers. */
    .text
    .globl __aether_linux_gateway
    .hidden __aether_linux_gateway
    .type __aether_linux_gateway, @function
__aether_linux_gateway:
    leaq -128(%rsp), %rsp
    pushq %rcx
    pushq %r11
    pushq %rdi
    pushq %rsi
    pushq %rdx
    pushq %r10
    pushq %r8
    pushq %r9
    pushq %rbx
    pushq %rbp
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    pushq %rax
    movq %rsp, %r15
    xorl %r14d, %r14d
    movq __aether_linux_xsave_mask(%rip), %r13
    testq %r13, %r13
    jz .Lfxsave
    movq __aether_linux_xsave_size(%rip), %rbx
    subq %rbx, %rsp
    andq $-64, %rsp
    movq %rsp, %r12
    /* XSAVE doesn't write reserved header bytes; XRSTOR requires them zero. */
    movq $0, 512(%r12)
    movq $0, 520(%r12)
    movq $0, 528(%r12)
    movq $0, 536(%r12)
    movq $0, 544(%r12)
    movq $0, 552(%r12)
    movq $0, 560(%r12)
    movq $0, 568(%r12)
    movq %r13, %rax
    movq %r13, %rdx
    shrq $32, %rdx
    xsave64 (%r12)
    movl $1, %r14d
    jmp .Ldispatch
.Lfxsave:
    subq $512, %rsp
    andq $-64, %rsp
    movq %rsp, %r12
    fxsave64 (%r12)
.Ldispatch:
    /* C ABI argument 7 occupies the first stack slot before CALL. */
    subq $16, %rsp
    movq 56(%r15), %rax
    movq %rax, (%rsp)
    movq 0(%r15), %rdi
    movq 96(%r15), %rsi
    movq 88(%r15), %rdx
    movq 80(%r15), %rcx
    movq 72(%r15), %r8
    movq 64(%r15), %r9
    call __aether_linux_raw
    movq %rax, 0(%r15)
    testl %r14d, %r14d
    jz .Lfxrestore
    movq %r13, %rax
    movq %r13, %rdx
    shrq $32, %rdx
    xrstor64 (%r12)
    jmp .Lrestore
.Lfxrestore:
    fxrstor64 (%r12)
.Lrestore:
    movq %r15, %rsp
    popq %rax
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbp
    popq %rbx
    popq %r9
    popq %r8
    popq %r10
    popq %rdx
    popq %rsi
    popq %rdi
    popq %r11
    popq %rcx
    pushq %r11
    popfq
    leaq 128(%rsp), %rsp
    jmp *%rcx
    .size __aether_linux_gateway, .-__aether_linux_gateway
    .section .note.GNU-stack,"",@progbits
