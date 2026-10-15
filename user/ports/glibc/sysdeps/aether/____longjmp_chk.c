/* The check `_FORTIFY_SOURCE` puts in front of `longjmp`.

   A `longjmp` into a frame that has already returned is a program that
   carries on with the memory of a function that is gone, and the check is
   there to turn that into an abort while there is still something to say.

   A handler may leave an alternate signal stack through `longjmp`. In that
   case the destination's address need not be above the current frame.

   It replaces `sysdeps/x86_64/____longjmp_chk.S`, which is an `#error` saying
   every system has to bring its own. This one is C rather than the machine's
   assembly; alternate stack state is maintained by the signal session. */

#include <jmpbuf-offsets.h>
#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include "signal-session.h"

/* The stack pointer the jump returns to. The frame it is compared against is
   the one this call was made from, which the machine keeps in a register the
   compiler will hand over. */
#define JB_FRAME_ADDRESS(env) ((uintptr_t)(env)[JB_RSP])

void ____longjmp_chk(__jmp_buf env, int val) {
    uintptr_t here = (uintptr_t)__builtin_frame_address(0);
    uintptr_t saved = JB_FRAME_ADDRESS(env);

    /* The stack grows down, so a saved pointer above this frame's is a frame
       that called it, which is a frame that is still there. */
    if (here < saved)
        __longjmp(env, val);

    stack_t stack;
    if (__aether_signal_altstack(NULL, &stack) == 0 &&
        stack.ss_flags == SS_ONSTACK &&
        saved - (uintptr_t)stack.ss_sp >= stack.ss_size)
        __longjmp(env, val);

    __fortify_fail("longjmp causes uninitialized stack frame");
}
