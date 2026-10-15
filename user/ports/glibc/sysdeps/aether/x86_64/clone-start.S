#include <aether/syscall.h>

	.text
	.globl __aether_thread_clone_start
	.hidden __aether_thread_clone_start
	.type __aether_thread_clone_start, @function
	.p2align 4
__aether_thread_clone_start:
	# Install TLS before a call can enter the dynamic linker.
	pushq %rdi
	movq 16(%rdi), %rdi
	movl $AETHER_SYS_THREAD_SET_TLS, %eax
	orq $AETHER_NATIVE_SYSCALL_TAG, %rax
	syscall
	testq %rax, %rax
	js .Lthread_tls_failed
	movq (%rsp), %rdi
	call __aether_thread_clone_child
	ud2
.Lthread_tls_failed:
	movl $127, %edi
	movl $AETHER_SYS_PROGRAM_EXIT, %eax
	orq $AETHER_NATIVE_SYSCALL_TAG, %rax
	syscall
	ud2
	.size __aether_thread_clone_start, .-__aether_thread_clone_start

	.globl __aether_process_clone_start
	.hidden __aether_process_clone_start
	.type __aether_process_clone_start, @function
	.p2align 4
__aether_process_clone_start:
	# The trampoline receives an aligned stack pointing at the call record.
	movq %rsp, %rsi
	call __aether_process_clone_child
	ud2
	.size __aether_process_clone_start, .-__aether_process_clone_start

	.globl __aether_arch_clone
	.hidden __aether_arch_clone
	.type __aether_arch_clone, @function
	.p2align 4
__aether_arch_clone:
	pushq %rbx
	pushq %rbp
	pushq %r12
	pushq %r13
	pushq %r14
	pushq %r15
	pushq %rdi
	movq %rdi, %rdx
	leaq .Lclone_child(%rip), %rdi
	movq %rsp, %rsi
	call __aether_clone_request
	jmp .Lclone_restore
.Lclone_child:
	movq (%rsp), %rsi
	call __aether_clone_child
	xorl %eax, %eax
.Lclone_restore:
	addq $8, %rsp
	popq %r15
	popq %r14
	popq %r13
	popq %r12
	popq %rbp
	popq %rbx
	ret
	.size __aether_arch_clone, .-__aether_arch_clone
	.section .note.GNU-stack,"",@progbits
