.option norelax
.section .text.boot, "ax"

.global _start
_start:
    j boot_entry
    .balign 8
    .quad AETHER_TEXT_OFFSET
    .quad _image_end - _start
    .quad 0
    .word 2
    .word 0
    .quad 0
    .ascii "RISCV\0\0\0"
    .word 0x05435352
    .word 0

boot_entry:
    li s2, 0
    j boot_common

.global secondary_entry
secondary_entry:
    li s2, 1

boot_common:
    csrw sie, zero
    csrw sscratch, zero
    csrci sstatus, 2
    mv tp, zero
    mv s0, a0
    mv s1, a1
    bnez s2, boot_secondary

    la t0, _bss_start
    la t1, _bss_end
1:
    bgeu t0, t1, 2f
    sw zero, 0(t0)
    addi t0, t0, 4
    j 1b
2:

    # Empty the root, then cover the whole address space with 4 MiB leaves: the
    # console and the device tree are reached before the kernel maps devices.
    la t0, boot_root
    li t1, 0
    li t2, 1024
3:
    sw zero, 0(t0)
    addi t0, t0, 4
    addi t1, t1, 1
    bltu t1, t2, 3b

    la t0, boot_root
    li t1, 0
    li t2, 1024
    li t3, 0xcf
    li t5, (AETHER_DIRECT_OFFSET >> 22)
4:
    sub t4, t1, t5
    slli t4, t4, 20
    or t4, t4, t3
    sw t4, 0(t0)
    addi t0, t0, 4
    addi t1, t1, 1
    bltu t1, t2, 4b

    # The page the image is running from stays mapped at its load address until
    # the jump below has taken us into the window.
    la t0, boot_root
    li t1, (AETHER_PHYSICAL_BASE >> 22) * 4
    add t0, t0, t1
    li t2, (AETHER_PHYSICAL_BASE >> 12)
    slli t2, t2, 10
    ori t2, t2, 0xcf
    sw t2, 0(t0)

    la t0, boot_root
    srli t0, t0, 12
    li t1, 0x80000000
    or t0, t0, t1
    la t1, boot_satp
    sw t0, 0(t1)
    csrw satp, t0
    sfence.vma
    j boot_enable

boot_secondary:
    la t0, boot_satp
    lw t0, 0(t0)
    csrw satp, t0
    sfence.vma

boot_enable:
    la t0, boot_high
    li t1, AETHER_DIRECT_OFFSET
    add t0, t0, t1
    jr t0

boot_high:
    la t0, exception_entry
    csrw stvec, t0
    bnez s2, boot_secondary_high
    la sp, _boot_stack_top
    addi sp, sp, -16
    li t0, AETHER_DIRECT_OFFSET
    add a0, s1, t0
    mv a1, s0
    call kernel_main
    j boot_park

boot_secondary_high:
    li t0, AETHER_DIRECT_OFFSET
    add a0, s1, t0
    mv tp, a0
    lw sp, 0(a0)
    call cpu_secondary_main

boot_park:
    wfi
    j boot_park

.section .bss.boot, "aw", @nobits
.balign 4096
boot_root: .skip 4096
.global boot_satp
boot_satp: .skip 4
