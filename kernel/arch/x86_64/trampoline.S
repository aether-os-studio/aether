.section .rodata, "a"
.code16
.global x86_trampoline_start
x86_trampoline_start:
    cli
    cld
    movw %cs, %ax
    movw %ax, %ds
    movw %ax, %es
    xorw %ax, %ax
    movw %ax, %ss
    movw $0x7ff0, %sp
    lgdtw x86_trampoline_gdt_pointer - x86_trampoline_start
    movl %cr0, %eax
    orl $1, %eax
    movl %eax, %cr0
    ljmpl $0x08, $(0x8000 + x86_trampoline_protected - x86_trampoline_start)

.code32
x86_trampoline_protected:
    movw $0x18, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movl %cr4, %eax
    orl $(1 << 5), %eax
    movl %eax, %cr4
    movl 0x8000 + x86_trampoline_cr3 - x86_trampoline_start, %eax
    movl %eax, %cr3
    movl $0xc0000080, %ecx
    rdmsr
    orl $((1 << 8) | (1 << 11)), %eax
    wrmsr
    movl %cr0, %eax
    orl $((1 << 31) | (1 << 16)), %eax
    movl %eax, %cr0
    ljmpl $0x10, $(0x8000 + x86_trampoline_long - x86_trampoline_start)

.code64
x86_trampoline_long:
    movw $0x18, %ax
    movw %ax, %ds
    movw %ax, %es
    movw %ax, %ss
    movq x86_trampoline_stack(%rip), %rsp
    movq x86_trampoline_cpu(%rip), %rdi
    movq x86_trampoline_entry(%rip), %rax
    jmp *%rax

.balign 8
x86_trampoline_gdt:
    .quad 0
    .quad 0x00cf9b000000ffff
    .quad 0x00af9b000000ffff
    .quad 0x00cf93000000ffff
x86_trampoline_gdt_end:
x86_trampoline_gdt_pointer:
    .word x86_trampoline_gdt_end - x86_trampoline_gdt - 1
    .long 0x8000 + x86_trampoline_gdt - x86_trampoline_start

.global x86_trampoline_cr3
x86_trampoline_cr3:
    .long 0
.global x86_trampoline_stack
x86_trampoline_stack:
    .quad 0
.global x86_trampoline_cpu
x86_trampoline_cpu:
    .quad 0
.global x86_trampoline_entry
x86_trampoline_entry:
    .quad 0
.global x86_trampoline_end
x86_trampoline_end:

.section .note.GNU-stack, "", @progbits
