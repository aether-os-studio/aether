	.text
	.globl __aether_signal_call_stack
	.hidden __aether_signal_call_stack
	.type __aether_signal_call_stack, @function
__aether_signal_call_stack:
	.cfi_startproc
	pushq %rbp
	.cfi_def_cfa_offset 16
	.cfi_offset %rbp, -16
	movq %rsp, %rbp
	.cfi_def_cfa_register %rbp
	movq %rdi, %rsp
	andq $-16, %rsp
	movq %rdx, %rdi
	call *%rsi
	movq %rbp, %rsp
	popq %rbp
	.cfi_def_cfa %rsp, 8
	.cfi_restore %rbp
	ret
	.cfi_endproc
	.size __aether_signal_call_stack, .-__aether_signal_call_stack
	.section .note.GNU-stack,"",@progbits
