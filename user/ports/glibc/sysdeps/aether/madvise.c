#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>

#include <aether/syscall.h>

#include "aether-libc.h"
#include "aether-posix.h"

int __madvise(void *address, size_t length, int advice) {
    if (((uintptr_t)address & (AETHER_PAGE_SIZE - 1)) != 0)
        return __aether_finish(EINVAL);
    if (advice != MADV_DONTNEED)
        return __aether_finish(ENOSYS);
    if (length == 0)
        return 0;
    if (length > SIZE_MAX - (AETHER_PAGE_SIZE - 1))
        return __aether_finish(EINVAL);
    length = (length + AETHER_PAGE_SIZE - 1) & ~(size_t)(AETHER_PAGE_SIZE - 1);
    int result = aether_discard(0, (uintptr_t)address, length);
    return __aether_finish(result == AETHER_NOT_FOUND ? ENOMEM
                                                      : __aether_errno(result));
}
libc_hidden_def(__madvise) weak_alias(__madvise, madvise)
