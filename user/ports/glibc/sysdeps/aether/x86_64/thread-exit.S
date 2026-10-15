#include <aether/syscall.h>

	.text
	.globl __aether_thread_exit
	.hidden __aether_thread_exit
	.type __aether_thread_exit, @function
	.p2align 4
__aether_thread_exit:
	movslq %edi, %r12
	movq %rsi, %r13
	movq %rdx, %r14
	xorl %edx, %edx
	xorl %r10d, %r10d
	xorl %r8d, %r8d
	xorl %r9d, %r9d
	xorl %edi, %edi
	xorl %esi, %esi
	movl $AETHER_SYS_INTERRUPT_CONFIGURE, %eax
	orq $AETHER_NATIVE_SYSCALL_TAG, %rax
	syscall
	testq %r13, %r13
	jz .Lthread_close
	# Joiners may reuse the stack and TLS as soon as this word is cleared.
	# Everything needed afterwards stays in registers.
	movl $0, (%r13)
	movq %r13, %rdi
	movl $1, %esi
	movl $AETHER_SYS_FUTEX_WAKE, %eax
	orq $AETHER_NATIVE_SYSCALL_TAG, %rax
	syscall
.Lthread_close:
	testq %r14, %r14
	jz .Lthread_exit
	movq %r14, %rdi
	movl $AETHER_SYS_DESTROY_HANDLE, %eax
	orq $AETHER_NATIVE_SYSCALL_TAG, %rax
	syscall
.Lthread_exit:
	movq %r12, %rdi
	movl $AETHER_SYS_THREAD_EXIT, %eax
	orq $AETHER_NATIVE_SYSCALL_TAG, %rax
	syscall
	ud2
	.size __aether_thread_exit, .-__aether_thread_exit
	.section .note.GNU-stack,"",@progbits
