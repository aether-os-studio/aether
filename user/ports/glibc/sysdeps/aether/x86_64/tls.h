/* Thread-local storage on Aether/x86_64.

   Almost none of this is the port's to write. The thread control block is the
   machine's -- `%fs` addresses it, the compiler reads the stack guard from
   `%fs:0x28` and libgcc reads the split-stack pointer from `%fs:0x70`, so the
   layout of `tcbhead_t` and the offsets inside it are fixed by code this port
   does not build. That layout, the accessors over it, the thread descriptor
   `struct pthread` it heads, and the NPTL ordering of TCB and DTV are all
   written once, in `sysdeps/x86_64/nptl/tls.h`, and this port takes that file
   whole rather than keeping a copy of it that would drift.

   What is left is one macro. `TLS_INIT_TP` is how a system installs the thread
   pointer into the current thread, and the x86_64 file does it with an inline
   `syscall` for `arch_prctl (ARCH_SET_FS)` -- a Linux kernel interface. Aether
   has the same operation under a different name, `AETHER_SYS_THREAD_SET_TLS`,
   so the macro is undefined and defined again below and nothing else changes.

   This override is selected from the architecture sysdeps directory. */

#ifndef _AETHER_TLS_H
#define _AETHER_TLS_H 1

#include <sysdeps/x86_64/nptl/tls.h>

#ifndef __ASSEMBLER__
#include <aether/syscall.h>

/* `errno` is not available at either call site and must not be touched, which
   is why the result is tested here rather than reported. The two fields the
   Linux version sets before its syscall are set the same way: the kernel call
   below only writes the segment base, and the TCB has to say where it is
   before anything can read `%fs`. */
#undef TLS_INIT_TP
#define TLS_INIT_TP(thrdescr)                                                  \
    ({                                                                         \
        void *_thrdescr = (thrdescr);                                          \
        tcbhead_t *_head = _thrdescr;                                          \
        _head->tcb = _thrdescr;                                                \
        _head->self = _thrdescr;                                               \
        aether_thread_set_tls((uint64_t)_thrdescr) == 0;                       \
    })
#endif /* __ASSEMBLER__ */

#endif /* tls.h */
