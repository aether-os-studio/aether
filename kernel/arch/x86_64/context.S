.section .text, "ax"
.code64

/* Exchange the stacks, keeping only the registers a call does not save. */
.global arch_context_switch
arch_context_switch:
    pushq %rbp
    pushq %rbx
    pushq %r12
    pushq %r13
    pushq %r14
    pushq %r15
    movq %rsp, (%rdi)
    movq (%rsi), %rsp
    popq %r15
    popq %r14
    popq %r13
    popq %r12
    popq %rbx
    popq %rbp
    ret

/* A thread's first entry has no saved call to return through: release the
   thread that switched to it, then enter the frame it was created with. */
.global arch_thread_enter
arch_thread_enter:
    movq %rsp, %rbx
    andq $-16, %rsp
    call scheduler_release_pending
    movq %rbx, %rsp
    jmp x86_frame_return

.section .note.GNU-stack, "", @progbits
