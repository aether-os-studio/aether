/* Both processes restore the saved calling frame. Only the child updates
   ctid; its entry receives the new POSIX endpoint in rdi. */

	.text
	.globl	__aether_arch_fork
	.hidden	__aether_arch_fork
	.type	__aether_arch_fork, @function
	.p2align 4
__aether_arch_fork:
	pushq	%rbx
	pushq	%rbp
	pushq	%r12
	pushq	%r13
	pushq	%r14
	pushq	%r15
	pushq	%rdi
	leaq	.Lfork_child(%rip), %rdi
	movq	%rsp, %rsi
	call	__aether_fork_request
	jmp	.Lfork_restore
.Lfork_child:
	call	__aether_fork_child
	movq	(%rsp), %rcx
	movl	%eax, (%rcx)
	xorl	%eax, %eax
.Lfork_restore:
	addq	$8, %rsp
	popq	%r15
	popq	%r14
	popq	%r13
	popq	%r12
	popq	%rbp
	popq	%rbx
	ret
	.size	__aether_arch_fork, .-__aether_arch_fork
	.section	.note.GNU-stack, "", @progbits
