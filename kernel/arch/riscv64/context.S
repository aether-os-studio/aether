.section .text, "ax"
.option arch, +d

/* Exchange the stacks, keeping only the registers a call does not save. */
.global arch_context_switch
arch_context_switch:
    addi sp, sp, -104
    sd s0, 0(sp)
    sd s1, 8(sp)
    sd s2, 16(sp)
    sd s3, 24(sp)
    sd s4, 32(sp)
    sd s5, 40(sp)
    sd s6, 48(sp)
    sd s7, 56(sp)
    sd s8, 64(sp)
    sd s9, 72(sp)
    sd s10, 80(sp)
    sd s11, 88(sp)
    sd ra, 96(sp)
    sd sp, 0(a0)
    ld sp, 0(a1)
    ld s0, 0(sp)
    ld s1, 8(sp)
    ld s2, 16(sp)
    ld s3, 24(sp)
    ld s4, 32(sp)
    ld s5, 40(sp)
    ld s6, 48(sp)
    ld s7, 56(sp)
    ld s8, 64(sp)
    ld s9, 72(sp)
    ld s10, 80(sp)
    ld s11, 88(sp)
    ld ra, 96(sp)
    addi sp, sp, 104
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
