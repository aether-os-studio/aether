.section .text, "ax"
.option arch, +d

.global arch_fp_save
arch_fp_save:
    addi a1, a0, 320
    .irp regno,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    fsd f\regno, (\regno * 8)(a1)
    .endr
    frcsr a1
    li a2, 2496
    add a2, a2, a0
    sw a1, 0(a2)
    ret

.global arch_fp_restore
arch_fp_restore:
    addi a1, a0, 320
    .irp regno,0,1,2,3,4,5,6,7,8,9,10,11,12,13,14,15,16,17,18,19,20,21,22,23,24,25,26,27,28,29,30,31
    fld f\regno, (\regno * 8)(a1)
    .endr
    li a2, 2496
    add a2, a2, a0
    lw a1, 0(a2)
    fscsr a1
    ret
