/* LKL may copy a saved jump buffer. Save the caller's nonvolatile registers,
 * stack and return PC directly; the buffer needs no self-relative pointers. */
.text
.global lcompat_jump_set
.global lcompat_jump_back
#if __riscv_xlen == 64
#define STORE sd
#define LOAD ld
#else
#define STORE sw
#define LOAD lw
#endif
.macro integer_context op
    \op ra, 0(a0)
    \op sp, 8(a0)
    \op s0, 16(a0)
    \op s1, 24(a0)
    \op s2, 32(a0)
    \op s3, 40(a0)
    \op s4, 48(a0)
    \op s5, 56(a0)
    \op s6, 64(a0)
    \op s7, 72(a0)
    \op s8, 80(a0)
    \op s9, 88(a0)
    \op s10, 96(a0)
    \op s11, 104(a0)
.endm
.macro float_context op
    .irp i,0,1,2,3,4,5,6,7,8,9,10,11
        \op fs\i, (112+8*\i)(a0)
    .endr
.endm
lcompat_jump_set:
    integer_context STORE
#if defined(__riscv_float_abi_double)
    float_context fsd
#elif defined(__riscv_float_abi_single)
    float_context fsw
#endif
    jr a1
lcompat_jump_back:
    integer_context LOAD
#if defined(__riscv_float_abi_double)
    float_context fld
#elif defined(__riscv_float_abi_single)
    float_context flw
#endif
    ret
.section .note.GNU-stack,"",%progbits
