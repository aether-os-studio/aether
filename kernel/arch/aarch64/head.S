/* The arm64 Image header GRUB reads, wrapped around a PE/COFF header for UEFI. */
#define SCTLR_EL1_RES1 0x30d00800
/* M, C, SA, SA0, I, DZE, UCT, nTWI, nTWE, UCI. */
#define SCTLR_EL1_ON (SCTLR_EL1_RES1 | 0x1 | 0x4 | 0x8 | 0x10 | 0x1000 | \
                      0x4000 | 0x8000 | 0x10000 | 0x40000 | 0x4000000)
#define AARCH64_MAIR 0x4404ff

.section .head.text, "ax"
.global _start
_start:
.Lhead:
    /* "MZ" as an instruction that does nothing: ccmp x18, #0, #0xd, pl. */
    .inst 0xfa405a4d
    b .Lpark
    .quad 0                     /* text_offset */
    .quad __pe_image_size       /* image_size */
    .quad 0xa                   /* little endian, 4 KiB pages, anywhere */
    .quad 0, 0, 0
    .ascii "ARM\x64"
    .long .Lpe - .Lhead
.Lpe:
    .ascii "PE\0\0"
    .short 0xaa64               /* Machine */
    .short 2                    /* NumberOfSections */
    .long 0, 0, 0
    .short .Lsections - .Loptional
    .short 0x206                /* executable, no line numbers or symbols */
.Loptional:
    .short 0x20b                /* PE32+ */
    .byte 2, 20
    .long __pe_text_size
    .long __pe_data_size
    .long 0
    .long __pe_entry
    .long __pe_text_rva
    .quad 0                     /* ImageBase */
    .long 0x1000                /* SectionAlignment */
    .long 0x1000                /* FileAlignment */
    .short 0, 0
    /* Image version 1.1: GRUB hands the initrd over through LoadFile2. */
    .short 1, 1
    .short 0, 0
    .long 0
    .long __pe_image_size
    .long 0x1000                /* SizeOfHeaders */
    .long 0
    .short 10                   /* EFI application */
    .short 0
    .quad 0, 0, 0, 0
    .long 0
    .long 6                     /* NumberOfRvaAndSizes */
    .quad 0, 0, 0, 0, 0, 0
.Lsections:
    .ascii ".text\0\0\0"
    .long __pe_text_size, __pe_text_rva, __pe_text_size, __pe_text_rva
    .long 0, 0
    .short 0, 0
    .long 0x60000020            /* code, read, execute */
    .ascii ".data\0\0\0"
    .long __pe_data_size, __pe_data_rva, __pe_data_file_size, __pe_data_rva
    .long 0, 0
    .short 0, 0
    .long 0xc0000040            /* initialized data, read, write */
.Lpark:
    wfe
    b .Lpark

.section .text, "ax"
.global efi_pe_entry
efi_pe_entry:
    stp x29, x30, [sp, #-16]!
    mov x29, sp
    bl aarch64_efi_main
    ldp x29, x30, [sp], #16
    ret

/* Leave the firmware's translation regime: x0 is the boot record's address. */
.global aarch64_efi_enter
aarch64_efi_enter:
    msr daifset, #0xf
    mov x19, x0
    mov x20, #0
    mrs x1, CurrentEL
    cmp x1, #(2 << 2)
    b.ne 1f
    mov x2, #0x5
    mrs x1, sctlr_el2
    bic x1, x1, x2
    msr sctlr_el2, x1
    b 2f
1:
    mov x2, #0x5
    mrs x1, sctlr_el1
    bic x1, x1, x2
    msr sctlr_el1, x1
2:
    isb
    ic iallu
    dsb nsh
    isb
    b .Lcommon

/* PSCI starts a processor here with its MMU off; x0 is its cpu record. */
.global secondary_entry
secondary_entry:
    msr daifset, #0xf
    mov x19, x0
    mov x20, #1

.Lcommon:
    mrs x1, CurrentEL
    cmp x1, #(2 << 2)
    b.ne .Lel1
    /* EL2: give EL1 the counters, AArch64, and the FP unit, then drop. */
    mrs x1, cnthctl_el2
    orr x1, x1, #3
    msr cnthctl_el2, x1
    msr cntvoff_el2, xzr
    mov x1, #(1 << 31)
    msr hcr_el2, x1
    mov x1, #0x33ff
    msr cptr_el2, x1
    msr hstr_el2, xzr
    msr vttbr_el2, xzr
    mrs x1, midr_el1
    msr vpidr_el2, x1
    mrs x1, mpidr_el1
    msr vmpidr_el2, x1
    ldr x1, =SCTLR_EL1_RES1
    msr sctlr_el1, x1
    mov x1, #0x3c5
    msr spsr_el2, x1
    adr x1, .Lel1
    msr elr_el2, x1
    eret
.Lel1:
    ldr x1, =SCTLR_EL1_RES1
    msr sctlr_el1, x1
    isb
    mov x1, #(3 << 20)
    msr cpacr_el1, x1
    mrs x1, cntkctl_el1
    orr x1, x1, #2
    msr cntkctl_el1, x1
    ldr x1, =AARCH64_MAIR
    msr mair_el1, x1
    adrp x2, aarch64_boot_tcr
    ldr x1, [x2, :lo12:aarch64_boot_tcr]
    msr tcr_el1, x1
    adrp x2, aarch64_boot_ttbr0
    ldr x1, [x2, :lo12:aarch64_boot_ttbr0]
    msr ttbr0_el1, x1
    adrp x2, aarch64_boot_ttbr1
    ldr x1, [x2, :lo12:aarch64_boot_ttbr1]
    msr ttbr1_el1, x1
    isb
    tlbi vmalle1
    dsb nsh
    isb
    ldr x1, =SCTLR_EL1_ON
    msr sctlr_el1, x1
    isb
    ic iallu
    dsb nsh
    isb
    /* The kernel's addresses are its physical ones in the direct map. */
    movz x21, #0xffff, lsl #48
    adr x1, .Lhigh
    add x1, x1, x21
    br x1
.Lhigh:
    adrp x1, exception_vectors
    add x1, x1, :lo12:exception_vectors
    msr vbar_el1, x1
    isb
    mov x29, #0
    mov x30, #0
    add x0, x19, x21
    cbnz x20, .Lsecondary
    adrp x1, _boot_stack_top
    add x1, x1, :lo12:_boot_stack_top
    sub sp, x1, #16
    mov x1, #0
    bl kernel_main
    b .Lhalt
.Lsecondary:
    msr tpidr_el1, x0
    ldr x1, [x0]
    mov sp, x1
    bl cpu_secondary_main
.Lhalt:
    wfe
    b .Lhalt

/* Replace TTBR1 from the identity map, with nothing mapped in between. */
.global aarch64_replace_ttbr1
aarch64_replace_ttbr1:
    mrs x6, daif
    msr daifset, #0xf
    mrs x5, ttbr0_el1
    adrp x1, aarch64_boot_ttbr0
    ldr x1, [x1, :lo12:aarch64_boot_ttbr0]
    msr ttbr0_el1, x1
    isb
    tlbi vmalle1
    dsb nsh
    isb
    movz x3, #0xffff, lsl #48
    adr x2, 1f
    sub x2, x2, x3
    br x2
1:
    adrp x4, aarch64_zero_table
    msr ttbr1_el1, x4
    isb
    tlbi vmalle1
    dsb nsh
    isb
    msr ttbr1_el1, x0
    isb
    tlbi vmalle1
    dsb nsh
    isb
    msr ttbr0_el1, x5
    isb
    tlbi vmalle1
    dsb nsh
    isb
    msr daif, x6
    ret

.section .bss.boot, "aw", @nobits
.balign 4096
.global aarch64_zero_table
aarch64_zero_table: .skip 4096
