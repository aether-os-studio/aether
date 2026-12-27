.option norelax
.option pic
.section .text.entry, "ax"
.global _start
.type _start, @function
_start:
    li s0, 0
    li ra, 0
    la t0, aether_entry_bootstrap_value
    sd a0, 0(t0)
    call aether_main
    call aether_program_exit
1:
    j 1b
.size _start, .-_start
.section .note.GNU-stack, "", @progbits
