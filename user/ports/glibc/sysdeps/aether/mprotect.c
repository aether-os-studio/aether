/* Changing what a range of memory may be used for.

   The three protections do not travel as the caller wrote them. The kernel has
   a protection word of its own, and -- more to the point -- it can express two
   things this one cannot: a mapping that may be written and not read, and a
   mapping that may be written and executed at once.

   Write access includes read access. Simultaneous write and execute access
   is refused. Private anonymous mappings can alternate between RW and RX;
   the kernel preserves their bytes using private backing copies as needed. */

#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/types.h>

#include <aether/syscall.h>
#include <aether/types.h>

#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-window.h"

int __mprotect(void *addr, size_t len, int prot) {
    if (addr == NULL || len == 0)
        return __aether_finish(EINVAL);
    if (((uintptr_t)addr & (AETHER_PAGE_SIZE - 1)) != 0 ||
        (len & (AETHER_PAGE_SIZE - 1)) != 0)
        return __aether_finish(EINVAL);
    if ((prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0)
        return __aether_finish(EINVAL);
    if ((prot & (PROT_WRITE | PROT_EXEC)) == (PROT_WRITE | PROT_EXEC))
        return __aether_finish(ENOTSUP);

    uint32_t access =
        prot == PROT_NONE
            ? 0
            : AETHER_PROT_READ |
                  ((prot & PROT_WRITE) != 0 ? AETHER_PROT_WRITE : 0) |
                  ((prot & PROT_EXEC) != 0 ? AETHER_PROT_EXECUTE : 0);
    int result = aether_protect(0, (uint64_t)(uintptr_t)addr, len, access);
    /* A window onto somebody else's memory remembers what it may be used for,
       because a later grow of it is a mapping made with those protections. */
    if (result == AETHER_OK)
        __aether_window_access((uintptr_t)addr, len, access);
    /* The kernel says a range is not there; the C library's word for that is
       the one the standard gives `mprotect`, which is not the same as a range
       that is there and may not be changed. */
    if (result == AETHER_NOT_FOUND)
        return __aether_finish(ENOMEM);
    return __aether_finish(__aether_errno(result));
}

libc_hidden_def(__mprotect) weak_alias(__mprotect, mprotect);
