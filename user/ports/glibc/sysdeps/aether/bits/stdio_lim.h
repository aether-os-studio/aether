/* How long a filename this system's <stdio.h> will assume.

   The macro is not a limit the filesystem enforces -- `pathconf` answers that,
   and for aether the answer is `AETHER_POSIX_PATH_MAX`. It is the size a
   program may declare a buffer as without asking, and so it has to be a size
   the system will never exceed. The posix server takes a path of up to
   `AETHER_POSIX_PATH_MAX` bytes, which is 4096, so a buffer of 4096 is enough
   and anything smaller would be a program that could not name a file it is
   allowed to open. */

#ifndef _BITS_STDIO_LIM_H
#define _BITS_STDIO_LIM_H 1

#ifndef _STDIO_H
#error "Never include <bits/stdio_lim.h> directly; use <stdio.h> instead."
#endif

#define FILENAME_MAX 4096

#endif /* bits/stdio_lim.h */
