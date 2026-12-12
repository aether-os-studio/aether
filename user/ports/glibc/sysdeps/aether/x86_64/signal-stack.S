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

	/* DW_CFA_expression: the saved register is at r12 + offset. */
	.macro saved_register reg, offset
	.if \offset < 64
	.cfi_escape 0x10, \reg, 2, 0x7c, \offset
	.else
	.cfi_escape 0x10, \reg, 3, 0x7c, (\offset & 127) | 128, \offset >> 7
	.endif
	.endm

	/* RDI points to struct aether_registers, supplied by the kernel.
	   The interrupted PC and stack come from that structure. */
	.macro signal_entry name, handler
	.globl \name
	.hidden \name
	.hidden \handler
	.type \name, @function
\name:
	.cfi_startproc
	.cfi_signal_frame
	movq %rdi, %r12
	subq $8, %rsp
	/* DW_CFA_def_cfa_expression: *(r12 + 248). */
	.cfi_escape 0x0f, 4, 0x7c, 0xf8, 0x01, 0x06
	saved_register 0, 0	/* RAX */
	saved_register 3, 8	/* RBX */
	saved_register 2, 16	/* RCX */
	saved_register 1, 24	/* RDX */
	saved_register 4, 32	/* RSI */
	saved_register 5, 40	/* RDI */
	saved_register 6, 48	/* RBP */
	saved_register 8, 56	/* R8 */
	saved_register 9, 64	/* R9 */
	saved_register 10, 72	/* R10 */
	saved_register 11, 80	/* R11 */
	saved_register 12, 88	/* R12 */
	saved_register 13, 96	/* R13 */
	saved_register 14, 104	/* R14 */
	saved_register 15, 112	/* R15 */
	saved_register 7, 248	/* RSP */
	saved_register 16, 256	/* RIP */
	call \handler
	ud2
	.cfi_endproc
	.size \name, .-\name
	.endm

	signal_entry __aether_signal_entry, __aether_signal_deliver
	signal_entry __aether_fault_entry, __aether_signal_fault
	.section .note.GNU-stack,"",@progbits
