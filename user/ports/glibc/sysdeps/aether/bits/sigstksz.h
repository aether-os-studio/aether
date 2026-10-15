/* Linux's `bits/sigstksz.h`, less the half that needs a `sysconf` this
   system does not answer.

   The port does not read `sysdeps/unix/sysv/linux`, so `<signal.h>` fell
   through to glibc's *generic* `bits/sigstksz.h`, which defines nothing at
   all. That is not harmless: Linux's copy includes `<unistd.h>` when
   `_GNU_SOURCE` is set, and software that never includes `<unistd.h>` itself
   reaches `STDIN_FILENO` and its neighbours by exactly that route. systemd's
   `src/vmspawn/vmspawn-register.c` is where this was found -- one undeclared
   identifier, in a file whose whole include graph has no `<unistd.h>` in it.

   What is not taken is the rest of Linux's file, which `#undef`s `SIGSTKSZ`
   and `MINSIGSTKSZ` and redefines them as `sysconf (_SC_SIGSTKSZ)`. Linux
   answers that out of `AT_MINSIGSTKSZ`, and this system's `sysconf` has no
   answer for it, so the same text here would define a stack of -1. The
   kernel's `<asm/signal.h>` already gives both a value -- 2048 and 8192, the
   numbers the library this tree ran on before declared -- and leaving them
   where they are is the answer that stays right. */

#ifndef _SIGNAL_H
#error "Never include <bits/sigstksz.h> directly; use <signal.h> instead."
#endif

#if defined __USE_DYNAMIC_STACK_SIZE && __USE_DYNAMIC_STACK_SIZE
#include <unistd.h>
#endif
