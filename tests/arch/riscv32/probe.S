.section .text, "ax"

.global arch_probe_read8
arch_probe_read8:
    li a4, (1 << 18)
    csrrs a3, sstatus, a4
read_fault:
    lbu a2, 0(a0)
    sb a2, 0(a1)
    li a0, 0
    j probe_finish

.global arch_probe_write8
arch_probe_write8:
    li a4, (1 << 18)
    csrrs a3, sstatus, a4
write_fault:
    sb a1, 0(a0)
    li a0, 0
    j probe_finish

probe_recover:
    li a0, -1

probe_finish:
    and a3, a3, a4
    bnez a3, 1f
    csrc sstatus, a4
1:
    ret

.section .exception_fixup, "a"
.balign 4
    .word read_fault, probe_recover
    .word write_fault, probe_recover
