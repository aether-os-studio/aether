/* Old-style Unix parameters and limits.

   The generic file of this name defines nothing. It is a note saying what a
   system's own must define, and the one macro it asks for is `EXEC_PAGESIZE`,
   which is below. The page size is the machine's: the kernel's ABI header
   names it, and the kernel's address-space code asserts that the architecture
   agrees with it. It is taken from there rather than written down here, the
   way the ioctl request numbers beside this file are taken from the header
   that holds them, so that no two places can disagree about a number
   mappings are counted in. Two callers need it -- `sysdeps/unix/
   getpagesize.c` returns it, and the loader initializes `_dl_pagesize` with
   it.

   Linux's file of this name is deliberately not the model. Its three extra
   macros are glibc-on-Linux's own historical choices rather than anything a
   kernel says, and `NOFILE` in particular answers at compile time the
   question `bits/local_lim.h` beside this file declines to answer that way. */

#ifndef _SYS_PARAM_H
#error "Never use <bits/param.h> directly; include <sys/param.h> instead."
#endif

#include <aether/types.h>

#define EXEC_PAGESIZE AETHER_PAGE_SIZE
