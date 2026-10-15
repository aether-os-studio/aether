#include <errno.h>
#include <stdint.h>
#include <sys/mman.h>

#include <aether/syscall.h>

#include "aether-libc.h"
#include "aether-posix.h"

int mincore(void *address, size_t length, unsigned char *vector) {
    if (((uintptr_t)address & (AETHER_PAGE_SIZE - 1)) != 0)
        return __aether_finish(EINVAL);
    if (length == 0)
        return __aether_finish(EINVAL);
    if (vector == NULL)
        return __aether_finish(EFAULT);
    int result = aether_mincore(0, (uintptr_t)address, length, vector);
    if (result == AETHER_NOT_FOUND)
        return __aether_finish(ENOMEM);
    if (result == AETHER_DENIED)
        return __aether_finish(EFAULT);
    return __aether_finish(__aether_errno(result));
}
