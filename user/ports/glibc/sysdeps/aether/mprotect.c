/* Changing what a range of memory may be used for.

   Write access includes read access. Private anonymous mappings support RWX
   for JIT runtimes; shared objects retain their capability protections. */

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
    if (((uintptr_t)addr & (AETHER_PAGE_SIZE - 1)) != 0)
        return __aether_finish(EINVAL);
    if ((prot & ~(PROT_READ | PROT_WRITE | PROT_EXEC)) != 0)
        return __aether_finish(EINVAL);
    if (len == 0)
        return 0;
    if (len > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
        return __aether_finish(ENOMEM);
    len = (len + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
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
