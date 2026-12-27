.section .text.entry, "ax"
.global _start
.type _start, @function
_start:
    xorq %rbp, %rbp
    movq aether_entry_bootstrap_value@GOTPCREL(%rip), %rax
    movq %rdi, (%rax)
    call aether_main
    movslq %eax, %rdi
    call aether_program_exit
1:
    jmp 1b
.size _start, .-_start
.section .note.GNU-stack, "", @progbits
