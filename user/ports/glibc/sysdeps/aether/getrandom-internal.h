/* What the library tells itself about the kernel's random number state.

   Linux's file declares four hooks and the implementation behind them keeps a
   per-thread buffer that has to be released when a thread ends and reset in
   the child after a fork. None of that is here: the port has no getrandom
   state, so there is nothing to release and nothing to reset, and the three
   hooks are declared so that the fork and thread-teardown paths compile.

   They are declarations rather than the no-ops they should become because
   those paths call them through `call_function_static_weak`, which in a static
   build declares the name a second time. A `static inline` definition cannot
   be redeclared that way, so the port's version has to be a name with nothing
   behind it until there is a `getrandom.c` to put behind it. */

#ifndef _GETRANDOM_INTERNAL_H
#define _GETRANDOM_INTERNAL_H

/* Nothing is done at startup, which is the whole of the answer: there is no
   state to prepare. */
static inline void __getrandom_early_init(_Bool initial) { (void)initial; }

extern void __getrandom_fork_subprocess(void) attribute_hidden;
extern void __getrandom_vdso_release(void *curp) attribute_hidden;
extern void __getrandom_reset_state(void *curp) attribute_hidden;

#endif
