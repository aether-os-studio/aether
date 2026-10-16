OUTPUT_ARCH(riscv)
ENTRY(_start)

SECTIONS
{
    . = AETHER_DIRECT_OFFSET + AETHER_PHYSICAL_BASE;
    _image_start = .;
    _text_start = .;
    .text : AT(ADDR(.text) - AETHER_DIRECT_OFFSET) {
        KEEP(*(.text.boot))
        *(.text .text.*)
    }

    . = ALIGN(4096);
    _text_end = .;

    _rodata_start = .;
    .rodata : AT(ADDR(.rodata) - AETHER_DIRECT_OFFSET) {
        *(.rodata .rodata.*)
        . = ALIGN(4);
        _exception_fixup_start = .;
        KEEP(*(.exception_fixup))
        _exception_fixup_end = .;
    }

    . = ALIGN(4096);
    _rodata_end = .;

    .data : AT(ADDR(.data) - AETHER_DIRECT_OFFSET) {
        *(.data .data.* .sdata .sdata.*)
    }

    . = ALIGN(4096);

    _bss_start = .;
    .bss (NOLOAD) : AT(ADDR(.bss) - AETHER_DIRECT_OFFSET) {
        *(.bss .bss.* .sbss .sbss.* COMMON)
        . = ALIGN(4096);
        _boot_stack_guard = .;
        . += 4096;
        _boot_stack_bottom = .;
        . += 32768;
        _boot_stack_top = .;
    }

    . = ALIGN(4096);
    _bss_end = .;
    _image_end = .;

    /DISCARD/ : { *(.comment .note.* .eh_frame*) }
}
