/* Run-time dynamic linker data structures for loaded ELF shared objects.

   One line of the Linux port's version of this file is kept: the kernel that
   starts a program here hands it an auxiliary vector, in the same place and of
   the same shape as the one Linux hands over, and the loader and the static
   start-up both read it (`dl-parse_auxv.h`). `HAVE_THP`, the other thing
   Linux defines, is about a /sys file this system does not have. */

#ifndef _LDSODEFS_H

/* We have the auxiliary vector.  */
#define HAVE_AUX_VECTOR

/* Get the real definitions.  */
#include_next <ldsodefs.h>

#endif /* ldsodefs.h */
