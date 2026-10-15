#include <aether/syscall.h>

.macro set_vectors
    pcmpeqb %xmm0, %xmm0
    pcmpeqb %xmm1, %xmm1
    pcmpeqb %xmm2, %xmm2
    pcmpeqb %xmm3, %xmm3
    pcmpeqb %xmm4, %xmm4
    pcmpeqb %xmm5, %xmm5
    pcmpeqb %xmm6, %xmm6
    pcmpeqb %xmm7, %xmm7
    pcmpeqb %xmm8, %xmm8
    pcmpeqb %xmm9, %xmm9
    pcmpeqb %xmm10, %xmm10
    pcmpeqb %xmm11, %xmm11
    pcmpeqb %xmm12, %xmm12
    pcmpeqb %xmm13, %xmm13
    pcmpeqb %xmm14, %xmm14
    pcmpeqb %xmm15, %xmm15
.endm

.macro check_vector register
    pmovmskb \register, %eax
    cmpl $0xffff, %eax
    jne vectors_failed
.endm

/* Whether the vector file has halves worth checking. */
vector_wide_supported:
    pushq %rbx
    movl $1, %eax
    cpuid
    movl %ecx, %eax
    andl $((1 << 27) | (1 << 28)), %eax
    cmpl $((1 << 27) | (1 << 28)), %eax
    jne 1f
    xorl %ecx, %ecx
    xgetbv
    andl $4, %eax
    cmpl $4, %eax
1:
    popq %rbx
    ret

/* The same two steps for the half of the file that only exists with AVX. */
.macro set_wide_vectors
    vpcmpeqb %ymm0, %ymm0, %ymm0
    vpcmpeqb %ymm1, %ymm1, %ymm1
    vpcmpeqb %ymm2, %ymm2, %ymm2
    vpcmpeqb %ymm3, %ymm3, %ymm3
    vpcmpeqb %ymm4, %ymm4, %ymm4
    vpcmpeqb %ymm5, %ymm5, %ymm5
    vpcmpeqb %ymm6, %ymm6, %ymm6
    vpcmpeqb %ymm7, %ymm7, %ymm7
    vpcmpeqb %ymm8, %ymm8, %ymm8
    vpcmpeqb %ymm9, %ymm9, %ymm9
    vpcmpeqb %ymm10, %ymm10, %ymm10
    vpcmpeqb %ymm11, %ymm11, %ymm11
    vpcmpeqb %ymm12, %ymm12, %ymm12
    vpcmpeqb %ymm13, %ymm13, %ymm13
    vpcmpeqb %ymm14, %ymm14, %ymm14
    vpcmpeqb %ymm15, %ymm15, %ymm15
.endm

.macro check_wide_vector register
    vpmovmskb \register, %eax
    cmpl $-1, %eax
    jne vectors_failed
.endm

.section .text, "ax"
.global test_vectors
test_vectors:
    xorl %esi, %esi
    jmp vectors_begin

.global test_interrupt_vectors
test_interrupt_vectors:
    movq %rdi, %rdx
    movq %rsi, %rcx
    movl $1, %edi
    movl $1, %esi

vectors_begin:
    pushq %rbp
    movq %rsp, %rbp
    subq $560, %rsp
    fxsave64 (%rsp)
    movl %edi, 512(%rsp)
    movq %rdx, 520(%rsp)
    movq %rcx, 528(%rsp)
    movl $0x3f80, 536(%rsp)
    ldmxcsr 536(%rsp)
    call vector_wide_supported
    sete 544(%rsp)
    set_vectors
    cmpb $0, 544(%rsp)
    je vectors_wide_set
    set_wide_vectors
vectors_wide_set:
    testl %esi, %esi
    jne vectors_interrupt
vectors_yield:
    movl $AETHER_SYS_YIELD, %eax
    orq $AETHER_NATIVE_SYSCALL_TAG, %rax
    syscall
    jmp vectors_check
vectors_interrupt:
    movq 528(%rsp), %rax
    movl $1, (%rax)
    movq 520(%rsp), %rax
1:
    cmpl $0, (%rax)
    jne vectors_check
    pause
    jmp 1b
vectors_check:
    stmxcsr 536(%rsp)
    cmpl $0x3f80, 536(%rsp)
    jne vectors_failed
    check_vector %xmm0
    check_vector %xmm1
    check_vector %xmm2
    check_vector %xmm3
    check_vector %xmm4
    check_vector %xmm5
    check_vector %xmm6
    check_vector %xmm7
    check_vector %xmm8
    check_vector %xmm9
    check_vector %xmm10
    check_vector %xmm11
    check_vector %xmm12
    check_vector %xmm13
    check_vector %xmm14
    check_vector %xmm15
    cmpb $0, 544(%rsp)
    je vectors_wide_checked
    check_wide_vector %ymm0
    check_wide_vector %ymm1
    check_wide_vector %ymm2
    check_wide_vector %ymm3
    check_wide_vector %ymm4
    check_wide_vector %ymm5
    check_wide_vector %ymm6
    check_wide_vector %ymm7
    check_wide_vector %ymm8
    check_wide_vector %ymm9
    check_wide_vector %ymm10
    check_wide_vector %ymm11
    check_wide_vector %ymm12
    check_wide_vector %ymm13
    check_wide_vector %ymm14
    check_wide_vector %ymm15
vectors_wide_checked:
    subl $1, 512(%rsp)
    jne vectors_yield
    xorl %eax, %eax
    jmp vectors_done
vectors_failed:
    movl $1, %eax
vectors_done:
    movl %eax, 540(%rsp)
    fxrstor64 (%rsp)
    movl 540(%rsp), %eax
    cmpb $0, 544(%rsp)
    je 2f
    vzeroupper
2:
    leave
    ret

.global test_interrupt_clobber
test_interrupt_clobber:
    movl $AETHER_SYS_THREAD_SET_TLS, %eax
    movl $0xbabe, %edi
    orq $AETHER_NATIVE_SYSCALL_TAG, %rax
    syscall
    movl $0x1f80, -4(%rsp)
    ldmxcsr -4(%rsp)
    call vector_wide_supported
    jne 1f
    vpxor %ymm0, %ymm0, %ymm0
    vpxor %ymm1, %ymm1, %ymm1
    vpxor %ymm2, %ymm2, %ymm2
    vpxor %ymm3, %ymm3, %ymm3
    vpxor %ymm4, %ymm4, %ymm4
    vpxor %ymm5, %ymm5, %ymm5
    vpxor %ymm6, %ymm6, %ymm6
    vpxor %ymm7, %ymm7, %ymm7
    vpxor %ymm8, %ymm8, %ymm8
    vpxor %ymm9, %ymm9, %ymm9
    vpxor %ymm10, %ymm10, %ymm10
    vpxor %ymm11, %ymm11, %ymm11
    vpxor %ymm12, %ymm12, %ymm12
    vpxor %ymm13, %ymm13, %ymm13
    vpxor %ymm14, %ymm14, %ymm14
    vpxor %ymm15, %ymm15, %ymm15
    vzeroupper
1:
    pxor %xmm0, %xmm0
    pxor %xmm1, %xmm1
    pxor %xmm2, %xmm2
    pxor %xmm3, %xmm3
    pxor %xmm4, %xmm4
    pxor %xmm5, %xmm5
    pxor %xmm6, %xmm6
    pxor %xmm7, %xmm7
    pxor %xmm8, %xmm8
    pxor %xmm9, %xmm9
    pxor %xmm10, %xmm10
    pxor %xmm11, %xmm11
    pxor %xmm12, %xmm12
    pxor %xmm13, %xmm13
    pxor %xmm14, %xmm14
    pxor %xmm15, %xmm15
    ret

.global test_tls
test_tls:
    movl $0xabcdef, %eax
    ret

.global test_fault_readonly
test_fault_readonly:
    movq $0, 0x10000
    ret

.global test_fault_kernel
test_fault_kernel:
    movabsq $0xffff800000000000, %rax
    movq (%rax), %rax
    ret

.global test_payload_start, test_payload_end
test_payload_start:
    movl $91, %edi
    movl $AETHER_SYS_THREAD_EXIT, %eax
    orq $AETHER_NATIVE_SYSCALL_TAG, %rax
    syscall
1:
    jmp 1b
test_payload_end:

.section .note.GNU-stack, "", @progbits
