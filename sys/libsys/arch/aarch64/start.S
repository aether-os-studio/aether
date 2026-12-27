.section .text.entry, "ax"
.global _start
.type _start, %function
_start:
    mov x29, #0
    mov x30, #0
    adrp x9, :got:aether_entry_bootstrap_value
    ldr x9, [x9, :got_lo12:aether_entry_bootstrap_value]
    str x0, [x9]
    bl aether_main
    bl aether_program_exit
1:
    b 1b
.size _start, .-_start
.section .note.GNU-stack, "", %progbits
