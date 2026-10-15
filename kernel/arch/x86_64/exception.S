.section .text, "ax"
.code64
.altmacro

.macro exception_no_error vector
.global x86_vector_\vector
x86_vector_\vector:
    pushq $0
    pushq $\vector
    jmp x86_exception_save
.endm

.macro exception_error vector
.global x86_vector_\vector
x86_vector_\vector:
    pushq $\vector
    jmp x86_exception_save
.endm

exception_no_error 0
exception_no_error 1
exception_no_error 2
exception_no_error 3
exception_no_error 4
exception_no_error 5
exception_no_error 6
exception_no_error 7
exception_error 8
exception_no_error 9
exception_error 10
exception_error 11
exception_error 12
exception_error 13
exception_error 14
exception_no_error 15
exception_no_error 16
exception_error 17
exception_no_error 18
exception_no_error 19
exception_no_error 20
exception_error 21
exception_no_error 22
exception_no_error 23
exception_no_error 24
exception_no_error 25
exception_no_error 26
exception_no_error 27
exception_no_error 28
exception_error 29
exception_error 30
exception_no_error 31

.set vector, 32
.rept 224
exception_no_error %vector
.set vector, vector + 1
.endr

.global x86_syscall_entry
x86_syscall_entry:
    swapgs
    lfence
    movq %rsp, %gs:64
    movq %gs:0, %rsp
    pushq $0x1b
    pushq %gs:64
    pushq %r11
    pushq $0x23
    pushq %rcx
    pushq $0
    pushq $0x80

x86_exception_save:
    pushq %rax
    pushq %rbx
    pushq %rcx
    pushq %rdx
    pushq %rsi
    pushq %rdi
    pushq %rbp
    pushq %r8
    pushq %r9
    pushq %r10
    pushq %r11
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    /* SYSCALL has already exchanged GS before using the per-CPU stack. */
    cmpq $0x80, 120(%rsp)
    je .Lgs_user
    testb $3, 144(%rsp)
    jnz .Lgs_exchange
    /* An IST exception can interrupt the small entry/return window after
     * CPL changed but before GS did. Inspect the actual base in that case. */
    cmpq $2, 120(%rsp)
    je .Lgs_paranoid
    cmpq $8, 120(%rsp)
    je .Lgs_paranoid
    cmpq $18, 120(%rsp)
    je .Lgs_paranoid
.Lgs_kernel:
    pushq $0
    jmp .Lgs_ready
.Lgs_paranoid:
    movl $0xc0000101, %ecx
    rdmsr
    shlq $32, %rdx
    orq %rdx, %rax
    /* The IST top holds the CPU pointer: five hardware words, vector/error
     * and fifteen saved registers below it. Do not trust the sign of a GS
     * base that userspace can set with WRGSBASE. */
    cmpq 176(%rsp), %rax
    je .Lgs_kernel
.Lgs_exchange:
    swapgs
    lfence
.Lgs_user:
    pushq $1
.Lgs_ready:
    movq %rsp, %rdi
    cmpq $0x80, 128(%rsp)
    jne 1f
    sti
1:
    subq $8, %rsp
    call arch_exception
    addq $8, %rsp

.global x86_frame_return
x86_frame_return:
    cli
    addq $8, %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %r11
    popq %r10
    popq %r9
    popq %r8
    popq %rbp
    popq %rdi
    popq %rsi
    popq %rdx
    popq %rcx
    popq %rbx
    popq %rax
    pushq %rcx
    pushq %r11
    cmpq $0x80, 16(%rsp)
    jne 2f
    cmpq $0x23, 40(%rsp)
    jne 2f
    movq 32(%rsp), %rcx
    /* SYSRET requires a canonical PC below the 47-bit user limit. */
    movq %rcx, %r11
    shrq $47, %r11
    jnz 2f
    movq 48(%rsp), %r11
    testq $0x100, %r11
    jnz 2f
    swapgs
    lfence
    movq 56(%rsp), %rsp
    sysretq
2:
    popq %r11
    popq %rcx
    addq $16, %rsp
    cmpq $0, -144(%rsp)
    je 3f
    swapgs
    lfence
3:
    iretq

.global x86_enter_frame
x86_enter_frame:
    cli
    movq %rdi, %rsp
    jmp x86_frame_return

.global x86_idle_resume
x86_idle_resume:
    movq %gs:0, %rsp
    sti
    call cpu_idle
1:
    hlt
    jmp 1b

.section .rodata, "a"
.global x86_vector_table
x86_vector_table:
.macro vector_pointer number
    .quad x86_vector_\number
.endm
.set vector, 0
.rept 256
    vector_pointer %vector
.set vector, vector + 1
.endr

.section .note.GNU-stack, "", @progbits
