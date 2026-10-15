OUTPUT_ARCH(i386:x86-64)
ENTRY(test_main)
SECTIONS {
    . = 0x10000;
    .text : { *(.text.entry) *(.text*) *(.rodata*) }
    . = 0x100000;
    .data : { *(.data*) }
    .bss (NOLOAD) : { *(.bss*) *(COMMON) }
    /DISCARD/ : { *(.comment) *(.note*) *(.eh_frame*) }
}
