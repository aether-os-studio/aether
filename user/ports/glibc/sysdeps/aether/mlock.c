#include <errno.h>
#include <stddef.h>
#include <stdint.h>
#include <sys/mman.h>

#include <aether/syscall.h>

#include "aether-libc.h"
#include "aether-posix.h"

int __aether_lock_range(const void *address, size_t length) {
    uintptr_t start = (uintptr_t)address;
    if (length == 0)
        return 0;
    if (length > UINTPTR_MAX - start)
        return __aether_finish(EINVAL);
    uintptr_t end = start + length;
    start &= ~(uintptr_t)(AETHER_PAGE_SIZE - 1);

    /* As with mlockall, allocated pages are retained without pin counts.
       Validate the entire mapping, including untouched pages. */
    unsigned char mapped[64];
    while (start < end) {
        size_t bytes = end - start;
        size_t capacity = sizeof(mapped) * AETHER_PAGE_SIZE;
        if (bytes > capacity)
            bytes = capacity;
        int result = aether_mincore(0, start, bytes, mapped);
        if (result != AETHER_OK)
            return __aether_finish(
                result == AETHER_NOT_FOUND ? ENOMEM : __aether_errno(result));
        start += bytes;
    }
    return 0;
}

int mlock(const void *address, size_t length) {
    return __aether_lock_range(address, length);
}
