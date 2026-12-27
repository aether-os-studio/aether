OUTPUT_ARCH(riscv)
ENTRY(_start)
KERNEL_BASE = 0xffffffc000000000;
PHYSICAL_BASE = AETHER_PHYSICAL_BASE;
SECTIONS
{
    . = KERNEL_BASE + PHYSICAL_BASE;
    _image_start = .;
    _text_start = .;
    .text : AT(ADDR(.text) - KERNEL_BASE) {
        KEEP(*(.text.boot))
        *(.text .text.*)
    }
    . = ALIGN(4096);
    _text_end = .;
    _rodata_start = .;
    .rodata : AT(ADDR(.rodata) - KERNEL_BASE) {
        *(.rodata .rodata.*)
        . = ALIGN(8);
        _exception_fixup_start = .;
        KEEP(*(.exception_fixup))
        _exception_fixup_end = .;
    }
    . = ALIGN(4096);
    _rodata_end = .;
    .data : AT(ADDR(.data) - KERNEL_BASE) { *(.data .data.* .sdata .sdata.*) }
    . = ALIGN(4096);
    _bss_start = .;
    .bss (NOLOAD) : AT(ADDR(.bss) - KERNEL_BASE) {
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
