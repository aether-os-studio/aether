/* Save the psABI preserved state around a call that returns in two processes.
 */
/* clang-format off */
#include <sys/asm.h>

/* A slot per preserved integer register, then the callee's answer slot, the
 * floats and the control register; every offset is a register width. */
#define CALL_FRAME_ARGUMENT (13 * SZREG)
#define CALL_FRAME_FLOATS (14 * SZREG)
#define CALL_FRAME_CONTROL (CALL_FRAME_FLOATS + 12 * SZFREG)
#define CALL_FRAME_SIZE ((CALL_FRAME_CONTROL + SZREG + 15) & ~15)

.macro save_call_frame
    addi sp, sp, -CALL_FRAME_SIZE
    REG_S ra, 0 * SZREG(sp)
    REG_S s0, 1 * SZREG(sp)
    REG_S s1, 2 * SZREG(sp)
    REG_S s2, 3 * SZREG(sp)
    REG_S s3, 4 * SZREG(sp)
    REG_S s4, 5 * SZREG(sp)
    REG_S s5, 6 * SZREG(sp)
    REG_S s6, 7 * SZREG(sp)
    REG_S s7, 8 * SZREG(sp)
    REG_S s8, 9 * SZREG(sp)
    REG_S s9, 10 * SZREG(sp)
    REG_S s10, 11 * SZREG(sp)
    REG_S s11, 12 * SZREG(sp)
    REG_S a0, CALL_FRAME_ARGUMENT(sp)
    FREG_S fs0, CALL_FRAME_FLOATS + 0 * SZFREG(sp)
    FREG_S fs1, CALL_FRAME_FLOATS + 1 * SZFREG(sp)
    FREG_S fs2, CALL_FRAME_FLOATS + 2 * SZFREG(sp)
    FREG_S fs3, CALL_FRAME_FLOATS + 3 * SZFREG(sp)
    FREG_S fs4, CALL_FRAME_FLOATS + 4 * SZFREG(sp)
    FREG_S fs5, CALL_FRAME_FLOATS + 5 * SZFREG(sp)
    FREG_S fs6, CALL_FRAME_FLOATS + 6 * SZFREG(sp)
    FREG_S fs7, CALL_FRAME_FLOATS + 7 * SZFREG(sp)
    FREG_S fs8, CALL_FRAME_FLOATS + 8 * SZFREG(sp)
    FREG_S fs9, CALL_FRAME_FLOATS + 9 * SZFREG(sp)
    FREG_S fs10, CALL_FRAME_FLOATS + 10 * SZFREG(sp)
    FREG_S fs11, CALL_FRAME_FLOATS + 11 * SZFREG(sp)
    frcsr t0
    REG_S t0, CALL_FRAME_CONTROL(sp)
.endm

.macro restore_call_frame
    REG_L ra, 0 * SZREG(sp)
    REG_L s0, 1 * SZREG(sp)
    REG_L s1, 2 * SZREG(sp)
    REG_L s2, 3 * SZREG(sp)
    REG_L s3, 4 * SZREG(sp)
    REG_L s4, 5 * SZREG(sp)
    REG_L s5, 6 * SZREG(sp)
    REG_L s6, 7 * SZREG(sp)
    REG_L s7, 8 * SZREG(sp)
    REG_L s8, 9 * SZREG(sp)
    REG_L s9, 10 * SZREG(sp)
    REG_L s10, 11 * SZREG(sp)
    REG_L s11, 12 * SZREG(sp)
    FREG_L fs0, CALL_FRAME_FLOATS + 0 * SZFREG(sp)
    FREG_L fs1, CALL_FRAME_FLOATS + 1 * SZFREG(sp)
    FREG_L fs2, CALL_FRAME_FLOATS + 2 * SZFREG(sp)
    FREG_L fs3, CALL_FRAME_FLOATS + 3 * SZFREG(sp)
    FREG_L fs4, CALL_FRAME_FLOATS + 4 * SZFREG(sp)
    FREG_L fs5, CALL_FRAME_FLOATS + 5 * SZFREG(sp)
    FREG_L fs6, CALL_FRAME_FLOATS + 6 * SZFREG(sp)
    FREG_L fs7, CALL_FRAME_FLOATS + 7 * SZFREG(sp)
    FREG_L fs8, CALL_FRAME_FLOATS + 8 * SZFREG(sp)
    FREG_L fs9, CALL_FRAME_FLOATS + 9 * SZFREG(sp)
    FREG_L fs10, CALL_FRAME_FLOATS + 10 * SZFREG(sp)
    FREG_L fs11, CALL_FRAME_FLOATS + 11 * SZFREG(sp)
    REG_L t0, CALL_FRAME_CONTROL(sp)
    fscsr t0
    addi sp, sp, CALL_FRAME_SIZE
    ret
.endm
    /* clang-format on */
