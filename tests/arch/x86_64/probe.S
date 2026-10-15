.section .text, "ax"
.global arch_probe_read8
arch_probe_read8:
read_fault:
    movb (%rdi), %al
    movb %al, (%rsi)
    xorl %eax, %eax
    ret
.global arch_probe_write8
arch_probe_write8:
write_fault:
    movb %sil, (%rdi)
    xorl %eax, %eax
    ret
probe_recover:
    movl $-1, %eax
    ret

.section .exception_fixup, "a"
.balign 8
    .quad read_fault, probe_recover
    .quad write_fault, probe_recover

.section .note.GNU-stack, "", @progbits
