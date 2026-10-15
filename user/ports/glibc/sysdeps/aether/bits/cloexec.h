/* `__O_CLOEXEC`, which the rest of `<bits/fcntl.h>` is written in terms of.

   Linux's value, and Linux's file: `O_CLOEXEC` is that constant under another
   name, and the kernel has read it as this number since it was added. */

#define __O_CLOEXEC 02000000
