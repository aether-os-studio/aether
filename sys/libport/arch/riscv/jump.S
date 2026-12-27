/* Both targets use the double-precision hard-float ABI. */
#if __riscv_xlen == 64
#define LOAD ld
#define SAVE sd
#else
#define LOAD lw
#define SAVE sw
#endif
#define WORD __SIZEOF_POINTER__
.macro context integer, floating
    \integer ra, 0(a0)
    \integer sp, WORD(a0)
    .irp index,0,1,2,3,4,5,6,7,8,9,10,11
        \integer s\index, ((2 + \index) * WORD)(a0)
        \floating fs\index, (14 * WORD + 8 * \index)(a0)
    .endr
.endm

.text
.global setjmp
.type setjmp,@function
setjmp:
    context SAVE, fsd
    li a0, 0
    ret
.size setjmp,.-setjmp

.global longjmp
.type longjmp,@function
longjmp:
    context LOAD, fld
    seqz a0, a1
    add a0, a0, a1
    ret
.size longjmp,.-longjmp
.section .note.GNU-stack,"",@progbits
