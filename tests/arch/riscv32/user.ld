OUTPUT_ARCH(riscv)
ENTRY(test_main)

SECTIONS {
    . = 0x10000;
    .text : { *(.text.entry) *(.text*) *(.rodata*) }

    . = 0x100000;
    .data : { *(.data* .sdata*) }
    .bss (NOLOAD) : { *(.bss* .sbss*) *(COMMON) }

    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
