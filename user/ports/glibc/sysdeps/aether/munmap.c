/* Releasing a mapping, which is one kernel call and no request: the posix
   server is not the party that knows what is mapped.

   The generic file this shadows is a stub, and a stub is worse here than
   usual. `mmap` on Linux is a system call and `munmap` is the one that undoes
   it, so the generic tree never had a real body to give; on a system whose
   memory is mapped objects, taking a mapping away is `aether_unmap` and there
   is nothing to work around. */

#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>
#include <sys/types.h>

#include <aether/syscall.h>
#include <aether/types.h>

#include "aether-card.h"
#include "aether-libc.h"
#include "aether-posix.h"
#include "aether-window.h"

int __munmap(void *addr, size_t len) {
    if (addr == NULL || len == 0)
        return __aether_finish(EINVAL);
    /* A window onto a card's buffer is not the program's to take away: the
       memory is the buffer's and goes when the buffer does, so there is
       nothing here to do and the caller is not told otherwise. */
    if (__aether_card_mapped((uintptr_t)addr, len))
        return 0;
    /* The kernel unmaps pages, so a range that is not a whole number of them
       is a caller and a library disagreeing about where the mapping ends.
       Refusing is what Linux does and what glibc's own `free` expects, having
       taken the trouble to check before asking. */
    if (((uintptr_t)addr & (AETHER_PAGE_SIZE - 1)) != 0 ||
        (len & (AETHER_PAGE_SIZE - 1)) != 0)
        return __aether_finish(EINVAL);

    struct aether_window found;
    if (__aether_window_find((uintptr_t)addr, len, &found) &&
        found.file_descriptor >= 0) {
        int synced =
            __aether_file_sync(found.file_descriptor, found.offset, len);
        if (synced != 0)
            return __aether_finish(synced);
    }
    int result = aether_unmap(0, (uint64_t)(uintptr_t)addr, len);
    /* A window that has been taken away is not one anything can be asked to
       grow, and the memory it named is the record's to give up. */
    __aether_window_forget((uintptr_t)addr, len);
    return __aether_finish(__aether_errno(result));
}

libc_hidden_def(__munmap) weak_alias(__munmap, munmap);
