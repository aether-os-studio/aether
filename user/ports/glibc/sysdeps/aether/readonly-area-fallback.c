/* Whether the memory a format string lies in may be written to.

   `vfprintf` asks this before honouring `%n`, because a format string an
   attacker can write into is the beginning of a write-what-where. Linux
   answers it by reading `/proc/self/maps`, and the loader answers what it can
   from the program's own segment headers -- which is why this is a fallback
   and not the only answer. Aether has no `/proc` and no call that reports the
   protection of a range of the address space, so there is nothing to read.

   The answer for that case already exists and is the only honest one: the
   caller is told the check was not made, rather than that the area was
   read-only -- which would be a check that never happened, on the one
   question where a wrong yes is a memory-safety bug. It is glibc's own answer
   for a kernel running without `/proc`. */

#include <stddef.h>

#include <stdlib.h>

enum readonly_error_type __readonly_area_fallback(const void *pointer,
                                                  size_t size) {
    (void)pointer;
    (void)size;
    return readonly_procfs_inaccessible;
}
