.section .text, "ax"
.option arch, +d

/* Exchange the stacks, keeping only the registers a call does not save. */
.global arch_context_switch
arch_context_switch:
    addi sp, sp, -52
    sw s0, 0(sp)
    sw s1, 4(sp)
    sw s2, 8(sp)
    sw s3, 12(sp)
    sw s4, 16(sp)
    sw s5, 20(sp)
    sw s6, 24(sp)
    sw s7, 28(sp)
    sw s8, 32(sp)
    sw s9, 36(sp)
    sw s10, 40(sp)
    sw s11, 44(sp)
    sw ra, 48(sp)
    sw sp, 0(a0)
    lw sp, 0(a1)
    lw s0, 0(sp)
    lw s1, 4(sp)
    lw s2, 8(sp)
    lw s3, 12(sp)
    lw s4, 16(sp)
    lw s5, 20(sp)
    lw s6, 24(sp)
    lw s7, 28(sp)
    lw s8, 32(sp)
    lw s9, 36(sp)
    lw s10, 40(sp)
    lw s11, 44(sp)
    lw ra, 48(sp)
    addi sp, sp, 52
    ret

/* A thread's first entry has no saved call to return through: release the
   thread that switched to it, then enter the frame it was created with. */
.global arch_thread_enter
arch_thread_enter:
    mv s0, sp
    call scheduler_release_pending
    mv sp, s0
    tail arch_frame_return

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
