/* What `elf/static-stubs.c` answers, and the two more this port reaches: the
   programs it is linked into never unwind, so `abort` is the whole answer. */

#include <elf/static-stubs.c>

/* The thread cancellation the timer entries in `syscall.c` now reach asks for
   these two, and a program that cancels nothing never calls them. */
_Unwind_Reason_Code _Unwind_ForcedUnwind(struct _Unwind_Exception *exception,
                                         _Unwind_Stop_Fn stop,
                                         void *stop_argument) {
    (void)exception;
    (void)stop;
    (void)stop_argument;
    abort();
}

_Unwind_Word _Unwind_GetCFA(struct _Unwind_Context *context) {
    (void)context;
    abort();
}
