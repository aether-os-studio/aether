/* Byte accesses the exception fixup table recovers from. */
.section .text, "ax"
.global arch_probe_read8
arch_probe_read8:
read_fault:
    ldrb w2, [x0]
    strb w2, [x1]
    mov x0, #0
    ret
.global arch_probe_write8
arch_probe_write8:
write_fault:
    strb w1, [x0]
    mov x0, #0
    ret
probe_recover:
    mov x0, #-1
    ret
.section .exception_fixup, "a"
.balign 8
    .quad read_fault, probe_recover
    .quad write_fault, probe_recover
