/* Synchronise a writable shared file mapping. */
#include <errno.h>
#include <sys/mman.h>
#include <stdint.h>

#include "aether-posix.h"
#include "aether-window.h"

int msync(void *address, size_t length, int flags) {
    if (address == NULL || length == 0 ||
        (flags & ~(MS_ASYNC | MS_SYNC | MS_INVALIDATE)) != 0 ||
        (flags & (MS_ASYNC | MS_SYNC)) == (MS_ASYNC | MS_SYNC))
        return __aether_finish(EINVAL);
    struct aether_window window;
    if (!__aether_window_find((uintptr_t)address, length, &window) ||
        window.file_descriptor < 0)
        return 0;
    return __aether_finish(
        __aether_file_sync(window.file_descriptor, window.offset, length));
}
