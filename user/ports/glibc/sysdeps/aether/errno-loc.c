/* Where a program finds `errno`.

   The variable is the library's own (`csu/errno.c`, which the build compiles),
   and this is the entry point that says where it is. On Linux the two are this
   close together as well: a thread's `errno` is a word inside the descriptor
   the kernel made for it, and the function is what turns a thread pointer into
   its address. Here it is a thread-local variable of the library, so the
   function is the address of that variable and nothing else.

   It is a file of this directory because nothing in the tree asks for it.
   Linux names `errno-loc` in `sysdeps/unix/sysv/linux/Makefile`, a directory
   this port does not read, and `csu/Makefile` lists the variable under `aux`
   and never the entry point -- so the name has to be given from here (see the
   `Makefile` beside this one) and exported from here (see `Versions`). */

#include <errno.h>

int *__errno_location(void) { return &errno; }
libc_hidden_def(__errno_location);
