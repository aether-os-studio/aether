.option norelax
.option pic
.section .text.entry, "ax"

.global _start
.type _start, @function

_start:
    li s0, 0
    li ra, 0
    la t0, aether_entry_bootstrap_value
    sw a0, 0(t0)
    call aether_main
    /* A 64-bit argument spans the a0/a1 pair here, so the code the program
     * returns has to be sign-extended into both halves of it. */
    srai a1, a0, 31
    call aether_program_exit
1:
    j 1b

.size _start, .-_start
.section .note.GNU-stack, "", @progbits
