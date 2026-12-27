#include <arch/physical.h>

.section .setup, "a"
.code16
.org 0x1f1
.byte 4
.word 0
.long _payload_paragraphs
.word 0
.word 0
.word 0
.word 0xaa55
.byte 0xeb, 0x6e
.ascii "HdrS"
.word 0x020e
.long 0
.word 0
.word 0
.byte 0
.byte 0x01
.word 0
.long startup_32
.long 0
.long 0
.long 0
.word 0
.byte 0
.byte 0
.long 0
.long 0x37ffffff
.long 0x00200000
.byte 0
.byte 21
.word 0x0001
.long 2048
.long 0
.quad 0
.long 0
.long 0
.quad 0
.quad 0x00100000
.long _image_physical_end - 0x00100000
.long 0
.long 0
.org 0x270
    cli
1:
    hlt
    jmp 1b
.org 0x0a00

/* Identity and high mappings of all physical memory in 2 MiB pages. The
 * same bytes run in 32- and 64-bit mode, so both entries share them. */
.macro build_page_tables
    movl $boot_pml4, %edi
    xorl %eax, %eax
    movl $((2 + X86_BOOT_PD_COUNT) * 4096 / 4), %ecx
    rep stosl

    movl $boot_pdpt, %eax
    orl $3, %eax
    movl %eax, boot_pml4
    movl %eax, boot_pml4 + 256 * 8

    movl $boot_pd0, %eax
    orl $3, %eax
    movl $boot_pdpt, %edi
    movl $X86_BOOT_PD_COUNT, %ecx
1:
    movl %eax, (%edi)
    addl $4096, %eax
    addl $8, %edi
    loop 1b

    movl $boot_pd0, %edi
    movl $0x00000083, %eax
    xorl %edx, %edx
    movl $(X86_BOOT_PD_COUNT * 512), %ecx
1:
    movl %eax, (%edi)
    movl %edx, 4(%edi)
    addl $0x00200000, %eax
    adcl $0, %edx
    addl $8, %edi
    loop 1b
.endm

.section .text.boot32, "ax"
.code32
.global startup_32
.type startup_32, @function
startup_32:
    cli
    cld
    movl %esi, %ebp

    build_page_tables

    lgdt boot_gdt_pointer
    movl %cr4, %eax
    orl $(1 << 5), %eax
    movl %eax, %cr4
    movl $boot_pml4, %eax
    movl %eax, %cr3
    movl $0xc0000080, %ecx
    rdmsr
    orl $((1 << 8) | (1 << 11)), %eax
    wrmsr
    movl %cr0, %eax
    orl $((1 << 31) | (1 << 16) | 1), %eax
    movl %eax, %cr0
    ljmpl $0x08, $startup_64
.size startup_32, .-startup_32

/* The 64-bit boot protocol entry UEFI GRUB uses: long mode, %rsi the boot
 * parameters. Our own page tables and GDT replace the firmware's. */
.org 0x200
.code64
.type startup_64_efi, @function
startup_64_efi:
    cli
    cld
    movl %esi, %ebp
    build_page_tables
    lgdt boot_gdt_pointer64
    movl $0xc0000080, %ecx
    rdmsr
    orl $(1 << 11), %eax
    wrmsr
    movl $boot_pml4, %eax
    movq %rax, %cr3
    movq %cr0, %rax
    orl $(1 << 16), %eax
    movq %rax, %cr0
    pushq $0x08
    movl $startup_64, %eax
    pushq %rax
    lretq
.size startup_64_efi, .-startup_64_efi

.section .text.boot64, "ax"
.code64
.type startup_64, @function
startup_64:
    movw $0x10, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl %ebp, %esi
    movabsq $boot_high, %rax
    jmp *%rax
.size startup_64, .-startup_64

.section .data.boot, "aw"
.balign 8
boot_gdt:
    .quad 0
    .quad 0x00af9a000000ffff
    .quad 0x00cf92000000ffff
boot_gdt_end:
boot_gdt_pointer:
    .word boot_gdt_end - boot_gdt - 1
    .long boot_gdt
boot_gdt_pointer64:
    .word boot_gdt_end - boot_gdt - 1
    .quad boot_gdt

.balign 4096
boot_pml4:
    .skip 4096
boot_pdpt:
    .skip 4096
boot_pd0:
    .skip X86_BOOT_PD_COUNT * 4096

.section .text, "ax"
.code64
boot_high:
    movabsq $0xffff800000000000, %rax
    addq %rax, %rsi
    movq %rsi, %r12
    movabsq $_boot_stack_top, %rsp
    xorq %rbp, %rbp

    movabsq $_bss_start, %r8
    movabsq $_bss_end, %rcx
    subq %r8, %rcx
    movq %r8, %rdi
    xorl %eax, %eax
    rep stosb

    movq %r12, %rdi
    xorl %esi, %esi
    call kernel_main
2:
    cli
    hlt
    jmp 2b

.section .note.GNU-stack, "", @progbits
