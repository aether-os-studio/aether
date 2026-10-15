/* The stack pointer, for the one caller that wants it.

   `malloc/memusage.c` is the only thing in glibc that includes this file, and
   it includes it to measure a program's stack use: it records the pointer once
   at startup and compares every later reading against it. What it wants is a
   number, which is why this file exists at all -- the generic version of it is
   a template that spells the read as `register void *__sp__
   ("{STACK-POINTER}")`, for a port to fill in, and an unfilled one is a syntax
   error rather than a wrong answer.

   There is no macro to fill in here, because the machine's own `stackinfo.h`
   already has the read: `CURRENT_STACK_FRAME` names the register the stack is
   in and is the processor's, not a kernel's. `pthreaddef.h` is where the
   macro is written -- on Linux this file reaches it through the include graph
   of the files that happen to be around it, and naming it here is the same
   macro found deliberately rather than by luck.

   The return is `uintptr_t` and not `void *` as the generic file has it:
   `memusage.c` holds the reading in a `uintptr_t`, and a pointer that has to
   be converted back to an address at every use is the wrong shape for a
   number. */

#include <stackinfo.h>

/* For CURRENT_STACK_FRAME, which is the machine's read of the register. */
#include <pthreaddef.h>

#ifndef _MACHINE_SP_H
#define _MACHINE_SP_H

/* Return the current stack pointer. */
static inline uintptr_t __thread_stack_pointer(void) {
    return (uintptr_t)CURRENT_STACK_FRAME;
}

#endif /* machine-sp.h */
