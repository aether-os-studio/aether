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
    sd zero, 0(t0)
    addi t0, t0, 8
    j 1b
2:
    # Cover the direct window before the allocator can return high RAM.
    la t0, boot_sv39
    li t1, 0
    li t2, 256
3:
    slli t3, t1, 28
    ori t3, t3, 0xcf
    sd t3, 0(t0)
    li t4, 2048
    add t4, t4, t0
    sd t3, 0(t4)
    addi t0, t0, 8
    addi t1, t1, 1
    bltu t1, t2, 3b
    la t0, boot_sv39
    srli t0, t0, 2
    ori t0, t0, 1
    la t1, boot_sv48
    sd t0, 0(t1)
    li t2, 4088
    add t2, t2, t1
    sd t0, 0(t2)
    srli t1, t1, 2
    ori t1, t1, 1
    la t0, boot_sv57
    sd t1, 0(t0)
    li t2, 4088
    add t2, t2, t0
    sd t1, 0(t2)
#if RISCV_MMU_MODE == 0
    li s3, 10
#else
    li s3, RISCV_MMU_MODE
#endif
boot_probe:
    la s4, boot_sv39
    addi t0, s3, -8
    slli t0, t0, 12
    add s4, s4, t0
    srli s4, s4, 12
    slli t0, s3, 60
    or s4, s4, t0
    csrw satp, s4
    sfence.vma
    csrr t1, satp
    beq t1, s4, boot_selected
#if RISCV_MMU_MODE == 0
    addi s3, s3, -1
    li t0, 8
    bgeu s3, t0, boot_probe
#endif
boot_park:
    wfi
    j boot_park
boot_selected:
    la t0, boot_satp
    sd s4, 0(t0)
    j boot_enable
boot_secondary:
    la t0, boot_satp
    ld s4, 0(t0)
    csrw satp, s4
    sfence.vma
boot_enable:
    la t0, boot_high
    li t1, 0xffffffc000000000
    add t0, t0, t1
    jr t0
boot_high:
    la t0, exception_entry
    csrw stvec, t0
    bnez s2, boot_secondary_high
    la sp, _boot_stack_top
    addi sp, sp, -16
    li t0, 0xffffffc000000000
    add a0, s1, t0
    mv a1, s0
    call kernel_main
    j boot_park
boot_secondary_high:
    li t0, 0xffffffc000000000
    add a0, s1, t0
    mv tp, a0
    ld sp, 0(a0)
    call cpu_secondary_main
    j boot_park

.section .bss.boot, "aw", @nobits
.balign 4096
boot_sv39: .skip 4096
boot_sv48: .skip 4096
boot_sv57: .skip 4096
.global boot_satp
boot_satp: .skip 8
