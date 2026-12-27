OUTPUT_FORMAT(elf64-littleaarch64)
OUTPUT_ARCH(aarch64)
ENTRY(_start)

/* Linked PIE at zero: the file is the PE image, RVA equals link address, and
   the EFI stub relocates it to the direct map alias of wherever it loaded. */
SECTIONS
{
    . = 0;
    _image_start = .;
    _text_start = .;
    .head.text : { KEEP(*(.head.text)) }
    . = 0x1000;
    .text : {
        _pe_text = .;
        *(.text .text.*)
    }
    . = ALIGN(4096);
    _text_end = .;
    _rodata_start = .;
    .rodata : {
        *(.rodata .rodata.*)
        . = ALIGN(8);
        _exception_fixup_start = .;
        KEEP(*(.exception_fixup))
        _exception_fixup_end = .;
    }
    .rela.dyn : {
        __rela_start = .;
        *(.rela .rela.*)
        __rela_end = .;
    }
    .dynsym : { *(.dynsym) }
    .dynstr : { *(.dynstr) }
    .hash : { *(.hash) }
    .gnu.hash : { *(.gnu.hash) }
    .dynamic : { *(.dynamic) }
    . = ALIGN(4096);
    _rodata_end = .;
    .data : {
        *(.data .data.*)
        *(.got .got.*)
        . = ALIGN(4096);
        _edata = .;
    }
    _bss_start = .;
    .bss (NOLOAD) : {
        *(.bss.boot)
        *(.bss .bss.* COMMON)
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

    __pe_text_rva = ABSOLUTE(_pe_text);
    __pe_text_size = ABSOLUTE(_text_end - _pe_text);
    __pe_data_rva = ABSOLUTE(_text_end);
    __pe_data_size = ABSOLUTE(_image_end - _text_end);
    __pe_data_file_size = ABSOLUTE(_edata - _text_end);
    __pe_image_size = ABSOLUTE(_image_end);
    __pe_entry = ABSOLUTE(efi_pe_entry);

    /DISCARD/ : { *(.comment .note.* .eh_frame* .interp) }
}
