OUTPUT_FORMAT(elf64-x86-64)
OUTPUT_ARCH(i386:x86-64)
ENTRY(startup_32)

KERNEL_BASE = 0xffff800000000000;
PHYSICAL_BASE = 0x00100000;
SETUP_SIZE = 0x0a00;

SECTIONS
{
    . = 0;
    .setup : {
        KEEP(*(.setup))
    }
    ASSERT(SIZEOF(.setup) == SETUP_SIZE, "invalid Linux setup header size")

    . = PHYSICAL_BASE;
    .boot : AT(SETUP_SIZE) {
        _boot_start = .;
        KEEP(*(.text.boot32))
        KEEP(*(.text.boot64))
        *(.data.boot)
        _boot_end = .;
    }

    . = KERNEL_BASE + ALIGN(_boot_end, 4096);
    _image_start = KERNEL_BASE + PHYSICAL_BASE;
    _text_start = .;
    .text : AT(SETUP_SIZE + ADDR(.text) - KERNEL_BASE - PHYSICAL_BASE) {
        *(.text .text.* .ltext .ltext.*)
    }
    . = ALIGN(4096);
    _text_end = .;
    _rodata_start = .;
    .rodata : AT(SETUP_SIZE + ADDR(.rodata) - KERNEL_BASE - PHYSICAL_BASE) {
        *(.rodata .rodata.* .lrodata .lrodata.*)
        . = ALIGN(8);
        _exception_fixup_start = .;
        KEEP(*(.exception_fixup))
        _exception_fixup_end = .;
    }
    . = ALIGN(4096);
    _rodata_end = .;
    .data : AT(SETUP_SIZE + ADDR(.data) - KERNEL_BASE - PHYSICAL_BASE) {
        *(.data .data.* .ldata .ldata.*)
    }
    . = ALIGN(4096);
    _bss_start = .;
    .bss (NOLOAD) : AT(SETUP_SIZE + ADDR(.bss) - KERNEL_BASE - PHYSICAL_BASE) {
        *(.bss .bss.* .lbss .lbss.* COMMON)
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
    _image_physical_end = _image_end - KERNEL_BASE;
    _payload_file_size = SETUP_SIZE + LOADADDR(.data) + SIZEOF(.data) -
                         LOADADDR(.boot);
    _payload_paragraphs = (_payload_file_size - SETUP_SIZE + 15) / 16;
    /DISCARD/ : { *(.comment .note.* .eh_frame*) }
}
